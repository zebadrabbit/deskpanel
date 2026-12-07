package main

import (
	"bytes"
	"compress/zlib"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"hash/crc32"
	"image"
	"image/color"
	"image/jpeg"
	"image/png"
	"io"
	"math"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"reflect"
	"slices"
	"strings"
	"testing"
	"time"
)

// Every picture in these tests is drawn here: no photograph is a fixture.

func pngOf(t *testing.T, img image.Image) []byte {
	t.Helper()
	var b bytes.Buffer
	if err := png.Encode(&b, img); err != nil {
		t.Fatal(err)
	}
	return b.Bytes()
}

func jpegOf(t *testing.T, img image.Image) []byte {
	t.Helper()
	var b bytes.Buffer
	if err := jpeg.Encode(&b, img, &jpeg.Options{Quality: 95}); err != nil {
		t.Fatal(err)
	}
	return b.Bytes()
}

// withEXIF puts an APP1 segment holding only the orientation tag right after a JPEG's start marker.
func withEXIF(jpg []byte, orientation uint16, bo binary.AppendByteOrder) []byte {
	tiff := []byte("II")
	if bo.String() == "BigEndian" {
		tiff = []byte("MM")
	}
	tiff = bo.AppendUint16(tiff, 42)
	tiff = bo.AppendUint32(tiff, 8) // the first directory follows the header
	tiff = bo.AppendUint16(tiff, 1) // one entry
	tiff = bo.AppendUint16(tiff, 0x0112)
	tiff = bo.AppendUint16(tiff, 3) // SHORT
	tiff = bo.AppendUint32(tiff, 1)
	tiff = bo.AppendUint16(tiff, orientation)
	tiff = bo.AppendUint16(tiff, 0)
	tiff = bo.AppendUint32(tiff, 0) // no next directory
	seg := append([]byte("Exif\x00\x00"), tiff...)
	out := []byte{0xFF, 0xD8, 0xFF, 0xE1}
	out = binary.BigEndian.AppendUint16(out, uint16(len(seg)+2))
	return append(append(out, seg...), jpg[2:]...)
}

// fill is a w x h picture coloured by f.
func fill(w, h int, f func(x, y int) color.RGBA) *image.RGBA {
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := range h {
		for x := range w {
			img.SetRGBA(x, y, f(x, y))
		}
	}
	return img
}

var (
	red, green, blue = color.RGBA{255, 0, 0, 255}, color.RGBA{0, 255, 0, 255}, color.RGBA{0, 0, 255, 255}
	white            = color.RGBA{255, 255, 255, 255}
)

// flat is a small one-colour PNG: a quick, distinct upload.
func flat(t *testing.T, c color.RGBA) []byte {
	return pngOf(t, fill(200, 120, func(int, int) color.RGBA { return c }))
}

// px565 is pixel (x, y) of a raw panel picture, as 8-bit channels.
func px565(raw []byte, x, y int) (r, g, b int) {
	v := int(binary.LittleEndian.Uint16(raw[(y*photoW+x)*2:]))
	return (v >> 11) * 255 / 31, (v >> 5 & 63) * 255 / 63, (v & 31) * 255 / 31
}

func isColour(raw []byte, x, y int, c color.RGBA) bool {
	r, g, b := px565(raw, x, y)
	near := func(a int, b uint8) bool { return a-int(b) < 28 && int(b)-a < 28 }
	return near(r, c.R) && near(g, c.G) && near(b, c.B)
}

func process(t *testing.T, data []byte) []byte {
	t.Helper()
	raw, thumb, err := processPhoto(data)
	if err != nil {
		t.Fatal(err)
	}
	if photoRawBytes != 768000 || len(raw) != photoRawBytes {
		t.Fatalf("%d bytes, the panel's picture is 768000", len(raw))
	}
	if cfg, err := jpeg.DecodeConfig(bytes.NewReader(thumb)); err != nil || cfg.Width != 240 || cfg.Height != 144 {
		t.Fatalf("thumbnail: %+v %v", cfg, err)
	}
	return raw
}

func inflate(t *testing.T, z []byte) []byte {
	t.Helper()
	r, err := zlib.NewReader(bytes.NewReader(z))
	if err != nil {
		t.Fatal(err)
	}
	raw, err := io.ReadAll(r)
	if err != nil {
		t.Fatal(err)
	}
	return raw
}

