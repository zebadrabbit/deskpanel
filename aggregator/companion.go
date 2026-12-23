package main

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"regexp"
	"slices"
	"strconv"
	"sync"
	"time"
)

// The Companion (companion/) is the tray app on the desk's PC. A button card's press reaches it here: the app
// keeps a request waiting on /companion/sync, the panel POSTs /buttons/{card}/press, and the press is handed to
// the waiting request. A press carries an action's id and nothing else: what an id does is defined on the PC,
// so nothing that reaches this server can make the PC run a command of its choosing.
const (
	companionMaxBody  = 16 << 10
	companionMaxActs  = 64
	companionMaxWait  = 25 * time.Second // the app's long poll
	companionOnline   = 35 * time.Second // a sync began or ended this recently: the app is there
	pressBudget       = 8 * time.Second  // under the panel's 10 s; a press not collected by then is dropped, never run late
	companionMaxQueue = 8                // presses waiting for the app: more than a hand can make
)

var actionIDRe = regexp.MustCompile(`^[a-z0-9][a-z0-9_.-]{0,39}$`)

// buttonIcons are the pictures a button can carry: the panel's font has a symbol for each (card_button.c's table).
// The first is what a button shows when nothing says otherwise.
var buttonIcons = []string{"launch", "play", "pause", "next", "previous", "stop", "mute", "volume", "audio", "video",
	"image", "folder", "file", "home", "settings", "power", "bell", "call", "mail", "refresh", "download", "upload",
	"save", "edit", "trash", "list", "eye", "keyboard", "ok", "close", "plus", "minus", "warning", "shuffle", "loop"}

type compAction struct {
	ID       string `json:"id"`
	Name     string `json:"name"`
	Type     string `json:"type"`
	Stateful bool   `json:"stateful"`
	Icon     string `json:"icon,omitempty"` // the app's suggestion (a buttonIcons name); the card's own icon wins
}

type compState struct {
	On   bool   `json:"on"`
	Text string `json:"text"`
}

type compResult struct {
	Press int64  `json:"press"`
	OK    bool   `json:"ok"`
	Error string `json:"error"`
}

type compPress struct {
	Press  int64  `json:"press"`
	Action string `json:"action"`
}

type companion struct {
	mu      sync.Mutex
	actions []compAction
	states  map[string]compState
	seen    time.Time                 // the last sync's start or end
	queue   []compPress               // presses no sync has collected yet
	waiting map[int64]chan compResult // presses whose /press request is still there to hear the result
	wake    chan struct{}             // closed and replaced when a press is queued
	next    int64
	poll    int64 // the newest waiting sync: an older one (a connection that died quietly) takes no presses
	now     func() time.Time
	budget  time.Duration
	demo    bool // DEMO=1: no PC behind it; always there, and a press just flips the action's state
}

func newCompanion() *companion {
	return &companion{states: map[string]compState{}, waiting: map[int64]chan compResult{}, wake: make(chan struct{}),
		now: time.Now, budget: pressBudget}
}

func (cp *companion) online() bool {
	return cp.demo || !cp.seen.IsZero() && cp.now().Sub(cp.seen) < companionOnline
}

// newDemoCompanion is DEMO=1's and the simulator's: a PC that is always there.
func newDemoCompanion() *companion {
	cp := newCompanion()
	cp.demo = true
	cp.actions = []compAction{
		{ID: "play", Name: "Play / pause", Type: "media", Stateful: true, Icon: "play"},
		{ID: "previous", Name: "Previous track", Type: "media", Icon: "previous"},
		{ID: "next", Name: "Next track", Type: "media", Icon: "next"},
		{ID: "mic", Name: "Mic", Type: "mic_mute", Stateful: true, Icon: "mute"},
		{ID: "obs", Name: "OBS", Type: "launch", Icon: "launch"},
		{ID: "downloads", Name: "Downloads", Type: "folder", Icon: "folder"},
	}
	cp.states = map[string]compState{"play": {On: true, Text: "Night Drive"}, "mic": {Text: "live"}}
	return cp
}

