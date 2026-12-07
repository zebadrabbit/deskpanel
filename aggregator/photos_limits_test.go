package main

import (
	"encoding/binary"
	"errors"
	"hash/crc32"
	"image"
	"image/color"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"slices"
	"testing"
	"time"
)

// pngHead is a PNG that ends after its header: enough for the size and bit depth to be read, nothing to decode.
// ctype: 0 grey, 2 RGB, 6 RGBA.
func pngHead(w, h uint32, depth, ctype byte) []byte {
	ihdr := binary.BigEndian.AppendUint32(binary.BigEndian.AppendUint32([]byte("IHDR"), w), h)
	ihdr = append(ihdr, depth, ctype, 0, 0, 0)
	out := binary.BigEndian.AppendUint32([]byte("\x89PNG\r\n\x1a\n"), 13)
	return binary.BigEndian.AppendUint32(append(out, ihdr...), crc32.ChecksumIEEE(ihdr))
}

// jpegHead is a JPEG that ends after its frame header (sof 0xC0 baseline, 0xC2 progressive), with extra segments
// before it.
func jpegHead(sof byte, w, h uint16, extra ...byte) []byte {
	b := []byte{0xFF, 0xD8, 0xFF, 0xE0, 0, 16, 'J', 'F', 'I', 'F', 0, 1, 1, 0, 0, 1, 0, 1, 0, 0}
	b = append(b, extra...)
	return append(b, 0xFF, sof, 0, 17, 8, byte(h>>8), byte(h), byte(w>>8), byte(w), 3, 1, 0x22, 0, 2, 0x11, 1, 3, 0x11, 1)
}

// The ceiling follows what the decoder would allocate: 60 MP for 8-bit pictures, 30 for 16-bit ones, 20 for a
// progressive JPEG. All from the header, before anything is decoded: a file under its ceiling here has no picture
// data, so it gets as far as the decoder and is refused there (415).
func TestPhotoMemoryCeilings(t *testing.T) {
	app1 := []byte{0xFF, 0xE1, 0, 6, 0xFF, 0xC2, 0, 17} // a segment whose payload looks like a progressive frame header
	for name, tc := range map[string]struct {
		data []byte
		code int
	}{
		"8-bit PNG, 30.6 MP":                 {pngHead(6000, 5100, 8, 2), 415},
		"8-bit PNG, 61 MP":                   {pngHead(10000, 6100, 8, 2), 413},
		"16-bit RGB PNG, 30 MP":              {pngHead(6000, 5000, 16, 2), 415},
		"16-bit RGB PNG, 30.6 MP":            {pngHead(6000, 5100, 16, 2), 413},
		"16-bit RGBA PNG, 30.6 MP":           {pngHead(6000, 5100, 16, 6), 413},
		"16-bit grey PNG, 30.6 MP":           {pngHead(6000, 5100, 16, 0), 413},
		"8-bit grey PNG, 30.6 MP":            {pngHead(6000, 5100, 8, 0), 415},
		"baseline JPEG, 20.5 MP":             {jpegHead(0xC0, 5000, 4100), 415},
		"baseline JPEG, 64 MP":               {jpegHead(0xC0, 8000, 8000), 413},
		"progressive JPEG, 20 MP":            {jpegHead(0xC2, 5000, 4000), 415},
		"progressive JPEG, 20.5 MP":          {jpegHead(0xC2, 5000, 4100), 413},
		"progressive after other segments":   {jpegHead(0xC2, 5000, 4100, app1...), 413},
		"baseline, FF C2 inside a segment":   {jpegHead(0xC0, 5000, 4100, app1...), 415},
		"baseline 64 MP, FF C2 in a segment": {jpegHead(0xC0, 8000, 8000, app1...), 413},
	} {
		_, _, err := processPhoto(tc.data)
		var he httpErr
		if !errors.As(err, &he) || he.code != tc.code || (tc.code == 413 && he.msg != "too large") {
			t.Errorf("%s: %v, want %d", name, err, tc.code)
		}
	}
	if !jpegProgressive(jpegHead(0xC2, 8, 8)) || jpegProgressive(jpegHead(0xC0, 8, 8, app1...)) ||
		jpegProgressive(jpegOf(t, fill(16, 16, func(int, int) color.RGBA { return red }))) || jpegProgressive([]byte("\xff\xc2")) || jpegProgressive(nil) {
		t.Error("jpegProgressive")
	}
	// a real 16-bit picture under its ceiling is taken like any other
	deep := image.NewRGBA64(image.Rect(0, 0, 64, 40))
	for i := range deep.Pix {
		deep.Pix[i] = 0xFF
	}
	if raw := process(t, pngOf(t, deep)); !isColour(raw, 400, 240, white) {
		t.Error("16-bit PNG")
	}
}