// A photo stored in any of the 8 EXIF orientations comes out upright: red top left, green top right, blue bottom
// left, white bottom right. stored is what the file's own quarters hold (top left, top right, bottom left, bottom
// right) for each value, from the tag's definition (which side of the scene row 0 and column 0 are).
func TestPhotoOrientation(t *testing.T) {
	stored := map[uint16][4]color.RGBA{
		1: {red, green, blue, white}, // row 0 top, column 0 left
		2: {green, red, white, blue}, // top, right
		3: {white, blue, green, red}, // bottom, right
		4: {blue, white, red, green}, // bottom, left
		5: {red, blue, green, white}, // left, top
		6: {green, white, red, blue}, // right, top
		7: {white, green, blue, red}, // right, bottom
		8: {blue, red, white, green}, // left, bottom
	}
	check := func(name string, data []byte) {
		t.Helper()
		raw := process(t, data)
		for i, want := range []color.RGBA{red, green, blue, white} {
			if x, y := 200+400*(i%2), 120+240*(i/2); !isColour(raw, x, y, want) {
				r, g, b := px565(raw, x, y)
				t.Errorf("%s: (%d,%d) is %d,%d,%d, want %v", name, x, y, r, g, b, want)
			}
		}
	}
	for o, q := range stored {
		w, h := 848, 480
		if o >= 5 { // lying on its side in the file
			w, h = 480, 848
		}
		jpg := jpegOf(t, fill(w, h, func(x, y int) color.RGBA { return q[x*2/w+y*2/h*2] }))
		if got := exifOrientation(withEXIF(jpg, o, binary.LittleEndian)); got != int(o) {
			t.Errorf("orientation %d read as %d", o, got)
		}
		check(fmt.Sprint("orientation ", o), withEXIF(jpg, o, binary.LittleEndian))
		check(fmt.Sprint("big-endian orientation ", o), withEXIF(jpg, o, binary.BigEndian))
		if o == 1 {
			check("no EXIF", jpg)
			check("a value outside 1 to 8", withEXIF(jpg, 9, binary.LittleEndian))
			check("PNG", pngOf(t, fill(w, h, func(x, y int) color.RGBA { return q[x*2/w+y*2/h*2] })))
		}
	}
	// a broken or cut EXIF block reads as "as stored", whatever is in it
	good := withEXIF(jpegOf(t, fill(16, 16, func(int, int) color.RGBA { return red })), 6, binary.BigEndian)
	if exifOrientation(good[:38]) != 6 { // start marker 2, segment header 4, "Exif\0\0" 6, the tag's directory 26
		t.Fatal("the EXIF block isn't 38 bytes")
	}
	for n := range 60 {
		if o := exifOrientation(good[:n]); n < 38 && o != 1 {
			t.Errorf("cut at %d: orientation %d", n, o)
		}
		bad := slices.Clone(good[:60])
		bad[n] ^= 0xFF
		exifOrientation(bad) // must not panic
		tiffOrientation(bad[n:])
	}
}

// Cover, not letterbox: the middle 847:480 of the upright picture fills the panel, the rest is cut off evenly.
func TestPhotoCrop(t *testing.T) {
	bands := func(w, h, lo, hi int, side bool) []byte {
		return pngOf(t, fill(w, h, func(x, y int) color.RGBA {
			if v := map[bool]int{true: x, false: y}[side]; v < lo || v >= hi {
				return red
			}
			return green
		}))
	}
	all := func(name string, raw []byte, c color.RGBA, pts ...[2]int) {
		t.Helper()
		for _, p := range pts {
			if !isColour(raw, p[0], p[1], c) {
				r, g, b := px565(raw, p[0], p[1])
				t.Errorf("%s: (%d,%d) is %d,%d,%d, want %v", name, p[0], p[1], r, g, b, c)
			}
		}
	}
	// 2000 wide: columns 576.5 to 1423.5 are kept
	all("wide, bands outside the cut", process(t, bands(2000, 480, 570, 1430, true)), green, [2]int{0, 240}, [2]int{799, 240}, [2]int{400, 0}, [2]int{400, 479})
	raw := process(t, bands(2000, 480, 590, 1410, true))
	all("wide, bands inside the cut", raw, red, [2]int{0, 240}, [2]int{799, 240}, [2]int{8, 10})
	all("wide, bands inside the cut", raw, green, [2]int{20, 240}, [2]int{779, 240}, [2]int{400, 240})
	// 847 x 2000: rows 760 to 1240 are kept
	all("tall, bands outside the cut", process(t, bands(847, 2000, 750, 1250, false)), green, [2]int{400, 0}, [2]int{400, 479}, [2]int{0, 240}, [2]int{799, 240})
	raw = process(t, bands(847, 2000, 780, 1220, false))
	all("tall, bands inside the cut", raw, red, [2]int{400, 0}, [2]int{400, 479}, [2]int{400, 12})
	all("tall, bands inside the cut", raw, green, [2]int{400, 30}, [2]int{400, 449}, [2]int{400, 240})

	// a picture smaller than the panel is enlarged smoothly: a ramp stays a ramp, with values between its steps
	small := pngOf(t, fill(12, 7, func(x, y int) color.RGBA { v := uint8(x * 255 / 11); return color.RGBA{v, v, v, 255} }))
	raw = process(t, small)
	seen, last := map[int]bool{}, -1
	for x := range photoW {
		_, g, _ := px565(raw, x, 240)
		if seen[g] = true; g < last-8 {
			t.Fatalf("enlarged ramp falls at x=%d: %d after %d", x, g, last)
		}
		last = max(last, g)
	}
	if len(seen) < 40 { // the file has 12
		t.Errorf("enlarged ramp has %d levels: not interpolated", len(seen))
	}
	// transparency shows black
	clear := image.NewNRGBA(image.Rect(0, 0, 100, 60))
	for i := 0; i < len(clear.Pix); i += 4 {
		clear.Pix[i] = 255 // red, alpha 0
	}
	all("transparent", process(t, pngOf(t, clear)), color.RGBA{0, 0, 0, 255}, [2]int{400, 240})
}

