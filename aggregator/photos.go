package main

import (
	"bytes"
	"crypto/sha256"
	"encoding/binary"
	"encoding/hex"
	"errors"
	"fmt"
	"image"
	"image/color"
	"image/jpeg"
	_ "image/png" // uploads are JPEG or PNG
	"io"
	"log"
	"math"
	"math/rand/v2"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
)

// Photo mode: pictures uploaded in the editor, each cut and scaled once to what the panel shows (800x480 RGB565,
// zlib-compressed like the sky pictures) and handed to the panel one at random. Neither the original nor its file
// name is kept, and nothing here logs more of a photo than its id and sizes.

const (
	photoW, photoH = 800, 480
	thumbW, thumbH = 240, 144
	photoRawBytes  = photoW * photoH * 2 // what a picture inflates to
	// panelAspect: the panel's pixels are this much wider than tall (PANEL_ASPECT in the firmware), so the part of
	// a photo that fills the screen undistorted is 800 x 1.0587 : 480, about 847:480.
	panelAspect = 1.0587
	maxPhotos   = 200
	maxUpload   = 25 << 20 // bytes
	// What a picture may decode to, checked from the file's header before anything is decoded. The ceilings follow
	// what the decoder allocates: an 8-bit picture a few bytes a pixel, a 16-bit one twice that, and a progressive
	// JPEG also keeps every coefficient (about 6 more bytes a pixel) until its last scan.
	maxPixels     = 60_000_000
	maxPixels16   = 30_000_000
	maxPixelsProg = 20_000_000
	uploadTimeout = 2 * time.Minute // for an upload's body to arrive; a stalled one then lets the next in
)

var photoIDRe = regexp.MustCompile(`^[0-9a-f]{12}$`)

// picture is w x h RGB, each channel 0..255 as a float (not rounded, so the dither works on the real values).
type picture struct {
	w, h int
	pix  []float32
}

func newPicture(w, h int) *picture { return &picture{w, h, make([]float32, w*h*3)} }

func (p *picture) at(x, y int) (r, g, b float32) {
	i := (y*p.w + x) * 3
	return p.pix[i], p.pix[i+1], p.pix[i+2]
}

func (p *picture) rgba() *image.RGBA {
	img := image.NewRGBA(image.Rect(0, 0, p.w, p.h))
	for i := 0; i < p.w*p.h; i++ {
		for c := range 3 {
			img.Pix[i*4+c] = uint8(min(max(p.pix[i*3+c], 0), 255) + 0.5)
		}
		img.Pix[i*4+3] = 255
	}
	return img
}

// exifOrientation is a JPEG's EXIF orientation (tag 0x0112), 1 to 8; 1 (as stored) when it has none or it can't be
// read. Nothing else of the EXIF block is looked at.
func exifOrientation(b []byte) int {
	o := 1
	jpegSegments(b, func(m byte, seg []byte) bool {
		if m != 0xE1 || !bytes.HasPrefix(seg, []byte("Exif\x00\x00")) {
			return true
		}
		o = tiffOrientation(seg[6:])
		return false
	})
	return o
}

// jpegProgressive: the JPEG's frame header is SOF2 (progressive), found as a marker segment, not as bytes that
// happen to sit inside another segment.
func jpegProgressive(b []byte) (prog bool) {
	jpegSegments(b, func(m byte, _ []byte) bool {
		prog = m == 0xC2
		return !prog
	})
	return prog
}

// jpegSegments walks a JPEG's marker segments from its start up to the first scan (where the picture's data
// begins), calling f with each one's marker and payload until f says stop. A file that isn't laid out as segments
// ends the walk.
func jpegSegments(b []byte, f func(marker byte, seg []byte) bool) {
	if len(b) < 4 || b[0] != 0xFF || b[1] != 0xD8 {
		return
	}
	for i := 2; i+4 <= len(b); {
		if b[i] != 0xFF {
			return
		}
		m := b[i+1]
		if m == 0xFF { // a fill byte
			i++
			continue
		}
		n := int(binary.BigEndian.Uint16(b[i+2:]))
		if m == 0xDA || m == 0xD9 || n < 2 || i+2+n > len(b) || !f(m, b[i+4:i+2+n]) {
			return
		}
		i += 2 + n
	}
}