// buttonCard is a button's entry in /api/v1/cards: v "on" or "off" for an action with a state, sub its text, v2
// its icon (the card's own, else the app's suggestion, else the first of buttonIcons).
func buttonCard(c Card, cp *companion) cardOut {
	id, _ := c.buttonAction()
	icon := c.buttonIcon()
	cp.mu.Lock()
	defer cp.mu.Unlock()
	var act *compAction
	for i := range cp.actions { // the last the app told, kept while it is away so the icon stays
		if cp.actions[i].ID == id {
			act = &cp.actions[i]
		}
	}
	if icon == "" && act != nil && slices.Contains(buttonIcons, act.Icon) {
		icon = act.Icon
	}
	if icon == "" {
		icon = buttonIcons[0]
	}
	if !cp.online() {
		o := noneCard("PC offline")
		o.V2 = icon
		return o
	}
	for _, a := range cp.actions {
		if a.ID != id {
			continue
		}
		o := cardOut{V2: icon}
		if s, ok := cp.states[id]; ok && a.Stateful {
			o.V, o.Sub = "off", cutBytes(s.Text, maxSub)
			if s.On {
				o.V = "on"
			}
		}
		return o
	}
	o := noneCard("no such action")
	o.V2 = icon
	return o
}

// sync is one request from the app: what it can do and how things stand, the results of presses it ran, and
// (when it waits) the presses for it to run.
func (cp *companion) sync(ctx context.Context, actions []compAction, states map[string]compState, results []compResult, wait time.Duration) []compPress {
	cp.mu.Lock()
	cp.actions, cp.states, cp.seen = actions, states, cp.now()
	for _, r := range results {
		if ch, ok := cp.waiting[r.Press]; ok {
			ch <- r // buffered: never blocks
			delete(cp.waiting, r.Press)
		}
	}
	if wait <= 0 {
		cp.mu.Unlock()
		return nil
	}
	cp.poll++
	mine := cp.poll
	deadline := time.NewTimer(wait)
	defer deadline.Stop()
	for len(cp.queue) == 0 || cp.poll != mine || ctx.Err() != nil {
		if cp.poll != mine || ctx.Err() != nil {
			cp.mu.Unlock()
			return nil
		}
		wake := cp.wake
		cp.mu.Unlock()
		select {
		case <-wake:
		case <-deadline.C:
			cp.mu.Lock()
			cp.seen = cp.now()
			cp.mu.Unlock()
			return nil
		case <-ctx.Done():
			return nil
		}
		cp.mu.Lock()
	}
	out := cp.queue
	cp.queue, cp.seen = nil, cp.now()
	cp.mu.Unlock()
	return out
}

// press asks the app to run an action and waits for how it went.
func (cp *companion) press(ctx context.Context, action string) error {
	cp.mu.Lock()
	if !cp.online() {
		cp.mu.Unlock()
		return httpErr{http.StatusServiceUnavailable, "the PC's Companion is offline"}
	}
	known := false
	for _, a := range cp.actions {
		known = known || a.ID == action
	}
	if !known {
		cp.mu.Unlock()
		return httpErr{http.StatusNotFound, fmt.Sprintf("the PC has no action '%s'", action)}
	}
	if cp.demo {
		if s, ok := cp.states[action]; ok {
			s.On = !s.On
			if action == "mic" {
				s.Text = map[bool]string{true: "muted", false: "live"}[s.On]
			}
			cp.states[action] = s
		}
		cp.mu.Unlock()
		return nil
	}
	if len(cp.queue) >= companionMaxQueue {
		cp.mu.Unlock()
		return httpErr{http.StatusServiceUnavailable, "too many presses at once"}
	}
	cp.next++
	id, ch := cp.next, make(chan compResult, 1)
	cp.waiting[id] = ch
	cp.queue = append(cp.queue, compPress{id, action})
	close(cp.wake)
	cp.wake = make(chan struct{})
	cp.mu.Unlock()

	timer := time.NewTimer(cp.budget)
	defer timer.Stop()
	select {
	case r := <-ch:
		if !r.OK {
			return httpErr{http.StatusBadGateway, cutBytes(r.Error, 120)}
		}
		return nil
	case <-timer.C:
	case <-ctx.Done():
	}
	cp.mu.Lock() // nobody answered: forget it, and take it back if it was never collected
	delete(cp.waiting, id)
	select {
	case r := <-ch: // ... unless the answer came in the same instant
		cp.mu.Unlock()
		if !r.OK {
			return httpErr{http.StatusBadGateway, cutBytes(r.Error, 120)}
		}
		return nil
	default:
	}
	for i, p := range cp.queue {
		if p.Press == id {
			cp.queue = append(cp.queue[:i:i], cp.queue[i+1:]...)
			break
		}
	}
	cp.mu.Unlock()
	return httpErr{http.StatusGatewayTimeout, "the PC didn't answer"}
}

