package main

import (
	"encoding/json"
	"io"
	"log"
	"net/http"
	"sync"
	"time"
)

// The WoW page's document is small on purpose: the panel parses it whole.
const wowMaxBody = 4096

// wowFeed keeps the newest document the WoW bridge (companion/bridge.py) posted, and when. The bridge is the one
// source that pushes: it runs on the gaming PC and reads the game's screen, so there is nothing to poll.
type wowFeed struct {
	mu  sync.Mutex
	doc []byte
	at  time.Time
	now func() time.Time
}

func newWowFeed() *wowFeed { return &wowFeed{now: time.Now} }

// addWowRoutes: the bridge POSTs with WOW_TOKEN (it can do nothing else with it); the panel GETs with its own
// token and is told the document's age, so "offline" needs no clock on the panel. Without WOW_TOKEN both are off.
func addWowRoutes(mux *http.ServeMux, panelToken, wowToken string, f *wowFeed) {
	if wowToken == "" {
		log.Print("WOW_TOKEN unset: the WoW page's input (/api/v1/wow) is disabled")
		return
	}
	mux.HandleFunc("POST /api/v1/wow", auth(wowToken, func(w http.ResponseWriter, r *http.Request) {
		body, err := io.ReadAll(io.LimitReader(r.Body, wowMaxBody+1))
		switch {
		case err != nil:
			http.Error(w, "read failed", http.StatusBadRequest)
		case len(body) > wowMaxBody:
			http.Error(w, "document too big", http.StatusRequestEntityTooLarge)
		case len(body) == 0 || body[0] != '{' || !json.Valid(body):
			http.Error(w, "want a JSON object", http.StatusBadRequest)
		default:
			f.mu.Lock()
			f.doc, f.at = body, f.now()
			f.mu.Unlock()
			w.WriteHeader(http.StatusNoContent)
		}
	}))
	mux.HandleFunc("GET /api/v1/wow", auth(panelToken, func(w http.ResponseWriter, r *http.Request) {
		f.mu.Lock()
		doc, age := f.doc, f.now().Sub(f.at)
		f.mu.Unlock()
		if doc == nil {
			http.Error(w, "nothing posted yet", http.StatusNotFound)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		enc := json.NewEncoder(w)
		enc.SetEscapeHTML(false) // relayed as posted: HTML escaping would grow it past the panel's buffer
		enc.Encode(struct {
			AgeMS int64           `json:"age_ms"`
			WoW   json.RawMessage `json:"wow"`
		}{age.Milliseconds(), doc})
	}))
}