func tiffOrientation(t []byte) int {
	if len(t) < 8 {
		return 1
	}
	var bo binary.ByteOrder = binary.LittleEndian
	switch string(t[:2]) {
	case "II":
	case "MM":
		bo = binary.BigEndian
	default:
		return 1
	}
	off := int64(bo.Uint32(t[4:]))
	if bo.Uint16(t[2:]) != 42 || off < 8 || off > int64(len(t))-2 {
		return 1
	}
	n := int64(bo.Uint16(t[off:]))
	for e := off + 2; n > 0 && e+12 <= int64(len(t)); n, e = n-1, e+12 {
		if bo.Uint16(t[e:]) != 0x0112 {
			continue
		}
		if v := int(bo.Uint16(t[e+8:])); bo.Uint16(t[e+2:]) == 3 && v >= 1 && v <= 8 { // a SHORT
			return v
		}
		return 1
	}
	return 1
}

// tap is one source row or column's share of a destination one.
type tap struct {
	i int
	w float32
}

// axisTaps says, for each of n destination pixels along one axis, which of the source's size pixels make it up, the
// source span being cl long from c0: their covered fractions when shrinking (area averaging), the two nearest when
// enlarging (bilinear).
func axisTaps(n int, c0, cl float64, size int) [][]tap {
	out, scale := make([][]tap, n), cl/float64(n)
	in := func(i int) int { return min(max(i, 0), size-1) }
	for d := range out {
		if scale < 1 {
			c := c0 + (float64(d)+0.5)*scale - 0.5
			f := math.Floor(c)
			out[d] = []tap{{in(int(f)), float32(1 - (c - f))}, {in(int(f) + 1), float32(c - f)}}
			continue
		}
		a := c0 + float64(d)*scale
		b := a + scale
		for s := int(math.Floor(a)); float64(s) < b; s++ {
			if w := math.Min(float64(s+1), b) - math.Max(float64(s), a); w > 1e-9 {
				out[d] = append(out[d], tap{in(s), float32(w / scale)})
			}
		}
	}
	return out
}

// resample scales the cw x ch part at (cx, cy) of a sw x sh source to dw x dh.
func resample(get func(x, y int) (r, g, b float32), sw, sh int, cx, cy, cw, ch float64, dw, dh int) *picture {
	xt, yt := axisTaps(dw, cx, cw, sw), axisTaps(dh, cy, ch, sh)
	out := newPicture(dw, dh)
	for y := range dh {
		for x := range dw {
			var r, g, b float32
			for _, ty := range yt[y] {
				for _, tx := range xt[x] {
					pr, pg, pb := get(tx.i, ty.i)
					w := tx.w * ty.w
					r, g, b = r+w*pr, g+w*pg, b+w*pb
				}
			}
			i := (y*dw + x) * 3
			out.pix[i], out.pix[i+1], out.pix[i+2] = r, g, b
		}
	}
	return out
}

