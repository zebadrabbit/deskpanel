package main

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestButtonLayout(t *testing.T) {
	l := mustLayout(t, `{"name":"Deck","cards":[{"id":"b-obs","type":"button","at":[1,1],"size":"1x1","title":"OBS","value":{"action":"obs"}}]}`)
	if a, ok := l.Tabs[0].Cards[0].buttonAction(); !ok || a != "obs" {
		t.Fatalf("buttonAction = %q, %v", a, ok)
	}
	for _, bad := range []string{
		`"value":{"action":"Has Space"}`, `"value":{"action":""}`, `"title":"no value"`,
		`"value":{"action":"obs"},"src":"x"`, `"value":{"action":"obs"},"unit":"%"`,
	} {
		src := `{"tabs":[{"name":"Deck","cards":[{"id":"b","type":"button","at":[1,1],"size":"1x1",` + bad + `}]}]}`
		if _, err := parseLayout([]byte(src)); err == nil {
			t.Errorf("layout accepted a button with %s", bad)
		}
	}
}

func TestCompanionPress(t *testing.T) {
	layout := mustLayout(t, `{"name":"Deck","cards":[
		{"id":"b-obs","type":"button","at":[1,1],"size":"1x1","value":{"action":"obs"}},
		{"id":"b-mic","type":"button","at":[2,1],"size":"1x1","value":{"action":"mic"}},
		{"id":"b-gone","type":"button","at":[3,1],"size":"1x1","value":{"action":"gone"}}]}`)
	now := time.Unix(1_800_000_000, 0)
	cp := newCompanion()
	cp.now = func() time.Time { return now }
	cp.budget = 300 * time.Millisecond
	mux := http.NewServeMux()
	addCompanionRoutes(mux, "panel", "comp", cp, func() Layout { return layout }, nil)
	srv := httptest.NewServer(mux)
	defer srv.Close()

	do := func(token, path, body string) (int, string) {
		req, _ := http.NewRequest("POST", srv.URL+path, strings.NewReader(body))
		req.Header.Set("Authorization", "Bearer "+token)
		res, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		defer res.Body.Close()
		b, _ := io.ReadAll(res.Body)
		return res.StatusCode, strings.TrimSpace(string(b))
	}
	press := func(card string) chan int {
		ch := make(chan int, 1)
		go func() { code, _ := do("panel", "/api/v1/buttons/"+card+"/press", ""); ch <- code }()
		return ch
	}
	const hello = `{"actions":[{"id":"obs","name":"OBS","type":"launch"},{"id":"mic","name":"Mic","type":"mic_mute","stateful":true}],"states":{"mic":{"on":true,"text":"muted"}}`
	card := func(id string) cardOut {
		var d struct {
			Cards map[string]cardOut `json:"cards"`
		}
		if err := json.Unmarshal(cardsDocWith(layout, nil, nil, nil, cp), &d); err != nil {
			t.Fatal(err)
		}
		return d.Cards[id]
	}

	// Nothing has synced: offline. The wrong token is refused.
	if code, _ := do("panel", "/api/v1/buttons/b-obs/press", ""); code != 503 {
		t.Fatalf("press with the app offline = %d, want 503", code)
	}
	if c := card("b-obs"); c.St != stNone || c.Sub != "PC offline" {
		t.Fatalf("offline card = %+v", c)
	}
	if code, _ := do("panel", "/api/v1/companion/sync", hello+"}"); code != 401 {
		t.Fatalf("sync with the panel's token = %d, want 401", code)
	}
	if code, _ := do("comp", "/api/v1/companion/sync", `{"actions":[{"id":"Bad Id"}]}`); code != 400 {
		t.Fatalf("sync with a bad action id = %d, want 400", code)
	}

	// The app says hello (wait=0: it is given no presses). Cards show its states.
	if code, body := do("comp", "/api/v1/companion/sync", hello+"}"); code != 200 || body != `{"presses":[]}` {
		t.Fatalf("hello = %d %s", code, body)
	}
	if c := card("b-mic"); c.V != "on" || c.Sub != "muted" || c.St != "" {
		t.Fatalf("mic card = %+v", c)
	}
	if c := card("b-obs"); c.V != "" || c.St != "" {
		t.Fatalf("stateless card = %+v", c)
	}
	if c := card("b-gone"); c.Sub != "no such action" {
		t.Fatalf("card for an action the PC lacks = %+v", c)
	}
	if code, _ := do("panel", "/api/v1/buttons/nope/press", ""); code != 404 {
		t.Fatalf("press on no such card = %d, want 404", code)
	}
	if code, _ := do("panel", "/api/v1/buttons/b-gone/press", ""); code != 404 {
		t.Fatalf("press for an action the PC lacks = %d, want 404", code)
	}

	// A press is handed to a waiting sync, and its result comes back in the next one.
	p := press("b-obs")
	code, body := do("comp", "/api/v1/companion/sync?wait=5", hello+"}")
	var got struct {
		Presses []compPress `json:"presses"`
	}
	if json.Unmarshal([]byte(body), &got); code != 200 || len(got.Presses) != 1 || got.Presses[0].Action != "obs" {
		t.Fatalf("waiting sync = %d %s", code, body)
	}
	id := got.Presses[0].Press
	result := func(ok bool, why string) string {
		b, _ := json.Marshal([]compResult{{id, ok, why}})
		return hello + `,"results":` + string(b) + "}"
	}
	do("comp", "/api/v1/companion/sync", result(true, ""))
	if code := <-p; code != 204 {
		t.Fatalf("press = %d, want 204", code)
	}

	// An action that failed on the PC: 502 with its reason.
	p = press("b-obs")
	_, body = do("comp", "/api/v1/companion/sync?wait=5", hello+"}")
	json.Unmarshal([]byte(body), &got)
	id = got.Presses[0].Press
	req, _ := http.NewRequest("POST", srv.URL+"/api/v1/companion/sync", strings.NewReader(result(false, "no such file")))
	req.Header.Set("Authorization", "Bearer comp")
	http.DefaultClient.Do(req)
	if code := <-p; code != 502 {
		t.Fatalf("failed action = %d, want 502", code)
	}

	// Nobody collects: 504, and the press is gone (never run late). A wait=0 sync takes none meanwhile.
	p = press("b-obs")
	time.Sleep(50 * time.Millisecond)
	if _, body := do("comp", "/api/v1/companion/sync", hello+"}"); body != `{"presses":[]}` {
		t.Fatalf("a wait=0 sync took a press: %s", body)
	}
	if code := <-p; code != 504 {
		t.Fatalf("uncollected press = %d, want 504", code)
	}
	if got := cp.sync(context.Background(), cp.actions, cp.states, nil, 50*time.Millisecond); len(got) != 0 {
		t.Fatalf("a dropped press was handed out later: %+v", got)
	}

	// Two polls waiting (the older one's connection died quietly): the newer one gets the press.
	older, newer := make(chan []compPress, 1), make(chan []compPress, 1)
	go func() { older <- cp.sync(context.Background(), cp.actions, cp.states, nil, 2*time.Second) }()
	time.Sleep(50 * time.Millisecond)
	go func() { newer <- cp.sync(context.Background(), cp.actions, cp.states, nil, 2*time.Second) }()
	time.Sleep(50 * time.Millisecond)
	p = press("b-obs")
	if got := <-newer; len(got) != 1 {
		t.Fatalf("the newer poll got %+v", got)
	}
	if got := <-older; len(got) != 0 {
		t.Fatalf("the superseded poll got %+v", got)
	}
	<-p

	// More presses than a hand can make, with nobody collecting: refused, not queued.
	codes := make(chan int, companionMaxQueue+2)
	for i := 0; i < companionMaxQueue+2; i++ {
		go func() { code, _ := do("panel", "/api/v1/buttons/b-obs/press", ""); codes <- code }()
	}
	busy := 0
	for i := 0; i < companionMaxQueue+2; i++ {
		if <-codes == 503 {
			busy++
		}
	}
	if busy != 2 {
		t.Fatalf("%d presses refused as too many, want 2", busy)
	}

	// The icon: the card's own, else the app's suggestion, else the first; kept while the PC is away.
	icons, _ := parseLayout([]byte(`{"tabs":[{"name":"A","cards":[
		{"id":"own","type":"button","at":[1,1],"size":"1x1","value":{"action":"obs","icon":"video"}},
		{"id":"app","type":"button","at":[2,1],"size":"1x1","value":{"action":"mic"}},
		{"id":"gone","type":"button","at":[3,1],"size":"1x1","value":{"action":"gone"}}]}]}`))
	cp.mu.Lock()
	cp.actions[1].Icon = "mute"
	cp.mu.Unlock()
	for id, want := range map[string]string{"own": "video", "app": "mute", "gone": "launch"} {
		for _, c := range icons.Tabs[0].Cards {
			if got := buttonCard(c, cp).V2; c.ID == id && got != want {
				t.Fatalf("%s: icon %q, want %q", id, got, want)
			}
		}
	}
	if parses([]byte(`{"tabs":[{"name":"A","cards":[{"id":"b","type":"button","at":[1,1],"size":"1x1","value":{"action":"obs","icon":"nope"}}]}]}`)) {
		t.Fatal("an unknown icon was taken")
	}

	// DEMO's PC: always there; a press flips a state at once.
	dc := newDemoCompanion()
	if err := dc.press(context.Background(), "mic"); err != nil || !dc.states["mic"].On || dc.states["mic"].Text != "muted" {
		t.Fatalf("demo press: %v %+v", err, dc.states["mic"])
	}

	// 35 s without a sync: offline again.
	now = now.Add(36 * time.Second)
	if c := card("b-mic"); c.Sub != "PC offline" {
		t.Fatalf("card after 36 s of silence = %+v", c)
	}
	if code, _ := do("panel", "/api/v1/buttons/b-obs/press", ""); code != 503 {
		t.Fatalf("press after 36 s of silence = %d, want 503", code)
	}
}