// Dithering: over any 8x8 block the panel's 5-bit red averages to the real value, where plain rounding is off by
// up to half a step (4 of 255) in bands.
func TestPhotoDither(t *testing.T) {
	p := newPicture(photoW, photoH)
	for y := range photoH {
		for x := range photoW {
			for c := range 3 {
				p.pix[(y*photoW+x)*3+c] = 100 + 10*float32(x)/float32(photoW-1) // a slow ramp: 1.2 steps across the screen
			}
		}
	}
	worst := func(raw []byte) (e float64, levels int) {
		seen := map[int]bool{}
		for bx := 0; bx < photoW; bx += 8 {
			var got, want float64
			for y := range 8 {
				for x := bx; x < bx+8; x++ {
					v := int(binary.LittleEndian.Uint16(raw[(y*photoW+x)*2:])) >> 11
					seen[v] = true
					got += float64(v) * 255 / 31 / 64
					want += float64(p.pix[(y*photoW+x)*3]) / 64
				}
			}
			e = math.Max(e, math.Abs(got-want))
		}
		return e, len(seen)
	}
	plain, pl := worst(toRGB565(p, false))
	dith, dl := worst(toRGB565(p, true))
	if plain < 3 || dith > 0.5 || pl != 2 || dl < 2 {
		t.Errorf("block error: plain %.2f (%d levels), dithered %.2f (%d levels)", plain, pl, dith, dl)
	}
	if bytes.Equal(toRGB565(p, true), toRGB565(p, false)) {
		t.Error("dithering changed nothing")
	}
	// black and white stay exactly black and white
	bw := newPicture(photoW, photoH)
	for i := range bw.pix[:len(bw.pix)/2] {
		bw.pix[i] = 255
	}
	raw := toRGB565(bw, true)
	if !bytes.Equal(raw[:200], bytes.Repeat([]byte{0xFF}, 200)) || !bytes.Equal(raw[len(raw)-200:], make([]byte, 200)) {
		t.Error("dither moved pure white or black")
	}
}

func pngHeader(w, h uint32) []byte {
	ihdr := binary.BigEndian.AppendUint32(binary.BigEndian.AppendUint32([]byte("IHDR"), w), h)
	ihdr = append(ihdr, 8, 2, 0, 0, 0) // 8-bit RGB
	out := binary.BigEndian.AppendUint32([]byte("\x89PNG\r\n\x1a\n"), 13)
	return binary.BigEndian.AppendUint32(append(out, ihdr...), crc32.ChecksumIEEE(ihdr))
}