// fitPanel turns a decoded image, stored with EXIF orientation o, upright, cuts the centre part that fills the panel
// (cover: nothing is letterboxed) and scales it to the panel's 800x480. Transparency shows black.
func fitPanel(img image.Image, o int) *picture {
	bd := img.Bounds()
	w, h := bd.Dx(), bd.Dy()
	px := func(x, y int) (r, g, b float32) {
		cr, cg, cb, _ := img.At(bd.Min.X+x, bd.Min.Y+y).RGBA()
		return float32(cr >> 8), float32(cg >> 8), float32(cb >> 8)
	}
	if ri, ok := img.(image.RGBA64Image); ok { // every image/jpeg and image/png result: no interface value per pixel
		px = func(x, y int) (r, g, b float32) {
			c := ri.RGBA64At(bd.Min.X+x, bd.Min.Y+y)
			return float32(c.R >> 8), float32(c.G >> 8), float32(c.B >> 8)
		}
	}
	// (u, v) is a pixel of the upright picture; the EXIF value says where the stored rows and columns lie in it.
	get, W, H := px, w, h
	switch o {
	case 2: // mirrored left to right
		get = func(u, v int) (r, g, b float32) { return px(w-1-u, v) }
	case 3: // upside down
		get = func(u, v int) (r, g, b float32) { return px(w-1-u, h-1-v) }
	case 4: // mirrored top to bottom
		get = func(u, v int) (r, g, b float32) { return px(u, h-1-v) }
	case 5: // row 0 is the left side, column 0 the top
		get, W, H = func(u, v int) (r, g, b float32) { return px(v, u) }, h, w
	case 6: // row 0 is the right side, column 0 the top (a phone held upright)
		get, W, H = func(u, v int) (r, g, b float32) { return px(v, h-1-u) }, h, w
	case 7: // row 0 is the right side, column 0 the bottom
		get, W, H = func(u, v int) (r, g, b float32) { return px(w-1-v, h-1-u) }, h, w
	case 8: // row 0 is the left side, column 0 the bottom
		get, W, H = func(u, v int) (r, g, b float32) { return px(w-1-v, u) }, h, w
	}
	cw, ch, want := float64(W), float64(H), photoW*panelAspect/photoH
	if cw/ch > want {
		cw = ch * want
	} else {
		ch = cw / want
	}
	return resample(get, W, H, (float64(W)-cw)/2, (float64(H)-ch)/2, cw, ch, photoW, photoH)
}

// bayer8 is the 8x8 ordered-dither matrix, 0..63.
var bayer8 = [8][8]float32{
	{0, 32, 8, 40, 2, 34, 10, 42}, {48, 16, 56, 24, 50, 18, 58, 26}, {12, 44, 4, 36, 14, 46, 6, 38}, {60, 28, 52, 20, 62, 30, 54, 22},
	{3, 35, 11, 43, 1, 33, 9, 41}, {51, 19, 59, 27, 49, 17, 57, 25}, {15, 47, 7, 39, 13, 45, 5, 37}, {63, 31, 55, 23, 61, 29, 53, 21},
}

// toRGB565 packs p as little-endian RGB565, rows top to bottom (the sky pictures' layout). With dither each pixel
// is rounded up or down by an 8x8 Bayer pattern, so a slow gradient keeps its average instead of banding on the
// panel's 5 and 6 bits.
func toRGB565(p *picture, dither bool) []byte {
	raw := make([]byte, 0, p.w*p.h*2)
	for y := range p.h {
		for x := range p.w {
			t := float32(0.5) // plain rounding
			if dither {
				t = (bayer8[y&7][x&7] + 0.5) / 64
			}
			q := func(v, levels float32) uint16 { return uint16(min(max(v*levels/255+t, 0), levels)) }
			r, g, b := p.at(x, y)
			raw = binary.LittleEndian.AppendUint16(raw, q(r, 31)<<11|q(g, 63)<<5|q(b, 31))
		}
	}
	return raw
}

