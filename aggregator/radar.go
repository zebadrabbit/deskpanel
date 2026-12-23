package main

import (
	"context"
	"encoding/json"
	"fmt"
	"image"
	"image/color"
	"image/draw"
	"image/png"
	"io"
	"log"
	"math"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strings"
	"sync"
	"time"
)

// Radar collector: radar pictures from the first of its sources that answers (IEM's N0Q composites, then NOAA's
// MRMS mosaic from two services), laid over an OpenStreetMap base map darkened here.

const (
	radarFrames = 5
	radarStep   = 300 // seconds between frames
)

type tileClient struct {
	hc *http.Client
	ua string
}

// get fetches and decodes one tile.
func (t tileClient) get(ctx context.Context, url string) (image.Image, error) {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, url, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", t.ua)
	resp, err := t.hc.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("%s: %s", url, resp.Status)
	}
	img, _, err := image.Decode(io.LimitReader(resp.Body, 4<<20))
	return img, err
}

// read fetches a small document (a list of times).
func (t tileClient) read(ctx context.Context, url string) ([]byte, error) {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, url, nil)
	if err != nil {
		return nil, err
	}
	req.Header.Set("User-Agent", t.ua)
	resp, err := t.hc.Do(req)
	if err != nil {
		return nil, err
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("%s: %s", url, resp.Status)
	}
	return io.ReadAll(io.LimitReader(resp.Body, 2<<20))
}

// stitch lays every tile of the view into one frameW x frameH image.
// urlFmt takes z, x, y.
func stitch(ctx context.Context, t tileClient, v view, urlFmt string) (*image.RGBA, error) {
	out := image.NewRGBA(image.Rect(0, 0, frameW, frameH))
	for _, tl := range v.tiles() {
		img, err := t.get(ctx, fmt.Sprintf(urlFmt, v.z, tl[0], tl[1]))
		if err != nil {
			return nil, err
		}
		ox, oy := v.tileOrigin(tl[0], tl[1])
		draw.Draw(out, image.Rect(ox, oy, ox+256, oy+256), img, img.Bounds().Min, draw.Src)
	}
	return out, nil
}

// radarSource is one place the radar's pictures come from. The radar has a list of them, best first, and
// rolls over to the next when one stops answering (Collect).
type radarSource interface {
	name() string // for the log and the panel's messages
	// times: the valid times of the frames to show, oldest first: radarFrames of them, or as many as there are.
	times(ctx context.Context) ([]int64, error)
	// layer: the radar alone at one of those times, frameW x frameH, transparent where there is no echo.
	layer(ctx context.Context, v view, t, newest int64) (image.Image, error)
	// fixed: a time always names the same picture. Not so for IEM, whose layers are "now", "5 minutes ago", ...:
	// a new scan landing mid-build shifts them, so a build from it is checked and redone.
	fixed() bool
}

// iemRadar: Iowa State's Iowa Environmental Mesonet, N0Q composites as map tiles.
type iemRadar struct {
	t   tileClient
	url string
}

func (s iemRadar) name() string { return "Iowa State" }
func (s iemRadar) fixed() bool  { return false }

func (s iemRadar) times(ctx context.Context) ([]int64, error) {
	body, err := s.t.read(ctx, s.url+"/data/gis/images/4326/USCOMP/n0q_0.json")
	if err != nil {
		return nil, err
	}
	var j struct {
		Meta struct {
			Valid time.Time `json:"valid"`
		} `json:"meta"`
	}
	if err := json.Unmarshal(body, &j); err != nil {
		return nil, err
	}
	if j.Meta.Valid.IsZero() {
		return nil, fmt.Errorf("n0q_0.json: no valid time")
	}
	times := make([]int64, radarFrames)
	for k := range times {
		times[k] = j.Meta.Valid.Unix() - int64((radarFrames-1-k)*radarStep)
	}
	return times, nil
}

func (s iemRadar) layer(ctx context.Context, v view, t, newest int64) (image.Image, error) {
	layer := "nexrad-n0q-900913"
	if k := (newest - t) / radarStep; k > 0 {
		layer = fmt.Sprintf("nexrad-n0q-900913-m%02dm", k*5)
	}
	return stitch(ctx, s.t, v, s.url+"/cache/tile.py/1.0.0/"+layer+"/%d/%d/%d.png")
}