// TestCompanionNotes: a sync that says ?since= is handed the panel's newer messages; one that doesn't gets none.
func TestCompanionNotes(t *testing.T) {
	notes := newNotifier("")
	first := notes.add("Weather", "Radar: back on Iowa State.", "info", "")
	second := notes.add("NAS", "pool tank is degraded", "alert", "")
	mux := http.NewServeMux()
	addCompanionRoutes(mux, "panel", "comp", newCompanion(), func() Layout { return Layout{} }, notes)
	srv := httptest.NewServer(mux)
	defer srv.Close()
	get := func(query string) string {
		req, _ := http.NewRequest("POST", srv.URL+"/api/v1/companion/sync"+query, strings.NewReader(`{"actions":[]}`))
		req.Header.Set("Authorization", "Bearer comp")
		res, err := http.DefaultClient.Do(req)
		if err != nil {
			t.Fatal(err)
		}
		defer res.Body.Close()
		b, _ := io.ReadAll(res.Body)
		return strings.TrimSpace(string(b))
	}
	if got := get(""); got != `{"presses":[]}` {
		t.Fatalf("no since: %s", got)
	}
	var out struct{ Notes []note }
	json.Unmarshal([]byte(get("?since=0")), &out)
	if len(out.Notes) != 2 || out.Notes[0].ID != first.ID || out.Notes[1].Msg != "pool tank is degraded" {
		t.Fatalf("since 0: %+v", out.Notes)
	}
	json.Unmarshal([]byte(get(fmt.Sprintf("?since=%d", first.ID))), &out)
	if len(out.Notes) != 1 || out.Notes[0].ID != second.ID {
		t.Fatalf("since the first: %+v", out.Notes)
	}
	if got := get(fmt.Sprintf("?since=%d", second.ID)); got != `{"notes":[],"presses":[]}` {
		t.Fatalf("since the last: %s", got)
	}
}