// processPhoto turns an uploaded file into the panel's picture (raw RGB565, photoRawBytes long) and the editor's
// JPEG thumbnail, both of the same cut. Its errors carry the status to answer.
func processPhoto(data []byte) (raw, thumb []byte, err error) {
	unknown := httpErr{http.StatusUnsupportedMediaType, "JPEG or PNG only"}
	cfg, format, err := image.DecodeConfig(bytes.NewReader(data))
	if err != nil || (format != "jpeg" && format != "png") || cfg.Width < 1 || cfg.Height < 1 {
		return nil, nil, unknown
	}
	limit := int64(maxPixels) // before decoding: the header alone says how much memory it takes
	switch cfg.ColorModel {
	case color.RGBA64Model, color.NRGBA64Model, color.Gray16Model, color.Alpha16Model:
		limit = maxPixels16
	}
	if format == "jpeg" && jpegProgressive(data) {
		limit = maxPixelsProg
	}
	if int64(cfg.Width)*int64(cfg.Height) > limit {
		return nil, nil, httpErr{http.StatusRequestEntityTooLarge, "too large"}
	}
	img, _, err := image.Decode(bytes.NewReader(data))
	if err != nil {
		return nil, nil, unknown
	}
	o := 1
	if format == "jpeg" {
		o = exifOrientation(data)
	}
	pic := fitPanel(img, o)
	return toRGB565(pic, true), thumbJPEG(pic), nil
}

func thumbJPEG(pic *picture) []byte {
	var b bytes.Buffer
	th := resample(pic.at, pic.w, pic.h, 0, 0, float64(pic.w), float64(pic.h), thumbW, thumbH)
	jpeg.Encode(&b, th.rgba(), &jpeg.Options{Quality: 80}) // into memory: can't fail
	return b.Bytes()
}

// photo is one entry of the editor's list.
type photo struct {
	ID    string `json:"id"`
	Added int64  `json:"added"` // unix seconds
	Bytes int64  `json:"bytes"` // of the compressed picture
}

// photoStore keeps the photos in dir: <id>.z (the picture, as served) and <id>.jpg (the thumbnail), the id being
// 12 hex characters of the SHA-256 of the picture's pixels, so the same picture twice is one photo. The folder is
// the list. In demo mode it holds three drawn pictures instead and takes no changes.
type photoStore struct {
	dir    string // "": nowhere to keep photos (PHOTOS_DIR and NOTES_FILE unset)
	max    int
	rename func(from, to string) error // os.Rename; tests make it fail
	wait   time.Duration               // uploadTimeout; tests shorten it
	busy   sync.Mutex                  // one upload, so one decode, at a time
	demo   []demoPhoto
}

type demoPhoto struct {
	photo
	z, thumb []byte
}

// photosDir is PHOTOS_DIR, else photos/ next to NOTES_FILE, else "".
func photosDir(getenv func(string) string) string {
	if d := getenv("PHOTOS_DIR"); d != "" {
		return d
	}
	if n := getenv("NOTES_FILE"); n != "" {
		return filepath.Join(filepath.Dir(n), "photos")
	}
	return ""
}

func newPhotoStore(dir string) *photoStore {
	if dir != "" { // what a write cut short by a restart left behind: temp files, and a thumbnail whose picture never came
		stale, _ := filepath.Glob(filepath.Join(dir, "*.tmp"))
		for _, f := range stale {
			os.Remove(f)
		}
		thumbs, _ := filepath.Glob(filepath.Join(dir, "*.jpg"))
		for _, f := range thumbs {
			id := strings.TrimSuffix(filepath.Base(f), ".jpg")
			if !photoIDRe.MatchString(id) { // only files named like ours
				continue
			}
			z := filepath.Join(dir, id+".z")
			if fi, err := os.Stat(z); err == nil && fi.Size() == 0 { // a picture that never reached the disk
				os.Remove(z)
			}
			if _, err := os.Stat(z); errors.Is(err, os.ErrNotExist) {
				os.Remove(f)
			}
		}
	}
	return &photoStore{dir: dir, max: maxPhotos, rename: os.Rename, wait: uploadTimeout}
}

func (s *photoStore) file(id, ext string) string { return filepath.Join(s.dir, id+ext) }