// wmsRadar: a WMS service with a time dimension, asked for the whole frame in one picture. NOAA runs two that
// carry the MRMS base reflectivity mosaic (weatherFromEnv); url is the layer's own service address.
type wmsRadar struct {
	t                 tileClient
	label, url, name_ string
}

func (s wmsRadar) name() string { return s.label }
func (s wmsRadar) fixed() bool  { return true }

var wmsTimesRe = regexp.MustCompile(`<Extent name="time"[^>]*>([^<]+)</Extent>`)

func (s wmsRadar) times(ctx context.Context) ([]int64, error) {
	body, err := s.t.read(ctx, s.url+"?service=WMS&version=1.1.1&request=GetCapabilities")
	if err != nil {
		return nil, err
	}
	m := wmsTimesRe.FindSubmatch(body)
	if m == nil {
		return nil, fmt.Errorf("%s: no list of times", s.label)
	}
	var all []int64
	for _, f := range strings.Split(string(m[1]), ",") {
		if t, err := time.Parse(time.RFC3339, strings.TrimSpace(f)); err == nil {
			all = append(all, t.Unix())
		}
	}
	times := gridTimes(all)
	if len(times) == 0 {
		return nil, fmt.Errorf("%s: no times it can show", s.label)
	}
	return times, nil
}

// gridTimes picks, from a service's scans (every 2 to 4 minutes), the first at or after each of the last
// radarFrames 5-minute marks. Such a pick never changes once made, so the panel fetches one new frame every
// 5 minutes and not all of them with every scan. Oldest first; fewer when the list is short.
func gridTimes(all []int64) []int64 {
	slices.Sort(all)
	var out []int64
	if len(all) == 0 {
		return out
	}
	mark := all[len(all)-1] / radarStep * radarStep
	for k := radarFrames - 1; k >= 0; k-- {
		i, _ := slices.BinarySearch(all, mark-int64(k*radarStep))
		if i < len(all) && !slices.Contains(out, all[i]) {
			out = append(out, all[i])
		}
	}
	return out
}

func (s wmsRadar) layer(ctx context.Context, v view, t, _ int64) (image.Image, error) {
	x0, y0, x1, y1 := v.bounds3857()
	img, err := s.t.get(ctx, fmt.Sprintf("%s?service=WMS&version=1.1.1&request=GetMap&layers=%s&styles=&format=image/png"+
		"&transparent=true&srs=EPSG:3857&bbox=%.2f,%.2f,%.2f,%.2f&width=%d&height=%d&time=%s",
		s.url, s.name_, x0, y0, x1, y1, frameW, frameH, time.Unix(t, 0).UTC().Format(time.RFC3339)))
	if err == nil && (img.Bounds().Dx() != frameW || img.Bounds().Dy() != frameH) {
		err = fmt.Errorf("%s: a %dx%d picture", s.label, img.Bounds().Dx(), img.Bounds().Dy())
	}
	return img, err
}

const (
	radarFailsToSwitch = 2                // passes in a row a source must fail before the next takes over: a blip isn't an outage
	radarCoolOff       = 10 * time.Minute // a source that failed is left alone this long
	radarProbe         = 5 * time.Second  // the quick look at a better source, out of the pass's 20 s
)

type radar struct {
	v        view
	t        tileClient
	basemap  string
	cacheDir string
	base     *image.RGBA
	mu       sync.Mutex
	frames   map[int64][]byte

	sources []radarSource         // best first
	active  int                   // the one being asked
	fails   int                   // passes in a row it has failed
	retry   map[int]time.Time     // when a source that failed may be asked again
	serving int                   // the one the frames on the panel came from
	built   int                   // the one r.frames came from
	frozen  bool                  // every source has failed, and the panel was told
	note    func(msg, lvl string) // a message for the panel's bell; nil: nobody to tell
	now     func() time.Time
}