// addCompanionRoutes: the app syncs with COMPANION_TOKEN (it can do nothing else with it); the panel presses with
// its own. Without COMPANION_TOKEN the sync route is off, so every button reads "PC offline".
// A sync that says ?since=<note id> is also handed the panel's messages newer than that one, for the app's log
// (notes nil: there are none to hand out).
func addCompanionRoutes(mux *http.ServeMux, panelToken, companionToken string, cp *companion, layout func() Layout, notes *notifier) {
	mux.HandleFunc("POST /api/v1/buttons/{card}/press", auth(panelToken, func(w http.ResponseWriter, r *http.Request) {
		err := error(httpErr{http.StatusNotFound, "no such button card"})
		for _, t := range layout().Tabs {
			for _, c := range t.Cards {
				if a, ok := c.buttonAction(); ok && c.ID == r.PathValue("card") {
					err = cp.press(r.Context(), a)
				}
			}
		}
		if err != nil {
			code := http.StatusBadGateway
			if he, ok := err.(httpErr); ok {
				code = he.code
			}
			log.Printf("%q: %v", r.URL.Path, err)
			http.Error(w, err.Error(), code)
			return
		}
		w.WriteHeader(http.StatusNoContent)
	}))
	if companionToken == "" {
		log.Print("COMPANION_TOKEN unset: the PC Companion's channel (/api/v1/companion/sync) is disabled")
		return
	}
	mux.HandleFunc("POST /api/v1/companion/sync", auth(companionToken, func(w http.ResponseWriter, r *http.Request) {
		body, err := io.ReadAll(io.LimitReader(r.Body, companionMaxBody+1))
		var in struct {
			Actions []compAction         `json:"actions"`
			States  map[string]compState `json:"states"`
			Results []compResult         `json:"results"`
		}
		switch {
		case err != nil:
			http.Error(w, "read failed", http.StatusBadRequest)
			return
		case len(body) > companionMaxBody:
			http.Error(w, "too big", http.StatusRequestEntityTooLarge)
			return
		case json.Unmarshal(body, &in) != nil:
			http.Error(w, "want a JSON object", http.StatusBadRequest)
			return
		case len(in.Actions) > companionMaxActs:
			http.Error(w, fmt.Sprintf("at most %d actions", companionMaxActs), http.StatusBadRequest)
			return
		}
		for _, a := range in.Actions {
			if !actionIDRe.MatchString(a.ID) {
				http.Error(w, "an action id is a-z, 0-9, - _ . (at most 40)", http.StatusBadRequest)
				return
			}
		}
		if in.States == nil {
			in.States = map[string]compState{}
		}
		secs, _ := strconv.Atoi(r.URL.Query().Get("wait"))
		wait := min(max(time.Duration(secs)*time.Second, 0), companionMaxWait)
		presses := cp.sync(r.Context(), in.Actions, in.States, in.Results, wait)
		if presses == nil {
			presses = []compPress{}
		}
		out := map[string]any{"presses": presses}
		if q := r.URL.Query().Get("since"); q != "" && notes != nil {
			id, _ := strconv.Atoi(q)
			out["notes"] = notes.since(id)
		}
		w.Header().Set("Content-Type", "application/json")
		json.NewEncoder(w).Encode(out)
	}))
}