// list is the photos, newest first. An empty <id>.z (what a crash before the data reached the disk can leave) is none.
func (s *photoStore) list() []photo {
	out := []photo{}
	for _, d := range s.demo {
		out = append(out, d.photo)
	}
	if s.dir == "" || s.demo != nil {
		return out
	}
	es, _ := os.ReadDir(s.dir) // no folder yet: none
	for _, e := range es {
		id, isZ := strings.CutSuffix(e.Name(), ".z")
		if fi, err := e.Info(); isZ && photoIDRe.MatchString(id) && err == nil && fi.Mode().IsRegular() && fi.Size() > 0 {
			out = append(out, photo{id, fi.ModTime().Unix(), fi.Size()})
		}
	}
	sort.Slice(out, func(i, j int) bool {
		if out[i].Added != out[j].Added {
			return out[i].Added > out[j].Added
		}
		return out[i].ID < out[j].ID
	})
	return out
}

// dirOK: uploads have somewhere to go.
func (s *photoStore) dirOK() bool {
	return s.demo == nil && s.dir != "" && os.MkdirAll(s.dir, 0o700) == nil
}

// add processes an upload and keeps it; created is false when that picture was already there. A refusal or a failed
// write leaves nothing behind. The caller holds busy.
func (s *photoStore) add(data []byte) (id string, created bool, err error) {
	raw, thumb, err := processPhoto(data)
	if err != nil {
		return "", false, err
	}
	sum := sha256.Sum256(raw)
	id = hex.EncodeToString(sum[:6])
	if fi, err := os.Stat(s.file(id, ".z")); err == nil && fi.Size() > 0 { // an empty one is no photo: write it again
		return id, false, nil
	}
	if len(s.list()) >= s.max {
		return "", false, httpErr{http.StatusConflict, strconv.Itoa(s.max) + " photos is the most"}
	}
	z, err := zlibPack(raw)
	if err == nil {
		err = os.MkdirAll(s.dir, 0o700)
	}
	put := func(ext string, b []byte) error {
		tmp := s.file(id, ext+".tmp")
		err := writeSyncedMode(tmp, b, 0o600) // on the disk before it gets its name
		if err == nil {
			err = s.rename(tmp, s.file(id, ext))
		}
		if err != nil {
			os.Remove(tmp)
		}
		return err
	}
	if err == nil {
		err = put(".jpg", thumb)
	}
	if err == nil {
		err = put(".z", z) // last: the picture is what makes it a photo
	}
	if err != nil {
		os.Remove(s.file(id, ".jpg"))
		log.Printf("photos: can't keep %s: %v", id, err)
		return "", false, httpErr{http.StatusInternalServerError, "can't write to the photos folder"}
	}
	log.Printf("photos: added %s (%d bytes uploaded, %d kept)", id, len(data), len(z)+len(thumb))
	return id, true, nil
}

// remove deletes a photo; false when there is none of that id.
func (s *photoStore) remove(id string) bool {
	if !photoIDRe.MatchString(id) || s.dir == "" || os.Remove(s.file(id, ".z")) != nil {
		return false
	}
	os.Remove(s.file(id, ".jpg"))
	log.Printf("photos: deleted %s", id)
	return true
}

// read is a photo's picture (ext ".z") or thumbnail (".jpg").
func (s *photoStore) read(id, ext string) ([]byte, bool) {
	for _, d := range s.demo {
		if d.ID == id {
			return map[string][]byte{".z": d.z, ".jpg": d.thumb}[ext], true
		}
	}
	if !photoIDRe.MatchString(id) || s.dir == "" || s.demo != nil {
		return nil, false
	}
	b, err := os.ReadFile(s.file(id, ext))
	return b, err == nil
}

// pick is a random photo other than not; the only one there is even if it is not. n is how many photos there are.
func (s *photoStore) pick(not string) (id string, z []byte, n int, ok bool) {
	var ids []string
	all := s.list()
	for _, p := range all {
		if p.ID != not {
			ids = append(ids, p.ID)
		}
	}
	if len(ids) == 0 {
		ids = []string{not} // read says whether it exists
	}
	id = ids[rand.IntN(len(ids))]
	z, ok = s.read(id, ".z")
	return id, z, len(all), ok && len(z) > 0
}