func TestPhotoRefusals(t *testing.T) {
	jpg := jpegOf(t, fill(64, 64, func(int, int) color.RGBA { return red }))
	for name, tc := range map[string]struct {
		data []byte
		code int
		msg  string
	}{
		"a GIF":          {[]byte("GIF89a\x01\x00\x01\x00\x80\x00\x00\x00\x00\x00\xff\xff\xff,\x00\x00\x00\x00\x01\x00\x01\x00\x00\x02\x02D\x01\x00;"), 415, "JPEG or PNG only"},
		"text":           {[]byte("not a picture"), 415, "JPEG or PNG only"},
		"nothing":        {nil, 415, "JPEG or PNG only"},
		"half a JPEG":    {jpg[:len(jpg)/2], 415, "JPEG or PNG only"},
		"70 megapixels":  {pngHeader(10000, 7000), 413, "too large"},
		"a huge header":  {pngHeader(1<<31-1, 1<<31-1), 415, "JPEG or PNG only"}, // image/png refuses the size itself
		"60 MP, no data": {pngHeader(10000, 6000), 415, "JPEG or PNG only"},      // allowed in, then not decodable
	} {
		_, _, err := processPhoto(tc.data)
		var he httpErr
		if !errors.As(err, &he) || he.code != tc.code || he.msg != tc.msg {
			t.Errorf("%s: %v, want %d %s", name, err, tc.code, tc.msg)
		}
	}
}

// phEnv is the editor with a photo folder, and the panel's route on its own mux for "ptok".
type phEnv struct {
	*edEnv
	s     *photoStore
	panel *http.ServeMux
}

func newPh(t *testing.T) *phEnv {
	e := &phEnv{edEnv: newEd(t, edTok), s: newPhotoStore(filepath.Join(t.TempDir(), "photos")), panel: http.NewServeMux()}
	e.e.photos = e.s
	addPhotoRoute(e.panel, "ptok", e.s)
	return e
}

// upload posts a file and returns the status and the id (or the refusal's message).
func (e *phEnv) upload(data []byte) (int, string) {
	e.t.Helper()
	res, body := e.do("POST", "/api/v1/editor/photos", edTok, nil, string(data))
	var out struct{ ID, Message string }
	if err := json.Unmarshal([]byte(body), &out); err != nil {
		e.t.Fatalf("%d %s", res.StatusCode, body)
	}
	return res.StatusCode, out.ID + out.Message
}

func (e *phEnv) files() []string {
	var names []string
	es, _ := os.ReadDir(e.s.dir)
	for _, f := range es {
		names = append(names, f.Name())
	}
	return names
}

func (e *phEnv) listed() (ids []string, body string) {
	e.t.Helper()
	res, body := e.get("/api/v1/editor/photos")
	var d struct {
		Photos []photo
		Max    int
		DirOK  bool `json:"dir_ok"`
	}
	if err := json.Unmarshal([]byte(body), &d); res.StatusCode != 200 || err != nil || d.Photos == nil {
		e.t.Fatalf("list: %d %s", res.StatusCode, body)
	}
	for _, p := range d.Photos {
		ids = append(ids, p.ID)
	}
	return ids, body
}

// fetch is the panel asking for a photo.
func (e *phEnv) fetch(not, token string) *httptest.ResponseRecorder {
	r := httptest.NewRequest("GET", "/api/v1/photo?not="+not, nil)
	r.Header.Set("Authorization", "Bearer "+token)
	w := httptest.NewRecorder()
	e.panel.ServeHTTP(w, r)
	return w
}