func newRadar(v view, t tileClient, iem, basemap, cacheDir string) *radar {
	return &radar{v: v, t: t, basemap: basemap, cacheDir: cacheDir, frames: map[int64][]byte{},
		sources: []radarSource{iemRadar{t, iem}}, retry: map[int]time.Time{}, now: time.Now}
}

func (r *radar) Section() string         { return "weather" }
func (r *radar) Key() string             { return "frames" }
func (r *radar) Interval() time.Duration { return 150 * time.Second }

// frame returns the encoded frame for a valid time.
func (r *radar) frame(t int64) ([]byte, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()
	b, ok := r.frames[t]
	return b, ok
}

// ensureBase builds the base map once, using the disk cache when configured.
func (r *radar) ensureBase(ctx context.Context) error {
	if r.base != nil {
		return nil
	}
	var path string
	if r.cacheDir != "" {
		path = filepath.Join(r.cacheDir, fmt.Sprintf("osmdark-%d-%d-%d.png", r.v.z, int(r.v.x0), int(r.v.y0)))
		if f, err := os.Open(path); err == nil {
			img, err := png.Decode(f)
			f.Close()
			if err == nil && img.Bounds().Dx() == frameW && img.Bounds().Dy() == frameH {
				b := image.NewRGBA(img.Bounds())
				draw.Draw(b, b.Bounds(), img, img.Bounds().Min, draw.Src)
				r.base = b
				return nil
			}
		}
	}
	b, err := stitch(ctx, r.t, r.v, r.basemap+"/%d/%d/%d.png")
	if err != nil {
		return err
	}
	darkenBase(b)
	r.base = b
	if path != "" {
		// ponytail: cache write failure is ignored, the map just refetches next start
		if os.MkdirAll(r.cacheDir, 0o755) == nil {
			if f, err := os.Create(path); err == nil {
				png.Encode(f, b)
				f.Close()
			}
		}
	}
	return nil
}

// darkenBase applies dark to every pixel (once, before caching).
func darkenBase(img *image.RGBA) {
	for i := 0; i < len(img.Pix); i += 4 {
		c := dark(color.RGBA{img.Pix[i], img.Pix[i+1], img.Pix[i+2], 255})
		img.Pix[i], img.Pix[i+1], img.Pix[i+2], img.Pix[i+3] = c.R, c.G, c.B, 255
	}
}

// dark: invert lightness, keep hue, mute saturation to 35 %, slight blue lift.
func dark(c color.RGBA) color.RGBA {
	r, g, b := float64(c.R)/255, float64(c.G)/255, float64(c.B)/255
	l := (math.Max(r, math.Max(g, b)) + math.Min(r, math.Min(g, b))) / 2
	nl := (1-l)*0.55 + 0.035
	f := func(v float64) uint8 { return uint8(math.Max(0, math.Min(1, nl+(v-l)*0.35)) * 255) }
	o := color.RGBA{f(r), f(g), f(b), 255}
	o.B = uint8(math.Min(255, float64(o.B)*1.12+3))
	return o
}

// build renders the frames for times that we don't hold and returns the times it built (so a caller can
// discard them if the scan moved).
func (r *radar) build(ctx context.Context, s radarSource, times []int64) (built []int64, err error) {
	newest := times[len(times)-1]
	for k := len(times) - 1; k >= 0; k-- {
		ts := times[k]
		if _, ok := r.frame(ts); ok {
			continue
		}
		rad, err := s.layer(ctx, r.v, ts, newest)
		if err != nil {
			return built, err
		}
		img := image.NewRGBA(r.base.Bounds())
		copy(img.Pix, r.base.Pix)
		draw.DrawMask(img, img.Bounds(), rad, rad.Bounds().Min, image.NewUniform(color.Alpha{217}), image.Point{}, draw.Over) // 85 %
		z, err := encodeFrame(img)
		if err != nil {
			return built, err
		}
		r.mu.Lock()
		r.frames[ts] = z
		r.mu.Unlock()
		built = append(built, ts)
	}
	return built, nil
}

func (r *radar) drop(times []int64) {
	r.mu.Lock()
	defer r.mu.Unlock()
	for _, ts := range times {
		delete(r.frames, ts)
	}
}