// addPhotoRoute is the panel's one photo route: GET /api/v1/photo?not=<id> answers a random picture other than
// not, its id in X-Photo and the number of photos in X-Photos (1: asking again gets the same one); 404 "no photos"
// when there are none.
func addPhotoRoute(mux *http.ServeMux, token string, s *photoStore) {
	mux.HandleFunc("GET /api/v1/photo", auth(token, func(w http.ResponseWriter, r *http.Request) {
		id, z, n, ok := s.pick(r.URL.Query().Get("not"))
		if !ok {
			http.Error(w, "no photos", http.StatusNotFound)
			return
		}
		h := w.Header()
		h.Set("X-Photo", id)
		h.Set("X-Photos", strconv.Itoa(n))
		h.Set("Content-Type", "application/octet-stream")
		h.Set("Content-Length", strconv.Itoa(len(z)))
		h.Set("Cache-Control", "no-store") // the next answer is another picture
		w.Write(z)
	}))
}

func photoFail(w http.ResponseWriter, code int, msg string) {
	editorJSON(w, code, map[string]string{"message": msg})
}

// photoList is GET /api/v1/editor/photos.
func (e *editor) photoList(w http.ResponseWriter, r *http.Request) {
	editorJSON(w, 200, map[string]any{"photos": e.photos.list(), "max": e.photos.max, "dir_ok": e.photos.dirOK()})
}

// photoUpload is POST /api/v1/editor/photos: the body is one image file. 201 {"id"}, or 200 when that picture was
// already there.
func (e *editor) photoUpload(w http.ResponseWriter, r *http.Request) {
	s := e.photos
	switch {
	case s.demo != nil:
		photoFail(w, http.StatusForbidden, "not in the demo")
		return
	case s.dir == "":
		photoFail(w, http.StatusServiceUnavailable, "set PHOTOS_DIR")
		return
	case !s.busy.TryLock():
		photoFail(w, http.StatusTooManyRequests, "busy, try again")
		return
	}
	defer s.busy.Unlock()
	tooBig := func() { photoFail(w, http.StatusRequestEntityTooLarge, "over 25 MB") }
	if r.ContentLength > maxUpload {
		tooBig()
		return
	}
	// The body has s.wait to arrive: an upload that stalls gives the lock back instead of shutting the others out.
	rc := http.NewResponseController(w)
	rc.SetReadDeadline(time.Now().Add(s.wait)) // not every ResponseWriter can (a test's recorder): then no deadline
	data, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxUpload))
	rc.SetReadDeadline(time.Time{})
	if err != nil {
		var mb *http.MaxBytesError
		if errors.As(err, &mb) {
			tooBig()
		} else if errors.Is(err, os.ErrDeadlineExceeded) {
			photoFail(w, http.StatusRequestTimeout, "the upload took too long")
		} else {
			photoFail(w, http.StatusBadRequest, "the upload was cut short")
		}
		return
	}
	id, created, err := s.add(data)
	if err != nil {
		code := http.StatusInternalServerError
		var he httpErr
		if errors.As(err, &he) {
			code = he.code
		}
		photoFail(w, code, err.Error())
		return
	}
	code := http.StatusOK
	if created {
		code = http.StatusCreated
	}
	editorJSON(w, code, map[string]string{"id": id})
}

// photoThumb is GET /api/v1/editor/photos/{id}/thumb: the 240x144 JPEG.
func (e *editor) photoThumb(w http.ResponseWriter, r *http.Request) {
	b, ok := e.photos.read(r.PathValue("id"), ".jpg")
	if !ok {
		photoFail(w, http.StatusNotFound, "no such photo")
		return
	}
	w.Header().Set("Content-Type", "image/jpeg")
	w.Header().Set("Cache-Control", "private, max-age=31536000, immutable") // the id is the picture's hash
	w.Write(b)
}