func TestPhotoStore(t *testing.T) {
	e := newPh(t)
	if ids, body := e.listed(); len(ids) != 0 || body != `{"dir_ok":true,"max":200,"photos":[]}`+"\n" {
		t.Errorf("empty list: %s", body)
	}
	// a refused upload leaves nothing behind
	if code, msg := e.upload([]byte("not a picture")); code != 415 || msg != "JPEG or PNG only" || len(e.files()) != 0 {
		t.Errorf("text: %d %s, files %v", code, msg, e.files())
	}
	code, a := e.upload(flat(t, red))
	if code != 201 || !photoIDRe.MatchString(a) || !slices.Equal(e.files(), []string{a + ".jpg", a + ".z"}) {
		t.Fatalf("first upload: %d %q, files %v", code, a, e.files())
	}
	for _, f := range e.files() {
		if fi, _ := os.Stat(filepath.Join(e.s.dir, f)); fi.Mode().Perm() != 0o600 {
			t.Errorf("%s: mode %v", f, fi.Mode().Perm())
		}
	}
	z, _ := os.ReadFile(e.s.file(a, ".z"))
	if raw := inflate(t, z); len(raw) != 768000 || !isColour(raw, 400, 240, red) {
		t.Errorf("stored picture: %d bytes inflated", len(raw))
	}
	// the same picture again is the same photo, whatever the file (a PNG saved differently)
	var again bytes.Buffer
	(&png.Encoder{CompressionLevel: png.NoCompression}).Encode(&again, fill(200, 120, func(int, int) color.RGBA { return red }))
	if code, id := e.upload(again.Bytes()); code != 200 || id != a || len(e.files()) != 2 {
		t.Errorf("same picture: %d %s, files %v", code, id, e.files())
	}
	_, b := e.upload(flat(t, blue))
	old := time.Now().Add(-time.Hour)
	os.Chtimes(e.s.file(a, ".z"), old, old)
	ids, body := e.listed()
	if !slices.Equal(ids, []string{b, a}) || !strings.Contains(body, fmt.Sprintf(`{"id":"%s","added":%d,"bytes":%d}`, a, old.Unix(), len(z))) {
		t.Errorf("list, newest first: %v, %s", ids, body)
	}

	// the limit; a picture already there still answers 200 at it
	e.s.max = 2
	if code, msg := e.upload(flat(t, green)); code != 409 || msg != "2 photos is the most" || len(e.files()) != 4 {
		t.Errorf("over the limit: %d %s", code, msg)
	}
	if code, id := e.upload(flat(t, red)); code != 200 || id != a {
		t.Errorf("already there, at the limit: %d %s", code, id)
	}
	e.s.max = maxPhotos

	// thumbnails and deletes, by well-formed ids only
	res, thumb := e.get("/api/v1/editor/photos/" + a + "/thumb")
	if cfg, err := jpeg.DecodeConfig(strings.NewReader(thumb)); res.StatusCode != 200 || res.Header.Get("Content-Type") != "image/jpeg" || err != nil || cfg.Width != 240 || cfg.Height != 144 {
		t.Errorf("thumb: %d %v %v", res.StatusCode, cfg, err)
	}
	os.WriteFile(filepath.Join(e.s.dir, "secret.jpg"), []byte("x"), 0o600)
	os.WriteFile(filepath.Join(e.s.dir, "ABCDEF123456.z"), []byte("x"), 0o600)
	for _, id := range []string{"000000000000", "secret", "ABCDEF123456", "abc", a + "0", "..%2Fphotos%2F" + a, a + ".z"} {
		if res, _ := e.get("/api/v1/editor/photos/" + id + "/thumb"); res.StatusCode != 404 {
			t.Errorf("thumb %s: %d", id, res.StatusCode)
		}
		if res, _ := e.do("DELETE", "/api/v1/editor/photos/"+id, edTok, nil, ""); res.StatusCode != 404 {
			t.Errorf("delete %s: %d", id, res.StatusCode)
		}
	}
	if ids, _ := e.listed(); len(ids) != 2 || len(e.files()) != 6 { // the stray files are neither listed nor touched
		t.Errorf("after bad ids: %v, files %v", ids, e.files())
	}
	if res, _ := e.do("DELETE", "/api/v1/editor/photos/"+a, edTok, nil, ""); res.StatusCode != 204 {
		t.Errorf("delete: %d", res.StatusCode)
	}
	if res, body := e.do("DELETE", "/api/v1/editor/photos/"+a, edTok, nil, ""); res.StatusCode != 404 || !strings.Contains(body, "no such photo") {
		t.Errorf("delete again: %d %s", res.StatusCode, body)
	}
	if ids, _ := e.listed(); !slices.Equal(ids, []string{b}) || slices.Contains(e.files(), a+".jpg") {
		t.Errorf("after the delete: %v, files %v", ids, e.files())
	}

	// a write that fails cleans up after itself, thumbnail included; a restart sweeps what a crash left
	e.s.rename = func(from, to string) error {
		if strings.HasSuffix(to, ".z") {
			return errors.New("disk full")
		}
		return os.Rename(from, to)
	}
	before := e.files()
	if code, msg := e.upload(flat(t, white)); code != 500 || msg != "can't write to the photos folder" || !slices.Equal(e.files(), before) {
		t.Errorf("failed write: %d %s, files %v", code, msg, e.files())
	}
	os.WriteFile(filepath.Join(e.s.dir, "0123456789ab.z.tmp"), []byte("half"), 0o600)
	if s := newPhotoStore(e.s.dir); !slices.Equal(e.files(), before) || len(s.list()) != 1 {
		t.Errorf("after a restart: %v", e.files())
	}
}

