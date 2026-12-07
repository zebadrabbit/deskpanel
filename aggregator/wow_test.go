package main

import (
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"
	"time"
)

func TestWowRoutes(t *testing.T) {
	clock := time.Unix(1_000_000, 0)
	f := newWowFeed()
	f.now = func() time.Time { return clock }
	mux := http.NewServeMux()
	addWowRoutes(mux, "panel", "bridge", f)

	do := func(method, token, body string) (int, string) {
		t.Helper()
		r := httptest.NewRequest(method, "/api/v1/wow", strings.NewReader(body))
		r.Header.Set("Authorization", "Bearer "+token)
		w := httptest.NewRecorder()
		mux.ServeHTTP(w, r)
		return w.Code, strings.TrimSpace(w.Body.String())
	}

	if code, _ := do("GET", "panel", ""); code != 404 {
		t.Fatalf("GET before any post = %d, want 404", code)
	}
	for _, c := range []struct {
		token, body string
		want        int
	}{
		{"panel", `{"level":48}`, 401}, // the panel's token can't post
		{"bridge", `[1]`, 400},
		{"bridge", `{"level":`, 400},
		{"bridge", ``, 400},
		{"bridge", `{"z":"` + strings.Repeat("x", wowMaxBody) + `"}`, 413},
		{"bridge", `{"level":48}`, 204},
	} {
		if code, _ := do("POST", c.token, c.body); code != c.want {
			t.Errorf("POST %.20q with %s = %d, want %d", c.body, c.token, code, c.want)
		}
	}
	if code, _ := do("GET", "bridge", ""); code != 401 { // the bridge's token can't read
		t.Errorf("GET with the bridge token = %d, want 401", code)
	}
	clock = clock.Add(6500 * time.Millisecond)
	if code, body := do("GET", "panel", ""); code != 200 || body != `{"age_ms":6500,"wow":{"level":48}}` {
		t.Errorf("GET = %d %s", code, body)
	}

	off := http.NewServeMux()
	addWowRoutes(off, "panel", "", newWowFeed())
	r := httptest.NewRequest("GET", "/api/v1/wow", nil)
	r.Header.Set("Authorization", "Bearer panel")
	w := httptest.NewRecorder()
	off.ServeHTTP(w, r)
	if w.Code != 404 {
		t.Errorf("without WOW_TOKEN GET = %d, want 404", w.Code)
	}
}