// photoDelete is DELETE /api/v1/editor/photos/{id}.
func (e *editor) photoDelete(w http.ResponseWriter, r *http.Request) {
	switch {
	case e.photos.demo != nil:
		photoFail(w, http.StatusForbidden, "not in the demo")
	case !e.photos.remove(r.PathValue("id")):
		photoFail(w, http.StatusNotFound, "no such photo")
	default:
		w.WriteHeader(http.StatusNoContent)
	}
}

// The demo's pictures, drawn here: no photograph ships with the code.

type rgbF [3]float64

func mixRGB(a, b rgbF, t float64) rgbF {
	t = min(max(t, 0), 1)
	return rgbF{a[0] + (b[0]-a[0])*t, a[1] + (b[1]-a[1])*t, a[2] + (b[2]-a[2])*t}
}

// ridge is a line of hills: everything below base + amp x (two sines of x) is col.
type ridge struct {
	base, amp, l1, l2, p1, p2 float64
	col                       rgbF
}

func (h ridge) over(c rgbF, x, y float64) rgbF {
	top := h.base + h.amp*(math.Sin(x/h.l1+h.p1)+0.45*math.Sin(x/h.l2+h.p2))
	return mixRGB(c, h.col, y-top+0.5) // one pixel of soft edge
}

// drawPicture fills the panel's 800x480 from f, which sees square units (x 0..847, y 0..480): a circle drawn there
// is round on the panel, whose pixels are wider than tall.
func drawPicture(f func(x, y float64) rgbF) *picture {
	p := newPicture(photoW, photoH)
	for py := range photoH {
		for px := range photoW {
			c := f((float64(px)+0.5)*panelAspect, float64(py)+0.5)
			for k := range 3 {
				p.pix[(py*photoW+px)*3+k] = float32(min(max(c[k], 0), 1) * 255)
			}
		}
	}
	return p
}