func TestPhotoUploadLimits(t *testing.T) {
	e := newPh(t)
	// one upload at a time
	e.s.busy.Lock()
	if code, msg := e.upload(flat(t, red)); code != 429 || msg != "busy, try again" {
		t.Errorf("busy: %d %s", code, msg)
	}
	e.s.busy.Unlock()
	// over 25 MB, said up front or found out on the way
	// (straight to the handler: a client still sending 25 MB may not get to read an early answer)
	big := make([]byte, maxUpload+1)
	for name, body := range map[string]io.Reader{"26 MB": bytes.NewReader(big), "26 MB, length unknown": io.MultiReader(bytes.NewReader(big))} {
		w := httptest.NewRecorder()
		e.e.photoUpload(w, httptest.NewRequest("POST", "/api/v1/editor/photos", body))
		if w.Code != 413 || !strings.Contains(w.Body.String(), `"over 25 MB"`) {
			t.Errorf("%s: %d %s", name, w.Code, w.Body)
		}
	}
	w := httptest.NewRecorder()
	e.e.photoUpload(w, httptest.NewRequest("POST", "/api/v1/editor/photos", io.MultiReader(bytes.NewReader(flat(t, green)))))
	if w.Code != 201 {
		t.Errorf("a small upload of unknown length: %d %s", w.Code, w.Body)
	}
	os.RemoveAll(e.s.dir)
	if len(e.files()) != 0 {
		t.Errorf("refused uploads left %v", e.files())
	}
	if code, _ := e.upload(flat(t, red)); code != 201 {
		t.Errorf("after the refusals: %d", code)
	}

	// nowhere to keep them
	none := newEd(t, edTok)
	res, body := none.get("/api/v1/editor/photos")
	if res.StatusCode != 200 || body != `{"dir_ok":false,"max":200,"photos":[]}`+"\n" {
		t.Errorf("no folder, list: %d %s", res.StatusCode, body)
	}
	if res, body := none.do("POST", "/api/v1/editor/photos", edTok, nil, string(flat(t, red))); res.StatusCode != 503 || !strings.Contains(body, `"set PHOTOS_DIR"`) {
		t.Errorf("no folder, upload: %d %s", res.StatusCode, body)
	}
	if res, _ := none.do("DELETE", "/api/v1/editor/photos/000000000000", edTok, nil, ""); res.StatusCode != 404 {
		t.Errorf("no folder, delete: %d", res.StatusCode)
	}
	env := map[string]string{}
	get := func(k string) string { return env[k] }
	if d := photosDir(get); d != "" {
		t.Errorf("nothing set: %q", d)
	}
	env["NOTES_FILE"] = "/data/notes.json"
	if d := photosDir(get); filepath.ToSlash(d) != "/data/photos" {
		t.Errorf("next to NOTES_FILE: %q", d)
	}
	env["PHOTOS_DIR"] = "/srv/pictures"
	if d := photosDir(get); d != "/srv/pictures" {
		t.Errorf("PHOTOS_DIR: %q", d)
	}
}

func TestPhotoRoutes(t *testing.T) {
	e := newPh(t)
	// the editor's routes take the editor's password only; the panel's route the panel's token only
	for _, r := range [][2]string{{"GET", "/api/v1/editor/photos"}, {"POST", "/api/v1/editor/photos"},
		{"GET", "/api/v1/editor/photos/000000000000/thumb"}, {"DELETE", "/api/v1/editor/photos/000000000000"}} {
		for _, tok := range []string{"", "ptok", "panel-token-abc"} {
			if res, _ := e.do(r[0], r[1], tok, nil, string(flat(t, red))); res.StatusCode != 401 {
				t.Errorf("%s %s with %q: %d", r[0], r[1], tok, res.StatusCode)
			}
		}
	}
	if len(e.files()) != 0 {
		t.Errorf("an upload without the password was kept: %v", e.files())
	}
	for _, tok := range []string{"", edTok} {
		if w := e.fetch("", tok); w.Code != 401 {
			t.Errorf("panel route with %q: %d", tok, w.Code)
		}
	}

	if w := e.fetch("", "ptok"); w.Code != 404 || strings.TrimSpace(w.Body.String()) != "no photos" {
		t.Errorf("empty: %d %q", w.Code, w.Body)
	}
	_, a := e.upload(flat(t, red))
	for _, not := range []string{"", a, "000000000000", "../../etc"} { // the only one, even when it is the one not wanted
		w := e.fetch(not, "ptok")
		z, _ := os.ReadFile(e.s.file(a, ".z"))
		if h := w.Header(); w.Code != 200 || h.Get("X-Photo") != a || h.Get("Content-Type") != "application/octet-stream" ||
			h.Get("Content-Length") != fmt.Sprint(len(z)) || !bytes.Equal(w.Body.Bytes(), z) || len(inflate(t, w.Body.Bytes())) != 768000 {
			t.Errorf("not=%q: %d %v", not, w.Code, h)
		}
	}
	_, b := e.upload(flat(t, blue))
	seen := map[string]int{}
	for range 60 {
		if id := e.fetch(a, "ptok").Header().Get("X-Photo"); id != b {
			t.Fatalf("not=%s answered %s", a, id)
		}
		seen[e.fetch("", "ptok").Header().Get("X-Photo")]++
	}
	if seen[a] == 0 || seen[b] == 0 || len(seen) != 2 {
		t.Errorf("60 random picks: %v", seen)
	}
	os.Remove(e.s.file(b, ".z"))
	os.Remove(e.s.file(a, ".z"))
	if w := e.fetch(a, "ptok"); w.Code != 404 {
		t.Errorf("all gone: %d", w.Code)
	}
}