// from builds the frames from one source and returns their valid times, oldest first.
func (r *radar) from(ctx context.Context, i int) ([]int64, error) {
	s := r.sources[i]
	times, err := s.times(ctx)
	if err != nil {
		return nil, err
	}
	if i != r.built { // another source's frames: its colours differ, and one of its times might be one of these
		r.mu.Lock()
		clear(r.frames)
		r.mu.Unlock()
		r.built = i
	}
	// honest labels: tiles fetched while a new scan lands mix scans (and IEM's -mNNm layers shift), so drop
	// what this pass built and redo it once
	for n := 0; ; n++ {
		built, err := r.build(ctx, s, times)
		if err != nil {
			r.drop(built)
			return nil, err
		}
		if s.fixed() {
			break
		}
		again, err := s.times(ctx)
		if err != nil || slices.Equal(again, times) {
			break
		}
		r.drop(built)
		if n == 1 {
			return nil, fmt.Errorf("radar scan moved twice while building")
		}
		times = again
	}
	r.mu.Lock()
	defer r.mu.Unlock()
	for ts := range r.frames {
		if !slices.Contains(times, ts) {
			delete(r.frames, ts)
		}
	}
	return times, nil
}

// tell puts a message on the panel when the source its frames come from has changed, or they come again
// after every source had failed. Only what delivered counts: a source merely being tried is the log's business.
func (r *radar) tell(i int) {
	was, frozen := r.serving, r.frozen
	r.serving, r.frozen = i, false
	if i == was && !frozen {
		return
	}
	name, msg, lvl := r.sources[i].name(), "", "info"
	switch {
	case i == was:
		msg = "Radar: " + name + " is answering again."
	case i < was:
		msg = "Radar: back on " + name + "."
	default:
		msg, lvl = "Radar: "+r.sources[was].name()+" isn't answering. Now from "+name+".", "warn"
	}
	log.Print(msg)
	if r.note != nil {
		r.note(msg, lvl)
	}
}

// Collect returns the valid times (oldest first) of the frames now available. One source is asked a pass (the
// pass has 20 s, a dead source takes 15 of them): the active one. After radarFailsToSwitch failed passes the
// next source that hasn't itself just failed becomes the active one; a better source than the active one gets a
// quick look every radarCoolOff and takes over again as soon as it answers.
// ponytail: a source that works on every other look would put a pair of messages on the panel every
// radarCoolOff. A longer cool-off after each relapse if one ever does that.
func (r *radar) Collect(ctx context.Context) (any, error) {
	if err := r.ensureBase(ctx); err != nil {
		return nil, err
	}
	now := r.now()
	for i := 0; i < r.active; i++ {
		if now.Before(r.retry[i]) {
			continue
		}
		pctx, cancel := context.WithTimeout(ctx, radarProbe)
		_, err := r.sources[i].times(pctx)
		cancel()
		if err != nil {
			r.retry[i] = now.Add(radarCoolOff)
			break
		}
		log.Printf("radar: %s answers again", r.sources[i].name())
		r.active, r.fails = i, 0
		break
	}
	times, err := r.from(ctx, r.active)
	if err == nil {
		r.fails = 0
		r.tell(r.active)
		return times, nil
	}
	err = fmt.Errorf("%s: %w", r.sources[r.active].name(), err)
	if r.fails++; r.fails < radarFailsToSwitch {
		return nil, err
	}
	r.retry[r.active] = now.Add(radarCoolOff)
	for i := range r.sources {
		if i != r.active && !now.Before(r.retry[i]) {
			log.Printf("radar: %s isn't answering, trying %s", r.sources[r.active].name(), r.sources[i].name())
			r.active, r.fails = i, radarFailsToSwitch-1 // a fallback gets one pass to deliver
			return nil, err
		}
	}
	if len(r.sources) > 1 && !r.frozen {
		r.frozen = true
		msg := "Radar: no source is answering. The map is frozen."
		log.Print(msg)
		if r.note != nil {
			r.note(msg, "warn")
		}
	}
	return nil, err
}