// demoPictures: hills at dusk with the sun going down, a crescent moon over a starry ridge, and a flat sunrise of
// rings over water.
func demoPictures() []*picture {
	dusk := func(x, y float64) rgbF {
		stops := []struct {
			at float64
			c  rgbF
		}{{0, rgbF{.09, .08, .24}}, {.35, rgbF{.36, .16, .40}}, {.58, rgbF{.86, .36, .36}}, {.72, rgbF{.98, .62, .34}}, {1, rgbF{1, .80, .50}}}
		c, t := stops[0].c, y/photoH
		for i := 1; i < len(stops); i++ {
			if t >= stops[i-1].at {
				c = mixRGB(stops[i-1].c, stops[i].c, (t-stops[i-1].at)/(stops[i].at-stops[i-1].at))
			}
		}
		d := math.Hypot(x-590, y-312)
		glow := 0.45 * math.Exp(-d/110)
		c = rgbF{c[0] + glow, c[1] + glow*.55, c[2] + glow*.25}
		c = mixRGB(c, rgbF{1, .93, .74}, 44.5-d)
		for _, h := range []ridge{
			{332, 22, 95, 37, 0.4, 1.9, rgbF{.55, .33, .45}}, {374, 26, 70, 29, 2.2, 0.3, rgbF{.36, .20, .36}},
			{414, 20, 120, 41, 4.0, 2.6, rgbF{.20, .11, .25}}, {450, 16, 60, 23, 1.1, 5.0, rgbF{.09, .05, .14}},
		} {
			c = h.over(c, x, y)
		}
		return c
	}
	night := func(x, y float64) rgbF {
		c := mixRGB(rgbF{.015, .02, .07}, rgbF{.06, .11, .24}, math.Pow(y/photoH, 1.3))
		const cell = 26.0 // at most one star to a cell, kept off its edges
		cx, cy := math.Floor(x/cell), math.Floor(y/cell)
		n := uint32(int32(cx))*73856093 ^ uint32(int32(cy))*19349663
		n ^= n >> 13
		n *= 0x5bd1e995
		n ^= n >> 15
		if u := func(k uint) float64 { return float64(n>>k&0xff) / 255 }; n%100 < 55 {
			d := math.Hypot(x-(cx+.15+.7*u(0))*cell, y-(cy+.15+.7*u(8))*cell) / (0.7 + 0.9*u(16))
			s := math.Exp(-d*d) * (0.25 + 0.75*u(24)*u(24)) * min(max((400-y)/150, 0), 1)
			c = rgbF{c[0] + .90*s, c[1] + .93*s, c[2] + s}
		}
		d := math.Hypot(x-640, y-125)
		glow := 0.30 * math.Exp(-d/85)
		c = rgbF{c[0] + .55*glow, c[1] + .62*glow, c[2] + .80*glow}
		disc, dark := min(max(40.5-d, 0), 1), min(max(38.5-math.Hypot(x-658, y-116), 0), 1)
		c = mixRGB(c, rgbF{.10, .13, .22}, disc*dark*.7) // the unlit part, just visible
		c = mixRGB(c, rgbF{.96, .95, .86}, disc*(1-dark))
		c = ridge{388, 30, 110, 43, 0.8, 3.1, rgbF{.035, .06, .13}}.over(c, x, y)
		return ridge{432, 22, 75, 31, 2.9, 0.6, rgbF{.015, .025, .06}}.over(c, x, y)
	}
	sunrise := func(x, y float64) rgbF {
		bg := mixRGB(rgbF{.99, .86, .70}, rgbF{.97, .60, .47}, y/photoH)
		const band = 62.0 // flat rings round the sun, each a step nearer the sky's colour
		k := math.Hypot(x-423.5, y-372) / band
		step := math.Floor(k) + min(max((k-math.Floor(k))*band-(band-1), 0), 1)
		c := mixRGB(rgbF{1, .95, .74}, bg, step/6)
		for _, h := range []ridge{
			{392, 12, 85, 31, 0.0, 1.3, rgbF{.16, .47, .52}}, {424, 10, 60, 27, 2.0, 4.1, rgbF{.10, .36, .45}},
			{454, 9, 100, 35, 3.3, 0.9, rgbF{.05, .24, .36}},
		} {
			c = h.over(c, x, y)
		}
		return c
	}
	return []*picture{drawPicture(dusk), drawPicture(night), drawPicture(sunrise)}
}

// demoPhotos are the demo's three photos, made once.
var demoPhotos = sync.OnceValue(func() []demoPhoto {
	var out []demoPhoto
	for i, pic := range demoPictures() {
		raw := toRGB565(pic, true)
		z, _ := zlibPack(raw) // into memory: can't fail
		sum := sha256.Sum256(raw)
		out = append(out, demoPhoto{photo{hex.EncodeToString(sum[:6]), editorDemoNow - int64(i)*86400, int64(len(z))}, z, thumbJPEG(pic)})
	}
	return out
})

// newDemoPhotoStore is DEMO=1's photos: the drawn pictures, read-only.
func newDemoPhotoStore() *photoStore {
	s := newPhotoStore("")
	s.demo = demoPhotos()
	return s
}

// writeDemoPhotos is `deskpanel demo-photo <dir>`: the demo pictures as the panel holds them once inflated, raw
// little-endian RGB565, in photo-0.raw, photo-1.raw and photo-2.raw.
func writeDemoPhotos(dir string) error {
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	for i, pic := range demoPictures() {
		if err := os.WriteFile(filepath.Join(dir, fmt.Sprintf("photo-%d.raw", i)), toRGB565(pic, true), 0o644); err != nil {
			return err
		}
	}
	return nil
}