// The demo's photos are drawn, the same on every run, and can't be changed.
func TestDemoPhotos(t *testing.T) {
	e := newPh(t)
	e.s = newDemoPhotoStore()
	e.e.photos = e.s
	e.panel = http.NewServeMux()
	addPhotoRoute(e.panel, "ptok", e.s)
	ids, body := e.listed()
	if len(ids) != 3 || ids[0] == ids[1] || ids[1] == ids[2] || !strings.Contains(body, `"dir_ok":false`) {
		t.Fatalf("demo list: %s", body)
	}
	if code, msg := e.upload(flat(t, red)); code != 403 || msg != "not in the demo" {
		t.Errorf("demo upload: %d %s", code, msg)
	}
	if res, body := e.do("DELETE", "/api/v1/editor/photos/"+ids[0], edTok, nil, ""); res.StatusCode != 403 || !strings.Contains(body, "not in the demo") {
		t.Errorf("demo delete: %d %s", res.StatusCode, body)
	}
	dir := t.TempDir()
	if err := writeDemoPhotos(dir); err != nil {
		t.Fatal(err)
	}
	if es, _ := os.ReadDir(dir); len(es) != 3 {
		t.Errorf("demo-photo wrote %d files", len(es))
	}
	for i, id := range ids {
		res, thumb := e.get("/api/v1/editor/photos/" + id + "/thumb")
		if cfg, err := jpeg.DecodeConfig(strings.NewReader(thumb)); res.StatusCode != 200 || err != nil || cfg.Width != 240 || cfg.Height != 144 {
			t.Errorf("demo thumb %d: %d %v", i, res.StatusCode, err)
		}
		w := e.fetch(ids[(i+1)%3], "ptok")
		if w.Code != 200 || w.Header().Get("X-Photo") == ids[(i+1)%3] {
			t.Errorf("demo fetch: %d %s", w.Code, w.Header().Get("X-Photo"))
		}
		z, _ := e.s.read(id, ".z")
		raw, _ := os.ReadFile(filepath.Join(dir, fmt.Sprintf("photo-%d.raw", i)))
		if len(raw) != 768000 || !bytes.Equal(raw, inflate(t, z)) {
			t.Errorf("photo-%d.raw: %d bytes, the demo photo %s inflates to something else: %v", i, len(raw), id, !bytes.Equal(raw, inflate(t, z)))
		}
	}
	one, two := demoPictures(), demoPictures()
	for i := range one {
		if !reflect.DeepEqual(one[i].pix, two[i].pix) || one[i].w != 800 || one[i].h != 480 {
			t.Errorf("demo picture %d differs between runs", i)
		}
	}
	// the editor demo's data carries them: the list and each thumbnail
	b, err := editorDemo()
	var d struct {
		Photos struct {
			Photos []photo
			Max    int
		}
		PhotoThumbs map[string][]byte `json:"photo_thumbs"`
	}
	if err != nil || json.Unmarshal(b, &d) != nil || len(d.Photos.Photos) != 3 || d.Photos.Max != 200 || len(d.PhotoThumbs) != 3 {
		t.Fatalf("editor demo: %v, %d photos", err, len(d.Photos.Photos))
	}
	for _, p := range d.Photos.Photos {
		if _, err := jpeg.Decode(bytes.NewReader(d.PhotoThumbs[p.ID])); err != nil {
			t.Errorf("editor demo thumb %s: %v", p.ID, err)
		}
	}
}