// An upload whose body stops arriving is given up on, and the next upload gets its turn.
func TestPhotoUploadStalls(t *testing.T) {
	e := newPh(t)
	e.s.wait = 200 * time.Millisecond
	pr, pw := io.Pipe()
	req, _ := http.NewRequest("POST", e.srv.URL+"/api/v1/editor/photos", pr)
	req.Header.Set("Authorization", "Bearer "+edTok)
	answer := make(chan int, 1)
	go func() {
		res, err := http.DefaultClient.Do(req)
		if err != nil {
			answer <- 0 // the server hung up: as good as a 408
			return
		}
		res.Body.Close()
		answer <- res.StatusCode
	}()
	go pw.Write(flat(t, red)[:20]) // the start of a picture, then nothing
	select {
	case code := <-answer:
		if code != 408 && code != 0 {
			t.Errorf("stalled upload answered %d", code)
		}
	case <-time.After(10 * time.Second):
		t.Fatal("a stalled upload was never given up on")
	}
	pw.Close()
	if code, id := e.upload(flat(t, blue)); code != 201 || len(e.files()) != 2 {
		t.Errorf("the upload after a stalled one: %d %s, files %v", code, id, e.files())
	}
}

// What a crash can leave behind is no photo: an empty picture file isn't listed, served or counted, and a restart
// clears it and any thumbnail without its picture. X-Photos tells the panel how many there are.
func TestPhotoLeftovers(t *testing.T) {
	e := newPh(t)
	_, a := e.upload(flat(t, red))
	if w := e.fetch("", "ptok"); w.Header().Get("X-Photos") != "1" || w.Header().Get("X-Photo") != a {
		t.Errorf("one photo: X-Photos %q", w.Header().Get("X-Photos"))
	}
	_, b := e.upload(flat(t, blue))
	for _, not := range []string{"", a, "junk"} {
		if w := e.fetch(not, "ptok"); w.Header().Get("X-Photos") != "2" {
			t.Errorf("two photos, not=%q: X-Photos %q", not, w.Header().Get("X-Photos"))
		}
	}
	// b's picture was cut to nothing; an orphan thumbnail; someone else's file
	os.Truncate(e.s.file(b, ".z"), 0)
	os.WriteFile(e.s.file("0123456789ab", ".jpg"), []byte("thumb"), 0o600)
	os.WriteFile(filepath.Join(e.s.dir, "holiday.jpg"), []byte("not ours"), 0o600)
	if ids, _ := e.listed(); !slices.Equal(ids, []string{a}) {
		t.Errorf("listed with an empty picture: %v", ids)
	}
	for range 20 {
		if w := e.fetch(a, "ptok"); w.Code != 200 || w.Header().Get("X-Photo") != a || w.Header().Get("X-Photos") != "1" {
			t.Fatalf("with an empty picture beside it: %d %v", w.Code, w.Header())
		}
	}
	if w := e.fetch(b, "ptok"); w.Header().Get("X-Photo") != a {
		t.Errorf("not=the empty one: %v", w.Header())
	}
	// uploading that picture again writes it, rather than answering "already there"
	if code, id := e.upload(flat(t, blue)); code != 201 || id != b {
		t.Errorf("re-upload over an empty picture: %d %s", code, id)
	}
	if fi, _ := os.Stat(e.s.file(b, ".z")); fi == nil || fi.Size() == 0 {
		t.Error("the picture is still empty")
	}
	os.Truncate(e.s.file(b, ".z"), 0)
	newPhotoStore(e.s.dir) // a restart
	if got, want := e.files(), []string{a + ".jpg", a + ".z", "holiday.jpg"}; !slices.Equal(got, want) {
		t.Errorf("after a restart: %v, want %v", got, want)
	}
	// alone and empty: no photos at all
	os.Truncate(e.s.file(a, ".z"), 0)
	if w := e.fetch(a, "ptok"); w.Code != 404 {
		t.Errorf("only an empty picture: %d", w.Code)
	}
}