func TestPhotoLayoutFields(t *testing.T) {
	// photo_s's range, with the tour's line
	for tour, want := range map[string]string{
		`{"photo_s":3}`:                 "tour photo_s 3: 5 to 600",
		`{"photos":true,"photo_s":601}`: "tour photo_s 601: 5 to 600",
		`{"photos":false,"clock":false,"skip":["Homelab","Planka","Weather"]}`: "tour has nothing to show",
	} {
		_, err := parseLayout([]byte(tourLayout(tour)))
		var le *layoutError
		if !errors.As(err, &le) || le.Line != 2 || le.Msg != want {
			t.Errorf("%s: %v", tour, err)
		}
	}
	// photos alone are the plain photo frame
	frame := `{"photos":true,"photo_s":45,"clock":false,"skip":["Homelab","Planka","Weather"]}`
	if got := servedTour(t, tourLayout(frame)); got != `{"on":true,"idle_s":300,"clock_s":60,"tab_s":20,"clock":false,"skip":[0,1,2],"photos":true,"photo_s":45}` {
		t.Errorf("photo frame: %s", got)
	}
	if got := servedTour(t, tourLayout(`{"photos":true}`)); !strings.HasSuffix(got, `"photos":true,"photo_s":30}`) {
		t.Errorf("photos on: %s", got)
	}
	for _, s := range []string{`{"photo_s":5}`, `{"photo_s":600}`} {
		if _, err := parseLayout([]byte(tourLayout(s))); err != nil {
			t.Errorf("%s: %v", s, err)
		}
	}

	// the background: one of four names, served as "bg", left out for none
	bg := func(v string) string {
		return "{\n\"tabs\": [{\"name\":\"A\",\"cards\":[]}],\n\"background\": " + v + "\n}"
	}
	for _, name := range backgrounds {
		l, err := parseLayout([]byte(bg(`"` + name + `"`)))
		if err != nil {
			t.Fatalf("%s: %v", name, err)
		}
		doc := string(encodeLayoutDoc(l))
		if has := strings.Contains(doc, `"skip":[],"photos":false,"photo_s":30},"bg":"`+name+`","tabs":[`); has != (name != "none") || (name == "none" && strings.Contains(doc, `"bg"`)) {
			t.Errorf("%s: served %s", name, doc)
		}
		back, err := parseLayout(handLayout(l))
		if err != nil || !reflect.DeepEqual(back, l) {
			t.Errorf("%s: round trip %v\n%s", name, err, handLayout(l))
		}
	}
	if l := mustLayout(t, `{"name":"A","cards":[]}`); strings.Contains(string(encodeLayoutDoc(l)), `"bg"`) || strings.Contains(string(handLayout(l)), "background") {
		t.Error("no background: one is written")
	}
	for v, shown := range map[string]string{`"x"`: "x", `"Dots"`: "Dots", `""`: "", `"a texture with a long name"`: "a texture with …"} {
		_, err := parseLayout([]byte(bg(v)))
		var le *layoutError
		if v == `""` { // empty is none
			if err != nil {
				t.Errorf("empty background: %v", err)
			}
			continue
		}
		if !errors.As(err, &le) || le.Line != 3 || le.Msg != "background '"+shown+"': none, dots, grid or lines" || len(le.Error()) > maxErrBytes {
			t.Errorf("background %s: %v", v, err)
		}
	}
	if _, err := parseLayout([]byte(bg(`7`))); err == nil {
		t.Error("a number passes as a background")
	}
	l, err := parseLayout([]byte(tourLayout(`{"photos":true,"photo_s":45}`)))
	if back, err2 := parseLayout(handLayout(l)); err != nil || err2 != nil || !reflect.DeepEqual(back, l) || !strings.Contains(string(handLayout(l)), `"photos": true, "photo_s": 45`) {
		t.Errorf("tour round trip: %v %v\n%s", err, err2, handLayout(l))
	}

	// the editor saves both, and reads its choices from sources
	e := srcEd(t)
	save := `{"tour":{"photos":true,"photo_s":20},"background":"grid","tabs":[{"name":"A","cards":[]}]}`
	if res, body := e.put(`"none"`, save); res.StatusCode != 200 {
		t.Fatalf("save: %d %s", res.StatusCode, body)
	}
	if f, _ := os.ReadFile(e.path); !strings.Contains(string(f), `"background": "grid"`) || !strings.Contains(string(f), `"photos": true, "photo_s": 20`) {
		t.Errorf("saved file: %s", f)
	}
	_, body := e.sources()
	var src struct {
		Tour        map[string]any `json:"tour"`
		Backgrounds []string       `json:"backgrounds"`
	}
	json.Unmarshal([]byte(body), &src)
	if src.Tour["photos"] != false || src.Tour["photo_s"] != 30.0 || src.Tour["photo_s_min"] != 5.0 || src.Tour["photo_s_max"] != 600.0 ||
		fmt.Sprint(src.Backgrounds) != "[none dots grid lines]" {
		t.Errorf("sources: tour %v, backgrounds %v", src.Tour, src.Backgrounds)
	}
}
