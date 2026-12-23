// PC simulator: the panel's real UI code (main/ui.c, card_*.c, takeover.c, notify.c, panel.c) on LVGL for
// Linux, with the network layer replaced by a panel document read from a file. It runs headless on a
// simulated clock, taps on-screen labels the way a finger would, and saves PPM frames of a scripted
// walk-through; sim/png.py turns them into the README's PNGs and animated tour. Layouts come from
// `deskpanel demo-layout <dir>` (default.json is served from the start). Weather comes from
// `deskpanel demo-weather <dir>` output, frames already inflated to frame-<t>.raw by sim/run.sh; without
// a weather dir the aggregator answers 404 (weather not set up) and only the Weather tab is shot.
// --layouts walks through the layouts instead, starting with none (and no weather). --rebuilt runs the
// tour after two layout changes (its frames must match the plain tour's). --no-radar serves noradar.json
// and checks the tornado takeover without a radar card. --no-wifi is the flasher page's firmware before its
// settings.txt: Wi-Fi off, no data, no layout; it checks for the set-up note. --lights serves lights-demo.json with a
// fake Home Assistant behind the light and profile cards, and checks their taps, sheets and roll-back.
// --photos walks the background textures and the tour's Photos step, fed by `deskpanel demo-photo`.
//   deskpanel-sim [--layouts | --rebuilt | --no-radar | --no-wifi | --startup | --lights | --buttons | --photos | --wow] <panel.json> <layouts dir> <outdir> [<weather dir>]
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "astro_view.h"
#include "ellipse.h"
#include "lvgl.h"
#include "net.h"
#include "page.h"
#include "photo_view.h"
#include "startup.h"
#include "takeover.h"
#include "ui.h"

#define W 800
#define H 480

static uint32_t fb[W * H]; // XRGB8888, rendered in place (direct mode)
static uint32_t now_ms;
static panel_t doc;
static uint32_t doc_seq = 1;
static struct { int x, y; bool down; } finger;
static net_done_t done_result;
static bool done_pending;
static const char *outdir;
static int frames;

int64_t esp_timer_get_time(void) { return (int64_t)now_ms * 1000; }
// --rebuilt: its cards are rebuilt 1 s in, so its clock runs 1 s behind; they're built in the same wall-clock
// second as the plain tour's (the demo's first due date is exactly 24 h out, on the amber threshold).
static int clock_back;
// The UI reads wall time with time(): hand it DEMO_NOW (what the aggregator's demo data was made at) plus
// the simulated elapsed time, so every run draws the same clock. (The UI uses no other wall-clock call.)
time_t time(time_t *out)
{
    const char *e = getenv("DEMO_NOW");
    time_t t = (e ? (time_t)atoll(e) : 1795032000) + now_ms / 1000 - clock_back;
    if (out) *out = t;
    return t;
}
static uint32_t tick(void) { return now_ms; }

// --- the network layer, faked: the document never goes stale, POSTs succeed and show up at once ---
static bool time_ok = true; // SNTP has set the clock
static bool wifi_unset;     // --no-wifi: WIFI_SSID empty, so nothing ever arrives
static net_state_t wifi_state = NET_UP; // --startup walks it up from NET_OFF
static bool agg_quiet;                   // --startup: the aggregator hasn't answered yet
net_status_t net_status(void) { return (net_status_t){.state = wifi_unset ? NET_OFF : wifi_state, .rssi = -48, .time_ok = time_ok}; }
bool net_wifi_unset(void) { return wifi_unset; }
int64_t net_panel_age_ms(void) { return wifi_unset || agg_quiet ? -1 : 2000; }
void net_log_heap(const char *why) { (void)why; }

bool net_panel_take(panel_t *out, uint32_t *seen)
{
    if (wifi_unset || agg_quiet || *seen == doc_seq) {
        return false;
    }
    *out = doc;
    *seen = doc_seq;
    return true;
}

bool net_mark_done(const char *card_id)
{
    for (int b = 0; b < doc.nboards; b++) {
        for (int c = 0; c < doc.boards[b].ncards; c++) {
            panel_card_t *k = &doc.boards[b].cards[c];
            if (!strcmp(k->id, card_id)) {
                k->done = true;
                strcpy(k->list, "Done");
            }
        }
    }
    snprintf(done_result.card_id, sizeof done_result.card_id, "%s", card_id);
    done_result.status = 204;
    done_pending = true;
    doc_seq++;
    return true;
}

bool net_done_result(net_done_t *out)
{
    if (!done_pending) {
        return false;
    }
    *out = done_result;
    done_pending = false;
    return true;
}

bool net_mark_read(int upto)
{
    for (int i = 0; i < doc.nnotes; i++) {
        doc.notes[i].read |= doc.notes[i].id <= upto;
    }
    doc_seq++;
    return true;
}

static const char *wxdir;
static const char *alert_pre = "alert-"; // alert-<n>.json goes with weather.json, warning-alert-<n>.json with warning.json
static int alert_n = -1;                 // a fetch waiting to be taken
static weather_t wx;
static uint32_t wx_seq;
static net_frames_t wx_frames;
static uint16_t wx_px[WX_FRAMES][800 * 368];

static size_t slurp_in(const char *dir, const char *name, void *buf, size_t cap)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    size_t n = f ? fread(buf, 1, cap, f) : 0;
    if (f) {
        fclose(f);
    }
    return n;
}

static size_t slurp(const char *name, void *buf, size_t cap) { return slurp_in(wxdir, name, buf, cap); }

static const char *laydir;
static layout_t lay_doc;
static uint32_t lay_seq; // 0: no layout yet (and no SD copy)
static int lay_status;   // what GET /api/v1/layout last answered: 0 not yet, 200, 404 too old (the real net.c also has 5xx: aggregator not ready, keeping what's shown)

// Serve <layouts dir>/<name> as the aggregator's layout.
static void load_layout(const char *name)
{
    static char json[16384];
    size_t n = slurp_in(laydir, name, json, sizeof json);
    if (!layout_parse(json, n, &lay_doc)) {
        fprintf(stderr, "sim: can't read a layout from %s/%s\n", laydir, name);
        exit(1);
    }
    lay_status = 200;
    lay_seq++;
}

bool net_layout_take(layout_t *out, uint32_t *seen)
{
    if (*seen == lay_seq) {
        return false;
    }
    *out = lay_doc;
    *seen = lay_seq;
    return true;
}

int net_layout_status(void) { return lay_status; }

static cards_t cards_doc;
static uint32_t cards_seq; // 0: nothing served yet
static int cards_st;       // 200 when a cards file was loaded, 404 (aggregator too old) otherwise

// Serve <layouts dir>/<name> as the aggregator's /api/v1/cards. A missing file is the 404 of an old aggregator.
static void load_cards(const char *name)
{
    static char json[20480];
    size_t n = slurp_in(laydir, name, json, sizeof json);
    if (!n || !cards_parse(json, n, &cards_doc)) {
        cards_st = 404;
        return;
    }
    cards_st = 200;
    cards_seq++;
}

bool net_cards_take(cards_t *out, uint32_t *seen)
{
    if (*seen == cards_seq) {
        return false;
    }
    *out = cards_doc;
    *seen = cards_seq;
    return true;
}

int64_t net_cards_age_ms(void) { return 2000; }

int net_cards_status(void) { return cards_st; }

// --- lights: a fake Home Assistant behind net_light / net_profile, kept in the cards document's light entries.
// A request is answered 300 ms later (net_act_result), and only then changes the document, as the aggregator's
// would: until then the tile shows what the card expects. ---
static const struct { const char *name; int needs; const char *rgb; } lamp_colors[] = { // the aggregator's table
    {"soft", 2, "ffa957"}, {"neutral", 2, "ffd1a3"}, {"cool", 2, "e6f0ff"}, {"red", 4, "ff0000"},
    {"amber", 4, "ff9500"}, {"green", 4, "00ff00"}, {"cyan", 4, "00ffff"}, {"blue", 4, "0000ff"}, {"magenta", 4, "ff00ff"}};
#define LAMP_COLORS ((int)(sizeof lamp_colors / sizeof lamp_colors[0]))
typedef struct { bool on; int bri; char rgb[16]; } lamp_t; // bri 0: not looked at yet
static lamp_t lamps[CARDS_MAX];                           // by the entry's place in cards_doc
static struct { char id[24]; lamp_t l[CARDS_MAX]; } snaps[8]; // what each profile saved (here, not in the demo data)
static struct { net_act_t r; char kind; uint32_t at; } acts[8];
static int nacts;
static int act_status; // not 0: the next request answers this and changes nothing (204: Home Assistant ignored it)
static int bri_posts;  // "bri/N" requests so far
static int light_posts; // requests to a light so far, of any kind

static lamp_t *lamp(card_val_t *e)
{
    lamp_t *l = &lamps[e - cards_doc.c];
    if (!l->bri) {
        l->on = strcmp(e->v, "off");
        l->bri = l->on && e->f > 0 ? (int)(e->f * 100 + 0.5f) : 100;
        snprintf(l->rgb, sizeof l->rgb, "%s", e->v2);
    }
    return l;
}

static void lamp_show(card_val_t *e)
{
    lamp_t *l = lamp(e);
    bool dims = e->th & 1;
    if (!l->on) {
        strcpy(e->v, "off");
    } else if (dims) {
        snprintf(e->v, sizeof e->v, "%d%%", l->bri);
    } else {
        strcpy(e->v, "on");
    }
    e->f = !l->on ? 0 : dims ? l->bri / 100.f : 1;
    strcpy(e->v2, l->on ? l->rgb : "");
    cards_seq++;
}

static bool is_light(const char *id)
{
    for (int t = 0; t < lay_doc.ntabs; t++) {
        for (int k = 0; k < lay_doc.tabs[t].ncards; k++) {
            if (!strcmp(lay_doc.tabs[t].cards[k].id, id)) {
                return !strcmp(lay_doc.tabs[t].cards[k].type, "light");
            }
        }
    }
    return false;
}

static int fake_light(const char *id, const char *action)
{
    card_val_t *e = (card_val_t *)cards_find(&cards_doc, id);
    if (!e || !is_light(id)) {
        return 404;
    }
    lamp_t *l = lamp(e);
    if (!strncmp(action, "bri/", 4)) {
        if (!(e->th & 1)) {
            return 409;
        }
        l->on = atoi(action + 4) > 0;
        l->bri = l->on ? atoi(action + 4) : l->bri;
    } else if (!strncmp(action, "color/", 6)) {
        int i = 0;
        while (i < LAMP_COLORS && strcmp(lamp_colors[i].name, action + 6)) {
            i++;
        }
        if (i == LAMP_COLORS || !(e->th & lamp_colors[i].needs)) {
            return i == LAMP_COLORS ? 404 : 409;
        }
        strcpy(l->rgb, lamp_colors[i].rgb);
        l->on = true;
    } else {
        l->on = !strcmp(action, "toggle") ? !l->on : !strcmp(action, "on");
    }
    lamp_show(e);
    return 204;
}

static int fake_profile(const char *id, const char *action)
{
    card_val_t *e = (card_val_t *)cards_find(&cards_doc, id);
    int s = 0;
    while (s < 7 && snaps[s].id[0] && strcmp(snaps[s].id, id)) {
        s++;
    }
    if (!e) {
        return 404;
    }
    bool save = !strcmp(action, "save"), mine = snaps[s].id[0];
    if (!save && !strcmp(e->sub, "not saved")) {
        return 409;
    }
    for (int i = 0; i < cards_doc.n; i++) {
        card_val_t *c = &cards_doc.c[i];
        if (!is_light(c->id)) {
            continue;
        }
        if (save) {
            snaps[s].l[i] = *lamp(c);
        } else if (mine) {
            *lamp(c) = snaps[s].l[i];
        } else if (strstr(id, "off")) { // saved in the demo data, which the sim doesn't have: "All off" is all off
            lamp(c)->on = false;
        }
        lamp_show(c);
    }
    if (save) {
        snprintf(snaps[s].id, sizeof snaps[s].id, "%s", id);
        e->sub[0] = '\0';
        cards_seq++;
    }
    return 204;
}

// The PC Companion behind net_button: an action with a state flips it; a card the PC can't serve answers 503.
static int fake_button(const char *id, const char *action)
{
    card_val_t *e = (card_val_t *)cards_find(&cards_doc, id);
    if (!e || e->st == CV_NONE) {
        return e ? 503 : 404;
    }
    if (e->v[0]) {
        bool on = !strcmp(e->v, "on");
        snprintf(e->v, sizeof e->v, "%s", on ? "off" : "on");
        if (!strcmp(id, "bt-mic")) {
            snprintf(e->sub, sizeof e->sub, "%s", on ? "live" : "muted");
        }
        cards_seq++;
    }
    return 204;
}

static bool fake_act(char kind, const char *id, const char *action)
{
    if (nacts == 8) {
        return false;
    }
    acts[nacts].kind = kind;
    acts[nacts].at = now_ms + 300;
    snprintf(acts[nacts].r.card_id, sizeof acts[nacts].r.card_id, "%s", id);
    snprintf(acts[nacts].r.action, sizeof acts[nacts].r.action, "%s", action);
    nacts++;
    bri_posts += !strncmp(action, "bri/", 4);
    light_posts += kind == 'l';
    return true;
}

bool net_light(const char *card_id, const char *action) { return fake_act('l', card_id, action); }
bool net_profile(const char *card_id, const char *action) { return fake_act('p', card_id, action); }
bool net_button(const char *card_id) { return fake_act('b', card_id, "press"); }

bool net_act_result(net_act_t *out)
{
    if (!nacts || now_ms < acts[0].at) {
        return false;
    }
    *out = acts[0].r;
    out->status = act_status ? act_status : (acts[0].kind == 'l' ? fake_light : acts[0].kind == 'p' ? fake_profile : fake_button)(out->card_id, out->action);
    act_status = 0;
    memmove(acts, acts + 1, (size_t)--nacts * sizeof acts[0]);
    return true;
}

// WoW: sim/wow.json, a GET /api/v1/wow answer. wow_st is what the route answers, wow_age the milliseconds since its
// last good poll; wow_wanted is what the page last told the net task (true only while its tab is on screen).
static wow_t wow_doc;
static uint32_t wow_seq;
static int wow_st = 200;
static int64_t wow_age = 300;
static bool wow_wanted;

static void load_wow(void)
{
    static char json[8192];
    size_t n = slurp_in("sim", "wow.json", json, sizeof json);
    if (!wow_parse(json, n, &wow_doc)) {
        fprintf(stderr, "sim: can't read sim/wow.json\n");
        exit(1);
    }
    wow_seq++;
}

void net_wow_want(int every_ms) { wow_wanted = every_ms > 0 && every_ms <= 1000; } // (slower: off screen)

bool net_wow_take(wow_t *out, uint32_t *seen)
{
    if (*seen == wow_seq) {
        return false;
    }
    *out = wow_doc;
    *seen = wow_seq;
    return true;
}

int net_wow_status(void) { return wow_st; }

int64_t net_wow_age_ms(void) { return wow_age; }

// Astro: `deskpanel demo-astro` output in build/sim/astro (cwd is firmware/), skies inflated by sim/run.sh.
// load_astro("night" or "day") serves astro-<name>.json and sky-<name>.raw (change astro_doc and bump astro_seq to
// serve another document). astro_st is what GET /api/v1/astro answers (404: no location), astro_age the
// milliseconds since its last good poll.
static astro_t astro_doc;
static uint32_t astro_seq;
static int astro_st = 200;
static int64_t astro_age = 2000;
static uint16_t sky_px[SKY_W * SKY_H];
static uint32_t sky_seq;

static void load_astro(const char *name)
{
    static char json[2048];
    char file[32];
    snprintf(file, sizeof file, "astro-%s.json", name);
    size_t n = slurp_in("build/sim/astro", file, json, sizeof json);
    snprintf(file, sizeof file, "sky-%s.raw", name);
    if (!astro_parse(json, n, &astro_doc) || slurp_in("build/sim/astro", file, sky_px, sizeof sky_px) != SKY_BYTES) {
        fprintf(stderr, "sim: can't read the %s sky from build/sim/astro\n", name);
        exit(1);
    }
    astro_sky_fit(sky_px); // as net.c does with a download
    astro_seq++;
    sky_seq++;
}

bool net_astro_take(astro_t *out, uint32_t *seen)
{
    if (*seen == astro_seq) {
        return false;
    }
    *out = astro_doc;
    *seen = astro_seq;
    return true;
}

int net_astro_status(void) { return astro_st; }

int64_t net_astro_age_ms(void) { return astro_age; }

bool net_sky_take(const uint16_t **px, long long *t, uint32_t *seen) // one buffer, changed in place by load_astro
{
    if (*seen == sky_seq) {
        return false;
    }
    *px = sky_px;
    *t = astro_doc.sky;
    *seen = sky_seq;
    return true;
}

// Serve a weather document from the weather dir (weather.json; warning.json for the takeover), and the
// first time, the frames it lists.
static void load_weather(const char *name)
{
    static char json[8192];
    size_t n = slurp(name, json, sizeof json);
    if (!weather_parse(json, n, &wx)) {
        fprintf(stderr, "sim: can't read a weather document from %s/%s\n", wxdir, name);
        exit(1);
    }
    alert_pre = strcmp(name, "warning.json") ? "alert-" : "warning-alert-";
    wx_seq++;
    if (wx_frames.n) {
        return; // the demo's documents all list the same frames
    }
    for (int i = 0; i < wx.nframes; i++) {
        char raw[40];
        snprintf(raw, sizeof raw, "frame-%lld.raw", wx.frames[i]);
        if (slurp(raw, wx_px[i], sizeof wx_px[i]) != sizeof wx_px[i]) {
            fprintf(stderr, "sim: %s/%s is missing or short\n", wxdir, raw);
            exit(1);
        }
        wx_frames.t[i] = wx.frames[i];
        wx_frames.px[i] = wx_px[i];
        wx_frames.n = i + 1;
    }
}

bool net_weather_take(weather_t *out, uint32_t *seen)
{
    if (*seen == wx_seq) {
        return false;
    }
    *out = wx;
    *seen = wx_seq;
    return true;
}

int net_weather_status(void) { return wxdir ? 200 : 404; }

bool net_frames_take(net_frames_t *out, uint32_t *seen)
{
    if (*seen == 1 || !wx_frames.n) {
        return false;
    }
    *out = wx_frames;
    *seen = 1;
    return true;
}

bool net_fetch_alert(int n)
{
    alert_n = n;
    return true;
}

bool net_alert_take(int *n, int *status, char *buf, size_t cap) // answered at once, from the weather dir
{
    if (alert_n < 0) {
        return false;
    }
    char name[40];
    snprintf(name, sizeof name, "%s%d.json", alert_pre, alert_n);
    size_t len = slurp(name, buf, cap - 1);
    buf[len] = '\0';
    *n = alert_n;
    *status = len ? 200 : 404;
    alert_n = -1;
    return true;
}

// --- photos: the aggregator's demo pictures (`deskpanel demo-photo`, build/sim/pics/photo-<n>.raw), one after the
// other, each arriving 800 ms after it was asked for. photo_count 0 is the aggregator with no photos (404). ---
static uint16_t photo_px[800 * 480];
static uint32_t photo_seq;
static int photo_count = 3, photo_n = -1, photo_stat, photo_wants, photo_probes;
static int photo_known = -1; // what the last answer's X-Photos said; -1 none yet
static bool photo_enabled, photo_refuse, photo_have, photo_pending;
static uint32_t photo_due, photo_ready_at;

// The buffer is granted 700 ms after the layout asks (the net task was busy with it): the UI must follow that.
bool net_photo_ready(void) { return photo_enabled && now_ms >= photo_ready_at; }

bool net_photo_enable(bool on)
{
    if (on && !photo_refuse && !photo_enabled) {
        photo_ready_at = now_ms + 700;
    }
    photo_enabled = on && !photo_refuse;
    if (!photo_enabled) {
        photo_have = photo_pending = false;
        photo_known = -1;
    }
    return net_photo_ready();
}

int net_photo_count(void) { return photo_known; }

void net_photo_probe(void) // answered at once, headers only
{
    photo_probes++;
    photo_known = photo_count;
}

void net_photo_want(void)
{
    if (!photo_enabled || photo_pending) {
        return;
    }
    photo_have = false; // the buffer is the download's from here on
    photo_pending = true;
    photo_due = now_ms + 800;
    photo_wants++;
}

int net_photo_status(void) { return photo_stat; }

bool net_photo_take(const uint16_t **px, char id[13], uint32_t *seen)
{
    if (photo_pending && now_ms >= photo_due) {
        photo_pending = false;
        photo_stat = photo_count ? 200 : 404;
        photo_known = photo_count;
        if (photo_count) {
            char name[24];
            photo_n = (photo_n + 1) % photo_count;
            snprintf(name, sizeof name, "photo-%d.raw", photo_n);
            if (slurp_in("build/sim/pics", name, photo_px, sizeof photo_px) != sizeof photo_px) {
                fprintf(stderr, "sim: can't read build/sim/pics/%s\n", name);
                exit(1);
            }
            photo_have = true;
            photo_seq++;
        }
    }
    if (!photo_enabled || !photo_have || *seen == photo_seq) {
        return false;
    }
    *px = photo_px;
    snprintf(id, 13, "%012d", photo_n);
    *seen = photo_seq;
    return true;
}

// --- display, touch, clock ---
static void flush(lv_display_t *d, const lv_area_t *area, uint8_t *px) { lv_display_flush_ready(d); }

static void read_finger(lv_indev_t *indev, lv_indev_data_t *data)
{
    data->point.x = finger.x;
    data->point.y = finger.y;
    data->state = finger.down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void run(int ms)
{
    for (int t = 0; t < ms; t += 5) {
        now_ms += 5;
        lv_timer_handler();
    }
}

// A recolor label's text as it reads on screen: "#e3b341 12g# #b4bcc6 34s#" is "12g 34s".
static const char *unmarked(const char *t)
{
    static char buf[4096];
    size_t o = 0;
    for (bool in = false; *t && o + 1 < sizeof buf; t++) {
        if (*t != '#') {
            buf[o++] = *t;
        } else if (t[1] == '#') {
            buf[o++] = *t++; // "##" draws one '#'
        } else if (in || !strchr(t, ' ')) {
            in = false;
        } else {
            t = strchr(t, ' '); // past the colour
            in = true;
        }
    }
    buf[o] = '\0';
    return buf;
}

// The first visible label under `o` whose text equals `text` (or starts with it, if prefix). A recolor label
// matches by its text as written or as it reads.
static lv_obj_t *find(lv_obj_t *o, const char *text, bool prefix)
{
    if (lv_obj_check_type(o, &lv_label_class) && lv_obj_is_visible(o)) {
        const char *t = lv_label_get_text(o);
        for (int pass = 0; pass < (lv_label_get_recolor(o) ? 2 : 1); pass++, t = unmarked(t)) {
            if (prefix ? !strncmp(t, text, strlen(text)) : !strcmp(t, text)) {
                return o;
            }
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *f = find(lv_obj_get_child(o, (int32_t)i), text, prefix);
        if (f) {
            return f;
        }
    }
    return NULL;
}

// The first visible object of that class under `o` (depth first), or NULL.
static lv_obj_t *find_class(lv_obj_t *o, const lv_obj_class_t *cls)
{
    if (lv_obj_check_type(o, cls) && lv_obj_is_visible(o)) {
        return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *f = find_class(lv_obj_get_child(o, (int32_t)i), cls);
        if (f) {
            return f;
        }
    }
    return NULL;
}

// The first shown object under `o` that pokes out of the area `in`, or NULL.
static lv_obj_t *poking_out(lv_obj_t *o, const lv_area_t *in)
{
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i), *f;
        lv_area_t a;
        lv_obj_get_coords(c, &a);
        if (lv_obj_is_hidden(c)) {
            continue;
        }
        if (a.x1 < in->x1 || a.y1 < in->y1 || a.x2 > in->x2 || a.y2 > in->y2) {
            return c;
        }
        if ((f = poking_out(c, in))) {
            return f;
        }
    }
    return NULL;
}

// The tab on screen: its children are its cards, in layout order.
static lv_obj_t *shown_tab(lv_obj_t *tv)
{
    return lv_obj_get_child(lv_tabview_get_content(tv), (int32_t)lv_tabview_get_tab_active(tv));
}

// Nothing in a card on the tab on screen is cut off: everything stays inside the card's padding.
static bool cards_fit(lv_obj_t *tv)
{
    lv_obj_t *tab = shown_tab(tv);
    for (uint32_t i = 0; i < lv_obj_get_child_count(tab); i++) {
        lv_obj_t *card = lv_obj_get_child(tab, (int32_t)i);
        lv_area_t in, a;
        lv_obj_get_content_coords(card, &in);
        lv_obj_t *o = poking_out(card, &in);
        if (o) {
            lv_obj_get_coords(o, &a);
            fprintf(stderr, "sim: card %u on the tab: %d,%d-%d,%d is outside %d,%d-%d,%d\n", (unsigned)i, (int)a.x1,
                    (int)a.y1, (int)a.x2, (int)a.y2, (int)in.x1, (int)in.y1, (int)in.x2, (int)in.y2);
            return false;
        }
    }
    return true;
}

// Every gauge on the tab on screen keeps its number clear of its ring (round on the glass: ellipse_w() wide).
static bool gauges_clear(lv_obj_t *tv)
{
    lv_obj_t *tab = shown_tab(tv);
    for (uint32_t i = 0; i < lv_obj_get_child_count(tab); i++) {
        lv_obj_t *arc = find_class(lv_obj_get_child(tab, (int32_t)i), &lv_arc_class);
        int room = arc ? ellipse_w(lv_obj_get_width(arc)) - 2 * lv_obj_get_style_arc_width(arc, LV_PART_MAIN) - 2 : 0;
        if (arc && lv_obj_get_width(lv_obj_get_child(arc, 0)) > room) {
            fprintf(stderr, "sim: the gauge of card %u on the tab touches its ring (%d px in %d)\n", (unsigned)i,
                    (int)lv_obj_get_width(lv_obj_get_child(arc, 0)), room);
            return false;
        }
    }
    return true;
}

static bool differs(uint32_t a, uint32_t b) // by more than 12 in a channel
{
    for (int s = 0; s < 24; s += 8) {
        if (abs((int)(a >> s & 0xff) - (int)(b >> s & 0xff)) > 12) {
            return true;
        }
    }
    return false;
}

// Every opaque gauge on the tab on screen is round on the glass: across its middle rows ellipse_w(h) wide (± 1), and
// its top at its box's (± 1).
static bool gauges_round(lv_obj_t *tv)
{
    lv_refr_now(NULL);
    lv_obj_t *tab = shown_tab(tv);
    for (uint32_t i = 0; i < lv_obj_get_child_count(tab); i++) {
        lv_obj_t *arc = find_class(lv_obj_get_child(tab, (int32_t)i), &lv_arc_class);
        if (!arc || lv_obj_get_style_opa_recursive(arc, LV_PART_MAIN) < LV_OPA_MAX) {
            continue;
        }
        lv_area_t a;
        lv_obj_get_coords(arc, &a);
        int h = lv_area_get_height(&a), cx = a.x1 + h / 2, cy = a.y1 + h / 2, want = ellipse_w(h);
        int x0 = W, x1 = -1, top = H;
        uint32_t bg = fb[a.y1 * W + a.x1];
        for (int y = cy - 2; y <= cy + 2; y++) {
            for (int x = a.x1; x <= a.x2; x++) {
                if (differs(fb[y * W + x], bg)) {
                    x0 = LV_MIN(x0, x);
                    x1 = LV_MAX(x1, x);
                }
            }
        }
        for (int y = a.y1 - 1; y <= cy && top == H; y++) {
            top = differs(fb[y * W + cx], bg) ? y : H;
        }
        if (abs(x1 - x0 + 1 - want) > 1 || abs(top - (int)a.y1) > 1) {
            fprintf(stderr, "sim: the gauge of card %u is %d px wide, want %d \xc2\xb1 1 (top %d, box %d)\n",
                    (unsigned)i, x1 - x0 + 1, want, top, (int)a.y1);
            return false;
        }
    }
    return true;
}

// Along the middle of the gauge's band, in 1° steps 8° clear of every end, the track and the value each keep one
// colour (± 4 a channel): greyed, a part blended twice where its arcs overlap would show.
static bool gauge_even(lv_obj_t *arc)
{
    lv_refr_now(NULL);
    lv_area_t a;
    lv_obj_get_coords(arc, &a);
    int h = lv_area_get_height(&a);
    float r = h / 2.0f - lv_obj_get_style_arc_width(arc, LV_PART_MAIN) / 2.0f, cx = a.x1 + h / 2, cy = a.y1 + h / 2;
    int rot = lv_arc_get_rotation(arc) + 90, a0 = lv_arc_get_bg_angle_start(arc) + rot; // degrees from up
    int bg = lv_arc_get_bg_angle_end(arc) - lv_arc_get_bg_angle_start(arc);
    int val = lv_arc_get_angle_end(arc) - lv_arc_get_angle_start(arc);
    int v = lv_arc_get_angle_start(arc) + rot + (val % 360 + 360) % 360;
    int ends[2][2] = {{a0, v}, {v, a0 + (bg % 360 + 360) % 360}}; // the value, then the track past it
    for (int p = 0; p < 2; p++) {
        int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
        for (int d = ends[p][0] + 8; d <= ends[p][1] - 8; d++) {
            float t = d * (float)M_PI / 180;
            uint32_t px = fb[lroundf(cy - r * cosf(t)) * W + lroundf(cx + r * sinf(t) / PANEL_ASPECT)];
            for (int c = 0; c < 3; c++) {
                lo[c] = LV_MIN(lo[c], (int)(px >> (8 * c) & 0xff));
                hi[c] = LV_MAX(hi[c], (int)(px >> (8 * c) & 0xff));
            }
        }
        for (int c = 0; c < 3; c++) {
            if (hi[c] - lo[c] > 4) {
                fprintf(stderr, "sim: the gauge's %s varies by %d along its band\n", p ? "track" : "value", hi[c] - lo[c]);
                return false;
            }
        }
    }
    return true;
}

// A full redraw changes nothing: the redraws so far left no pixel a full one doesn't draw.
static bool redraw_clean(void)
{
    static uint32_t before[W * H];
    lv_refr_now(NULL);
    memcpy(before, fb, sizeof fb);
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
    return !memcmp(before, fb, sizeof fb);
}

// The card (a child of the tab on screen) holding the visible label `text`, or NULL.
static lv_obj_t *card_with(lv_obj_t *tv, const char *text)
{
    lv_obj_t *tab = shown_tab(tv);
    lv_obj_t *o = find(tab, text, false);
    while (o && lv_obj_get_parent(o) != tab) {
        o = lv_obj_get_parent(o);
    }
    return o;
}

static void touch(int x, int y, int ms) // a finger down for ms: 100 is a tap, past 400 a long press
{
    finger.x = x;
    finger.y = y;
    finger.down = true;
    run(ms);
    finger.down = false;
    run(700);
}

static void press(int x, int y) { touch(x, y, 100); }

static void touch_obj(lv_obj_t *o, int ms) // its middle
{
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    touch((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2, ms);
}

static void tap_at(const char *text, bool prefix)
{
    lv_obj_t *o = find(lv_layer_top(), text, prefix); // sheets and pop-ups first
    if (!o) {
        o = find(lv_screen_active(), text, prefix);
    }
    if (!o) {
        fprintf(stderr, "sim: nothing labelled \"%s\" on screen\n", text);
        exit(1);
    }
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    press((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
}

static void tap(const char *text) { tap_at(text, false); }

static void shot(const char *name)
{
    lv_refr_now(NULL);
    char path[512];
    snprintf(path, sizeof path, "%s/%02d-%s.ppm", outdir, frames++, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        perror(path);
        exit(1);
    }
    fprintf(f, "P6\n%d %d\n255\n", W, H);
    for (int i = 0; i < W * H; i++) {
        uint8_t rgb[3] = {(uint8_t)(fb[i] >> 16), (uint8_t)(fb[i] >> 8), (uint8_t)fb[i]};
        fwrite(rgb, 1, 3, f);
    }
    fclose(f);
    fprintf(stderr, "sim: %s\n", path);
}

static int fail(const char *what)
{
    fprintf(stderr, "sim: %s\n", what);
    return 1;
}

static int gpu_fan(lv_obj_t *tv, const panel_t *demo);

// The layouts walk-through: the messages before there's a layout, then the demo layouts on the Homelab tab,
// then a layout change while a sheet is open.
static int layouts(void)
{
    tap("OK"); // the newest note's pop-up
    shot("layout-none"); // no answer from /api/v1/layout yet, and no SD copy
    lay_status = 404;
    run(600);
    shot("layout-404");
    load_layout("default.json");
    run(600);
    shot("homelab-grid");
    load_layout("gpu1.json");
    run(600);
    shot("homelab-gpu1");
    panel_gpu_t two[PANEL_MAX_GPUS]; // gpu4.json names hosts a..d: give the demo's two GPUs those names
    memcpy(two, doc.gpus, sizeof two);
    for (int i = 0; i < 4; i++) {
        doc.gpus[i] = two[i & 1];
        snprintf(doc.gpus[i].host, sizeof doc.gpus[i].host, "%c", 'a' + i);
    }
    doc.ngpus = 4;
    doc_seq++;
    load_layout("gpu4.json");
    run(600);
    shot("homelab-gpu4");
    memcpy(doc.gpus, two, sizeof two);
    doc.ngpus = 2;
    doc_seq++;
    load_layout("gpu0.json");
    run(600);
    shot("homelab-gpu0");
    doc.svcs[doc.nsvcs - 1].on = false; // a service hidden behind "+N" goes down: the "+N" turns red
    doc_seq++;
    run(600);
    lv_obj_t *more = find(lv_screen_active(), "+2", false);
    if (!more || !lv_color_eq(lv_obj_get_style_text_color(more, 0), lv_color_hex(COL_BAD))) {
        return fail("a down service behind \"+2\" didn't turn it red");
    }
    doc.svcs[doc.nsvcs - 1].on = true;
    doc_seq++;
    load_layout("custom.json"); // moved and resized cards, and a pool card for "tnak", which doesn't exist
    run(600);
    shot("layout-unknown-src");
    if (!find(lv_screen_active(), "no pool 'tnak'", false)) {
        return fail("the 'tnak' pool card doesn't say \"no pool 'tnak'\"");
    }

    // A new layout while a sheet is open: the rebuild closes it, and the new cards answer taps.
    load_layout("default.json");
    run(600);
    tap("NAS ALERTS");
    if (!ui_sheet_is_open()) {
        return fail("the NAS alerts card didn't open its sheet");
    }
    load_layout("gpu1.json");
    run(1000);
    if (ui_sheet_is_open() || find(lv_layer_top(), "NAS alerts", false)) {
        return fail("the sheet is still open after a layout change");
    }
    tap("workstation"); // the new GPU card
    tap("NAS ALERTS");
    shot("layout-rebuild");
    if (!ui_sheet_is_open()) {
        return fail("the new NAS alerts card didn't open its sheet");
    }

    // Every Homelab card at every designed size, on two tabs, nothing cut off. The 2x3 GPU card's tap opens
    // the second: tapped on its bar, it must still get there (a clickable bar would swallow the tap).
    load_layout("sizes.json");
    run(600);
    shot("sizes");
    lv_obj_t *bar = find_class(lv_screen_active(), &lv_bar_class), *tv = find_class(lv_screen_active(), &lv_tabview_class);
    if (!bar || !tv) {
        return fail("no bar or no tabview on the sizes tab");
    }
    if (!cards_fit(tv)) {
        return fail("a card on the sizes tab doesn't fit its contents");
    }
    lv_area_t a;
    lv_obj_get_coords(bar, &a);
    press((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
    run(600);
    if (lv_tabview_get_tab_active(tv) != 1) {
        return fail("a tap on the GPU card's bar didn't reach the card");
    }
    shot("sizes-2");
    if (!cards_fit(tv)) {
        return fail("a card on the second sizes tab doesn't fit its contents");
    }
    // No services and 16 peers: the 4x2 dots card's one group wraps onto its second line and ends in "+N".
    static panel_t demo; // the demo data, for what follows
    demo = doc;
    static const char *const names[] = {"desktop-tower", "kitchen-tablet", "living-room-tv", "office-printer", "router",
                                        "doorbell-camera", "watch", "kiosk", "nas-2", "car"};
    for (int i = 0; i < (int)(sizeof names / sizeof names[0]) && doc.npeers < PANEL_MAX_PEERS; i++) {
        panel_peer_t *pe = &doc.peers[doc.npeers++];
        snprintf(pe->name, sizeof pe->name, "%s", names[i]);
        pe->on = i % 4 != 2;
    }
    doc.nsvcs = 0;
    doc_seq++;
    run(600);
    shot("sizes-wrap");
    if (!cards_fit(tv)) {
        return fail("a card doesn't fit its contents with 16 peers");
    }

    // Names as long as a real setup's. The layout names them before the data does, so its cards say "no pool
    // 'archive-4tb-02'" (and with one peer and one service the 2x1 dots card keeps both titles); then the
    // data catches up; then the default layout. Nothing may poke out of a card.
    doc = demo;
    doc.peers[0] = doc.peers[1]; // "nas"
    doc.svcs[0] = doc.svcs[2];   // "pihole"
    doc.npeers = doc.nsvcs = 1;
    doc_seq++;
    load_layout("sizes-longnames.json");
    run(600);
    ui_show_tab("Sizes");
    run(600);
    shot("sizes-longnames-missing");
    if (!cards_fit(tv)) {
        return fail("a card saying its long source is missing doesn't fit");
    }
    doc = demo;
    snprintf(doc.gpus[0].host, sizeof doc.gpus[0].host, "studio");
    snprintf(doc.gpus[0].name, sizeof doc.gpus[0].name, "RTX 5060 Ti");
    snprintf(doc.gpus[1].host, sizeof doc.gpus[1].host, "storage");
    snprintf(doc.gpus[1].name, sizeof doc.gpus[1].name, "RTX 2070 SUPER");
    snprintf(doc.pools[0].name, sizeof doc.pools[0].name, "media-vault1");
    snprintf(doc.pools[1].name, sizeof doc.pools[1].name, "archive-4tb-02");
    doc_seq++;
    run(600);
    shot("sizes-longnames");
    if (!cards_fit(tv)) {
        return fail("a card on the sizes tab doesn't fit long names");
    }
    ui_show_tab("Sizes 2");
    run(600);
    shot("sizes-longnames-2");
    if (!cards_fit(tv)) {
        return fail("a card on the second sizes tab doesn't fit long names");
    }
    load_layout("longnames.json");
    run(600);
    shot("homelab-longnames");
    if (!cards_fit(tv)) {
        return fail("a Homelab card doesn't fit long names");
    }

    // General cards fed by cards.json (served from the start): every type at every designed size, a tab per
    // shot, then the longest title, value and reason on the small sizes. Nothing may poke out of a card.
    load_layout("general-sizes.json");
    run(600);
    for (int i = 0; i < lay_doc.ntabs; i++) {
        char name[24];
        snprintf(name, sizeof name, i ? "general-sizes-%d" : "general-sizes", i + 1);
        ui_show_tab(lay_doc.tabs[i].name);
        run(600);
        shot(name);
        if (!cards_fit(tv)) {
            return fail("a general card doesn't fit its contents");
        }
        if (!gauges_round(tv)) {
            return fail("a gauge isn't round on the glass");
        }
        if (!strncmp(lay_doc.tabs[i].name, "Gen graphs", 10) && !find_class(shown_tab(tv), &lv_chart_class)) {
            return fail("a graph card draws no graph");
        }
    }
    ui_show_tab(lay_doc.tabs[0].name);
    run(600);
    for (int i = 0; i < cards_doc.n; i++) { // the 1-column cards lose their entries: they say "—"; the 1x2
        card_val_t *e = &cards_doc.c[i];      // gauge is "none" with a reason instead, shown in its title row
        if (!strcmp(e->id, "gs-gauge-1x2")) {
            e->st = CV_NONE;
            snprintf(e->sub, sizeof e->sub, "set PROMETHEUS_URL");
        } else if (strstr(e->id, "-1x")) {
            e->id[0] = '_';
        }
    }
    cards_seq++;
    run(600);
    shot("general-none");
    lv_obj_t *load = card_with(tv, "Load");
    if (!load || !find(load, "\xe2\x80\x94", false)) {
        return fail("a general card with no entry in the cards document doesn't say \"\xe2\x80\x94\"");
    }
    if (!find(lv_screen_active(), "set P", true)) {
        return fail("a gauge with no value doesn't show the aggregator's reason");
    }
    // Stale, warn and bad: a greyed card, amber and red edges and values.
    load_cards("cards.json");
    static const struct { const char *id; cv_state_t st; } states[] = {
        {"gs-num-1x2", CV_STALE}, {"gs-bar-1x2", CV_WARN}, {"gs-gauge-2x3", CV_WARN},
        {"gs-gauge-1x2", CV_BAD}, {"gs-num-1x1", CV_BAD}};
    for (size_t i = 0; i < sizeof states / sizeof states[0]; i++) {
        card_val_t *e = (card_val_t *)cards_find(&cards_doc, states[i].id);
        if (!e) {
            return fail("cards.json lacks a general-sizes card");
        }
        e->st = states[i].st;
    }
    cards_seq++;
    run(600);
    shot("general-states");
    lv_obj_t *stale = card_with(tv, "Load"), *warn = card_with(tv, "Disk /");
    if (!stale || lv_obj_get_style_opa(stale, 0) != LV_OPA_60 || !warn ||
        !lv_color_eq(lv_obj_get_style_border_color(warn, 0), lv_color_hex(COL_WARN))) {
        return fail("a stale general card isn't greyed, or a warn one has no amber edge");
    }
    // Greyed, a gauge blends each part once: no lighter seams where its arcs overlap. (No shot: the next step's
    // load_cards puts it back.)
    ((card_val_t *)cards_find(&cards_doc, "gs-gauge-1x2"))->st = CV_STALE;
    cards_seq++;
    run(600);
    lv_obj_t *grey = card_with(tv, "Temp"), *ring = grey ? find_class(grey, &lv_arc_class) : NULL;
    if (!ring || lv_obj_get_style_opa(grey, 0) != LV_OPA_60 || !gauge_even(ring)) {
        return fail("a greyed gauge isn't even along its band");
    }
    // A redraw of part of it (its left middle: the band and some of its number) matches a full one: its layers are
    // only as big as the redraw, and the arcs stay centred on the gauge.
    lv_area_t part;
    lv_obj_get_coords(ring, &part);
    int ph = lv_obj_get_height(ring);
    part = (lv_area_t){part.x1, part.y1 + ph / 4, part.x1 + ph / 2, part.y1 + 3 * ph / 4};
    lv_obj_invalidate_area(ring, &part);
    if (!redraw_clean()) {
        return fail("a partial redraw of a greyed gauge differs from a full one");
    }
    // Graphs short of an hour: CPU has its newest 10 points, drawn in the right 10/60 of its plot; Network has no
    // value (its reason, an empty plot); Temp is stale.
    load_cards("cards.json");
    ui_show_tab("Gen graphs");
    for (int i = 0; i < cards_doc.n; i++) {
        card_val_t *e = &cards_doc.c[i];
        size_t n = strlen(e->g[0]);
        if (!strcmp(e->id, "gs-graph-4x3") && n >= 10) {
            memmove(e->g[0], e->g[0] + n - 10, 11);
        } else if (!strcmp(e->id, "gs-graph-2x2")) {
            e->st = CV_NONE;
            e->v[0] = e->v2[0] = '\0';
            e->ng = 0;
            snprintf(e->sub, sizeof e->sub, "no data");
        } else if (!strcmp(e->id, "gs-graph-2x3")) {
            e->st = CV_STALE;
        }
    }
    cards_seq++;
    run(600);
    shot("general-graph-short");
    lv_obj_t *cpu = card_with(tv, "CPU"), *plot = cpu ? find_class(cpu, &lv_chart_class) : NULL;
    if (!plot) {
        return fail("the CPU graph card draws no graph");
    }
    lv_area_t pa;
    lv_obj_get_coords(plot, &pa);
    int x0 = W, x1 = -1, pw = lv_area_get_width(&pa); // line 1's (accent blue) pixels in the plot
    for (int y = pa.y1; y <= pa.y2; y++) {
        for (int x = pa.x1; x <= pa.x2; x++) {
            uint32_t p = fb[y * W + x];
            if ((int)(p & 0xff) - (int)((p >> 16) & 0xff) > 60) {
                x0 = x < x0 ? x : x0;
                x1 = x > x1 ? x : x1;
            }
        }
    }
    if (x0 < pa.x1 + pw * 50 / 60 - 2 || x0 > pa.x1 + pw * 52 / 60 || x1 < pa.x2 - 4) {
        fprintf(stderr, "sim: line 1 spans x %d..%d in the plot %d..%d\n", x0, x1, (int)pa.x1, (int)pa.x2);
        return fail("a 10-point series isn't drawn in the right 10/60 of its graph");
    }
    if (!find(card_with(tv, "Network"), "no data", false)) {
        return fail("a graph with no value doesn't show the aggregator's reason");
    }
    if (!cards_fit(tv)) {
        return fail("a graph card short of an hour doesn't fit its contents");
    }
    // Two values at 2x3 (C9): the Temp card becomes a second network graph, "Uplink"; its values sit 20 px apart.
    load_cards("cards.json");
    card_val_t *pair = (card_val_t *)cards_find(&cards_doc, "gs-graph-2x3");
    const card_val_t *net = cards_find(&cards_doc, "gs-graph-2x2");
    layout_card_t *temp = &lay_doc.tabs[1].cards[2];
    if (!pair || !net || strcmp(temp->id, "gs-graph-2x3")) {
        return fail("cards.json or general-sizes.json lacks a graph card");
    }
    *pair = *net;
    snprintf(pair->id, sizeof pair->id, "gs-graph-2x3");
    cards_seq++;
    snprintf(temp->title, sizeof temp->title, "Uplink");
    lay_seq++;
    run(600);
    shot("general-graph-two");
    lv_obj_t *up = card_with(tv, "Uplink"), *dn = up ? find(up, "\xe2\x86\x93", true) : NULL; // ↓, then ↑
    up = up ? find(up, "\xe2\x86\x91", true) : NULL;
    lv_area_t da, ua;
    if (!dn || !up) {
        return fail("a 2x3 graph doesn't show its two values");
    }
    lv_obj_get_coords(dn, &da);
    lv_obj_get_coords(up, &ua);
    if (ua.x1 - da.x2 < 20) {
        return fail("a 2x3 graph's two values sit less than 20 px apart");
    }
    if (!cards_fit(tv)) {
        return fail("a 2x3 graph with two values doesn't fit its contents");
    }
    load_cards("cards.json");
    for (int i = 0; i < cards_doc.n; i++) { // Ruling C8: the 1x2 number and bar carry a 23-byte sub-line too, and
        card_val_t *e = &cards_doc.c[i];      // the none cards (gl-many) a 23-byte reason
        if (!strcmp(e->id, "gl-num-1x2") || !strcmp(e->id, "gl-bar-1x2") || !strncmp(e->id, "gl-many", 7)) {
            memset(e->sub, 'w', 23);
            e->sub[23] = '\0';
        }
    }
    cards_seq++;
    load_layout("general-long.json");
    run(600);
    shot("general-long");
    if (!cards_fit(tv)) {
        return fail("a general card doesn't fit long text");
    }
    // ...and at a graph size (C9): a 2x2 graph with two 15-byte values beside the 27-byte title leaves the title
    // some room (its "...", at least).
    layout_tab_t *gl = &lay_doc.tabs[0];
    layout_card_t *k = &gl->cards[gl->ncards++];
    *k = gl->cards[0];
    snprintf(k->id, sizeof k->id, "gs-graph-2x2");
    snprintf(k->type, sizeof k->type, "graph");
    k->col = 1, k->row = 5, k->w = k->h = 2;
    card_val_t *lv = (card_val_t *)cards_find(&cards_doc, "gs-graph-2x2");
    if (!lv) {
        return fail("cards.json lacks gs-graph-2x2");
    }
    memset(lv->v, 'w', 15), lv->v[15] = '\0';
    memcpy(lv->v2, lv->v, sizeof lv->v);
    cards_seq++;
    lay_seq++;
    run(600);
    shot("general-long-graph");
    lv_obj_t *title = lv_obj_get_child(lv_obj_get_child(lv_obj_get_child(shown_tab(tv), gl->ncards - 1), 0), 0);
    if (!cards_fit(tv) || lv_obj_get_width(title) < 16) {
        return fail("a 2x2 graph with two long values doesn't fit, or leaves its title no room");
    }
    // The approved mockup: the "server" tab beside the default ones.
    load_layout("server.json");
    run(600);
    ui_show_tab("server");
    run(600);
    shot("server-tab");
    cpu = card_with(tv, "server CPU");
    if (!cpu || !find_class(cpu, &lv_chart_class)) {
        return fail("the server CPU card draws no graph");
    }
    if (!cards_fit(tv)) {
        return fail("a card on the server tab doesn't fit its contents");
    }

    // JSON source (Stage 3): an app's status JSON as a number with a unit, a graph, a status from a string ("running"),
    // a gauge and a bar. The demo answers any json: key with a wave and the "status" path with the word.
    load_cards("cards.json");
    load_layout("json-demo.json");
    run(600);
    shot("json-demo");
    lv_obj_t *js = card_with(tv, "App"), *jq = card_with(tv, "Queue");
    const card_val_t *jv = cards_find(&cards_doc, "js-queue");
    const card_val_t *ja = cards_find(&cards_doc, "js-app");
    if (!js || !ja || strcmp(ja->v, "up") || ja->st != CV_OK || !jq || !jv || !strstr(jv->v, "jobs") || !find(jq, jv->v, false) ||
        !find_class(card_with(tv, "Latency"), &lv_chart_class) || !cards_fit(tv)) {
        return fail("the JSON demo doesn't show a number with its unit, a graph and a status from a string");
    }

    // GPU slots (S2): today's card beside VRAM as a graph, power as text over temp and procs, and a 2x2 util graph
    // (line 2 gives it its room). Nothing may poke out of a card.
    doc = demo; // the hosts' own names again
    doc_seq++;
    load_layout("gpu-slots.json");
    run(600);
    shot("gpu-slots");
    static const struct { bool bar, chart; const char *line1; } want[] = {
        {true, false, "VRAM  "}, {false, true, "VRAM  "}, {false, false, "Power "}, {false, true, "Util "}};
    lv_obj_t *tab = shown_tab(tv);
    for (int i = 0; i < 4; i++) {
        lv_obj_t *c = lv_obj_get_child(tab, i);
        if (!c || !find_class(c, &lv_bar_class) != !want[i].bar || !find_class(c, &lv_chart_class) != !want[i].chart ||
            !find(c, want[i].line1, true)) {
            fprintf(stderr, "sim: GPU card %d on the GPU slots tab\n", i);
            return fail("a GPU card doesn't draw its slots");
        }
    }
    char l2[48];
    snprintf(l2, sizeof l2, "%d°  " LV_SYMBOL_BULLET "  %d proc", doc.gpus[1].temp, doc.gpus[1].procs); // server: 1
    if (!find(lv_obj_get_child(tab, 2), l2, false)) {
        return fail("line 2 doesn't read temp and procs");
    }
    snprintf(l2, sizeof l2, "%d%%  " LV_SYMBOL_BULLET "  %d W", doc.gpus[0].util, doc.gpus[0].power);
    if (!find(lv_obj_get_child(tab, 0), l2, false) || find(lv_obj_get_child(tab, 3), l2, false)) {
        return fail("the default GPU card lost its line 2, or the 2x2 graph kept it");
    }
    if (!cards_fit(tv)) {
        return fail("a GPU card with slots doesn't fit its contents");
    }
    // Every other size, some slots falling back: a 1x3 temp graph (its gauge shrinks for it); a 1x2's graph slot
    // draws a bar, or power (no bar) its text; a 1x1, two 1x3s and a 2x2 with other gauges (one 1x3's small, over
    // the server's temp graph), a 2x3 VRAM graph with no line 2. The server's GPU at 100 % util: the widest gauge text.
    static const struct { int col, row, w, h; const char *id, *src, *gauge, *line1, *as, *line2[2]; } extra[] = {
        {2, 1, 1, 2, "gp-1x2-graph", "server", "temp", "vram", "graph", {"util", "power"}},
        {2, 3, 1, 2, "gp-1x2-power", "server", "temp", "power", "graph", {"util", "power"}},
        {1, 4, 1, 1, "gp-1x1-util", "server", "util", "vram", "bar", {"util", "power"}},
        {4, 1, 1, 3, "gp-1x3-util", "server", "util", "util", "bar", {""}},
        {3, 1, 1, 3, "gp-1x3-graph", "server", "util", "temp", "graph", {""}},
        {1, 5, 2, 2, "gp-2x2-text", "server", "vram", "temp", "text", {"procs"}},
        {3, 4, 2, 3, "gp-vram-graph", "workstation", "vram", "vram", "graph", {""}}};
    layout_tab_t *t2 = &lay_doc.tabs[1];
    for (size_t i = 0; i < sizeof extra / sizeof extra[0]; i++) {
        layout_card_t *m = &t2->cards[t2->ncards++];
        *m = t2->cards[0]; // the 1x3 temp graph
        m->col = extra[i].col, m->row = extra[i].row, m->w = extra[i].w, m->h = extra[i].h;
        snprintf(m->id, sizeof m->id, "%s", extra[i].id);
        snprintf(m->src, sizeof m->src, "%s", extra[i].src);
        snprintf(m->gauge, sizeof m->gauge, "%s", extra[i].gauge);
        snprintf(m->line1, sizeof m->line1, "%s", extra[i].line1);
        snprintf(m->as, sizeof m->as, "%s", extra[i].as);
        for (int j = 0; j < 2; j++) {
            snprintf(m->line2[j], sizeof m->line2[j], "%s", extra[i].line2[j] ? extra[i].line2[j] : "");
        }
    }
    lay_seq++;
    doc.gpus[1].util = 100;
    doc_seq++;
    run(600);
    ui_show_tab("GPU slots 2");
    run(600);
    shot("gpu-slots-2");
    tab = shown_tab(tv);
    lv_obj_t *g13 = lv_obj_get_child(tab, 0), *g12 = lv_obj_get_child(tab, 1), *gpw = lv_obj_get_child(tab, 2);
    if (!find_class(g13, &lv_chart_class) || !find_class(g13, &lv_arc_class) || !find(g13, "Temp ", true) ||
        !find_class(g12, &lv_bar_class) || find_class(g12, &lv_chart_class) ||
        find_class(gpw, &lv_bar_class) || find_class(gpw, &lv_chart_class) || !find(gpw, "Power ", true)) {
        return fail("a GPU slot doesn't fall back where it doesn't fit");
    }
    if (!cards_fit(tv)) {
        return fail("a GPU card with slots doesn't fit its contents at a smaller size");
    }
    if (!gauges_clear(tv) || !gauges_round(tv)) {
        return fail("a gauge's number touches its ring");
    }
    // A graph slot with no history yet ("st":"none"): the 1x3 keeps its text, over an empty plot, never "—".
    card_val_t *e = (card_val_t *)cards_find(&cards_doc, "gp-1x3-graph");
    if (!e) {
        return fail("cards.json lacks gp-1x3-graph");
    }
    e->st = CV_NONE;
    e->ng = 0;
    cards_seq++;
    run(600);
    if (!find(g13, "Temp ", true) || !find_class(g13, &lv_chart_class) || find(g13, "\xe2\x80\x94", false)) {
        return fail("a GPU graph with no history yet doesn't keep its text over an empty plot");
    }
    // Its history goes stale: the plot keeps its points, greyed; the text (from /panel) doesn't grey.
    load_cards("cards.json");
    if (!(e = (card_val_t *)cards_find(&cards_doc, "gp-1x3-graph"))) {
        return fail("cards.json lacks gp-1x3-graph");
    }
    e->st = CV_STALE;
    run(600);
    if (lv_obj_get_style_opa(find_class(g13, &lv_chart_class), 0) != LV_OPA_60 ||
        lv_obj_get_style_opa(g13, 0) != LV_OPA_COVER) {
        return fail("a GPU graph with stale history isn't greyed, or greys the whole card");
    }
    // The agent goes offline: line 1 reads "--", not a false zero.
    doc.gpus[1].up = false;
    doc_seq++;
    run(600);
    if (!find(gpw, "Power --", false) || !find(g13, "Temp --", false)) {
        return fail("an offline GPU's line 1 shows a reading");
    }
    return gpu_fan(tv, &demo);
}

// The fan's entries in the cards document (ids gf-*): fan text v and fraction f (-1: unknown); an old agent also has
// no fan history, so its fan graphs have no points.
static void fan_entries(const char *v, float f, bool old_agent)
{
    for (int i = 0; i < cards_doc.n; i++) {
        card_val_t *e = &cards_doc.c[i];
        if (strncmp(e->id, "gf-", 3)) {
            continue;
        }
        snprintf(e->v, sizeof e->v, "%s", v);
        e->f = f;
        for (int t = 0; t < lay_doc.ntabs; t++) {
            for (int k = 0; k < lay_doc.tabs[t].ncards; k++) {
                const layout_card_t *lc = &lay_doc.tabs[t].cards[k];
                if (old_agent && !strcmp(lc->id, e->id) && !strcmp(lc->line1, "fan") && !strcmp(lc->as, "graph")) {
                    e->st = CV_NONE, e->ng = 0;
                }
            }
        }
    }
    cards_seq++;
}

// GPU fan (J7), the fan in every slot at every size: the workstation's spinning, the server's at 0 % (zero-RPM: a
// reading, not unknown), and nas, a passively cooled GPU with no reading ("--"). The demo has two GPUs: nas joins
// the panel document as a copy of the server's. Then the widest number (100 %) and an old agent (no fan at all).
static int gpu_fan(lv_obj_t *tv, const panel_t *demo)
{
    doc = *demo;
    doc.gpus[2] = demo->gpus[1];
    snprintf(doc.gpus[2].host, sizeof doc.gpus[2].host, "nas");
    snprintf(doc.gpus[2].name, sizeof doc.gpus[2].name, "Tesla P4");
    doc.ngpus = 3;
    doc_seq++;
    load_cards("cards.json");
    load_layout("gpu-fan.json");
    run(600);
    ui_show_tab("GPU fan");
    run(600);
    shot("gpu-fan");
    const card_val_t *ws = cards_find(&cards_doc, "gf-ws-graph");
    if (!ws || ws->f < 0 || !cards_find(&cards_doc, "gf-srv-bar") || cards_find(&cards_doc, "gf-srv-bar")->f != 0) {
        return fail("cards.json lacks the workstation's or the server's fan");
    }
    char wl1[24], sl2[48], nl2[48];
    snprintf(wl1, sizeof wl1, "Fan %s", ws->v);
    snprintf(sl2, sizeof sl2, "%d°  " LV_SYMBOL_BULLET "  %d W", doc.gpus[1].temp, doc.gpus[1].power);
    snprintf(nl2, sizeof nl2, "-- fan  " LV_SYMBOL_BULLET "  %d proc", doc.gpus[2].procs); // 1 proc
    lv_obj_t *tab = shown_tab(tv), *c[6];
    for (int i = 0; i < 6; i++) {
        c[i] = lv_obj_get_child(tab, i);
    }
    if (!find_class(c[0], &lv_chart_class) || !find_class(c[0], &lv_arc_class) || !find(c[0], wl1, false) ||
        !find_class(c[1], &lv_bar_class) || !find(c[1], "Fan 0%", false) || !find(c[1], sl2, false) ||
        !find(c[2], "Fan --", false) || !find(c[2], nl2, false) || !find(c[4], "0%", false) || !find(c[5], "--", false)) {
        return fail("a GPU card doesn't show its fan (spinning, at 0 %, or with no reading)");
    }
    if (!cards_fit(tv) || !gauges_clear(tv) || !gauges_round(tv)) {
        return fail("a GPU card with a fan slot doesn't fit its contents");
    }
    // update() and values() each redraw the fan from what they keep: a new panel document leaves it; the agent
    // offline reads "--", and back online the fan returns without a new cards document.
    doc.gpus[0].up = false;
    doc_seq++;
    run(600);
    if (!find(c[0], "Fan --", false) || !find(c[1], "Fan 0%", false)) {
        return fail("an offline GPU's fan shows a reading, or a panel document lost another's fan");
    }
    doc.gpus[0].up = true;
    doc_seq++;
    run(600);
    if (!find(c[0], wl1, false)) {
        return fail("a GPU's fan didn't come back with its agent");
    }
    // C2a: stale cards data greys the fan's own objects (the ring; line 1's text), and the next good poll restores them.
    card_val_t *fe = (card_val_t *)cards_find(&cards_doc, "gf-ws-graph");
    lv_obj_t *fa = find_class(c[0], &lv_arc_class), *fl = find(c[0], wl1, false);
    if (!fe || !fa || !fl) {
        return fail("the fan-gauge card lacks its ring or line 1");
    }
    fe->st = CV_STALE;
    cards_seq++;
    run(600);
    if (lv_obj_get_style_opa(fa, 0) != LV_OPA_60 || lv_obj_get_style_opa(fl, 0) != LV_OPA_60) {
        return fail("stale cards data doesn't grey the fan's ring and line 1");
    }
    load_cards("cards.json");
    run(600);
    if (lv_obj_get_style_opa(fa, 0) != LV_OPA_COVER || lv_obj_get_style_opa(fl, 0) != LV_OPA_COVER) {
        return fail("the fan's ring and line 1 stay grey after a good poll");
    }

    // Every other size: 1x3 gauges (one small, over the fan graph), a 1x2 fan bar (from f) under the temperature, a
    // 1x2 fan graph drawn as a bar, 1x1 and 2x2 numbers, a 2x2 fan line 2.
    ui_show_tab("GPU fan 2");
    run(600);
    shot("gpu-fan-2");
    tab = shown_tab(tv);
    lv_obj_t *bar12 = find_class(lv_obj_get_child(tab, 2), &lv_bar_class), *srv12 = lv_obj_get_child(tab, 4);
    const card_val_t *w12 = cards_find(&cards_doc, "gf-ws-1x2");
    if (!bar12 || !w12 || lv_bar_get_value(bar12) != (int)(w12->f * 100 + 0.5f) ||
        !find_class(srv12, &lv_bar_class) || find_class(srv12, &lv_chart_class) ||
        !find(lv_obj_get_child(tab, 3), "Fan --", false)) {
        return fail("a 1x2 GPU card's fan bar isn't its fraction, or its fan graph isn't a bar");
    }
    if (!cards_fit(tv) || !gauges_clear(tv) || !gauges_round(tv)) {
        return fail("a smaller GPU card with a fan slot doesn't fit its contents");
    }
    // A small value change across 3 o'clock, where the ellipse lies inside the patch LVGL redraws for a round arc:
    // only a whole redraw of the gauge leaves no marks.
    fan_entries("80%", 0.80f, false);
    run(600);
    fan_entries("86%", 0.86f, false);
    run(600);
    if (!redraw_clean()) {
        return fail("a gauge's small value change left pixels a full redraw doesn't draw");
    }
    // The widest gauge number: every fan at 100 %.
    fan_entries("100%", 1.0f, false);
    run(600);
    shot("gpu-fan-full");
    if (!redraw_clean()) { // the fans' gauges just changed value
        return fail("a gauge's value change left pixels a full redraw doesn't draw");
    }
    if (!find(lv_obj_get_child(tab, 1), "100%", false) || !cards_fit(tv) || !gauges_clear(tv) || !gauges_round(tv)) {
        return fail("a fan gauge at 100 % doesn't fit");
    }
    ui_show_tab("GPU fan");
    run(600);
    if (!cards_fit(tv) || !gauges_clear(tv) || !gauges_round(tv)) {
        return fail("a 2x3 fan gauge at 100 % doesn't fit");
    }
    // An old agent: no fan anywhere ("--"), no fan history.
    load_cards("cards.json");
    fan_entries("--", -1, true);
    run(600);
    shot("gpu-fan-old-agent");
    if (!find(c[0], "Fan --", false) || !find(c[0], "--", false) || !find(c[1], "Fan --", false) ||
        !find(c[4], "--", false) || !cards_fit(tv) || !gauges_clear(tv) || !gauges_round(tv)) {
        return fail("a GPU card from an old agent doesn't read \"Fan --\"");
    }
    return 0;
}

// The radar card's red takeover frame (a 4 px WX_RED border), hidden or not, or NULL.
static lv_obj_t *find_frame(lv_obj_t *o)
{
    if (lv_obj_get_style_border_width(o, 0) == 4 && lv_color_eq(lv_obj_get_style_border_color(o, 0), lv_color_hex(WX_RED))) {
        return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *f = find_frame(lv_obj_get_child(o, (int32_t)i));
        if (f) {
            return f;
        }
    }
    return NULL;
}

static uint32_t tab_index(const char *name)
{
    int i = 0;
    while (i < lay_doc.ntabs && strcmp(lay_doc.tabs[i].name, name)) {
        i++;
    }
    return (uint32_t)i;
}

// takeover-no-radar: a Tornado Warning with no radar card in the layout. The notice still shows over the
// tab that's up, its words open the alert sheet, and its OK acknowledges it; there's no radar tab to jump
// to. Then an escalation, and a layout with a radar card while that notice is up: the notice survives the
// rebuild, the panel jumps to the radar's tab without waiting for a new document, the new card has its red
// frame, and a rebuild that moves the radar card to a tab of another name jumps again. After OK neither the
// radar card moving back, nor it going and coming back, nor a document moves the tab (R6).
static int no_radar(void)
{
    lv_obj_t *tv = find_class(lv_screen_active(), &lv_tabview_class);
    tap("OK"); // the newest note's pop-up
    ui_show_tab("Planka");
    run(600);
    uint32_t tab = lv_tabview_get_tab_active(tv);
    load_weather("warning.json");
    run(600);
    if (!find(lv_layer_top(), "National Weather Service", true)) {
        return fail("no takeover notice without a radar card");
    }
    if (lv_tabview_get_tab_active(tv) != tab) {
        return fail("the takeover changed the tab with no radar card");
    }
    shot("takeover-no-radar");
    tap_at("Tornado Warning for your area", true);
    if (!find(lv_layer_top(), "Weather alerts", true)) {
        return fail("the notice's words didn't open the alert sheet without a radar card");
    }
    tap("Close");
    tap("OK");
    load_weather("warning.json"); // a later document doesn't bring it back
    run(500);
    if (find(lv_layer_top(), "National Weather Service", true) || lv_tabview_get_tab_active(tv) != tab) {
        return fail("OK didn't clear the notice without a radar card, or the tab changed");
    }

    wx.alerts[0].lvl = 1; // tornado observed
    wx_seq++;
    run(500);
    if (!find(lv_layer_top(), "National Weather Service", true) || lv_tabview_get_tab_active(tv) != tab) {
        return fail("the escalation didn't show the notice without a radar card, or the tab changed");
    }
    load_layout("default.json"); // a radar card arrives, and no new weather document: the jump comes anyway
    run(1000);
    if (!find(lv_layer_top(), "National Weather Service", true)) {
        return fail("a layout change took the takeover notice down");
    }
    if (lv_tabview_get_tab_active(tv) != tab_index("Weather")) {
        return fail("the takeover didn't jump to the new radar card's tab");
    }
    lv_obj_t *red = find_frame(lv_screen_active());
    if (!red || lv_obj_is_hidden(red)) {
        return fail("the new radar card has no red frame during the takeover");
    }
    shot("takeover-jump");
    load_layout("radar-moved.json"); // the radar card moves to a "Radar" tab: the rebuild falls back to tab 0,
    run(1000);                       // and the unacknowledged notice follows the card there
    if (lv_tabview_get_tab_active(tv) != tab_index("Radar")) {
        return fail("the takeover didn't follow the radar card to its renamed tab");
    }
    tap("OK");
    ui_show_tab("Planka");
    run(600);
    load_layout("default.json"); // after OK the radar card moves back to "Weather": the tab stays
    run(600);
    if (lv_tabview_get_tab_active(tv) != tab_index("Planka")) {
        return fail("after OK, a moved radar card pulled the tab to it");
    }
    load_layout("noradar.json"); // ...and it goes and comes back, and a document arrives: the tab stays (R6)
    run(600);
    load_layout("default.json");
    run(600);
    wx_seq++;
    run(500);
    if (lv_tabview_get_tab_active(tv) != tab_index("Planka")) {
        return fail("after OK, the takeover pulled the tab back to the radar");
    }
    return 0;
}

// Every object of class cls under o (depth first, hidden ones too) into out, at most n; returns how many.
static int all_of(lv_obj_t *o, const lv_obj_class_t *cls, lv_obj_t **out, int n)
{
    int k = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(o) && k < n; i++) {
        lv_obj_t *c = lv_obj_get_child(o, (int32_t)i);
        if (lv_obj_check_type(c, cls)) {
            out[k++] = c;
        }
        k += all_of(c, cls, out + k, n - k);
    }
    return k;
}

// In physical pixels: the panel's are PANEL_ASPECT wider than tall (the sim's are square, so the clock looks tall).
static double from_dial_centre(double x, double y) { return hypot((x - 240) * PANEL_ASPECT, y - 240); }

// The physical radius on which the pixels along the ray at deg (clockwise from up), r0..r1 from the dial's centre,
// centre: each weighted by its gold (R - B) or by how much brighter it is than the dial's #040814.
static double ray_centre(double deg, double r0, double r1, bool gold)
{
    double sum = 0, wsum = 0, a = deg * M_PI / 180;
    for (double r = r0; r <= r1; r += 0.25) {
        int x = 240 + (int)lround(r * sin(a) / PANEL_ASPECT), y = 240 - (int)lround(r * cos(a));
        uint32_t p = fb[y * W + x];
        int R = p >> 16 & 0xff, G = p >> 8 & 0xff, B = p & 0xff, w = gold ? R - B : R + G + B - (4 + 8 + 20);
        if (w > 0) {
            sum += w * from_dial_centre(x, y);
            wsum += w;
        }
    }
    return wsum ? sum / wsum : 0;
}

// Every shown label of the clock's column (from x 480) is one line inside x 500..770; uncut: and not cut with "...".
static bool column_fits(lv_obj_t *view, bool uncut)
{
    lv_obj_t *o[96];
    int n = all_of(view, &lv_label_class, o, 96);
    for (int i = 0; i < n; i++) {
        lv_area_t a;
        lv_obj_get_coords(o[i], &a);
        if (!lv_obj_is_visible(o[i]) || a.x1 < 480) {
            continue;
        }
        const char *t = lv_label_get_text(o[i]);
        const lv_font_t *f = lv_obj_get_style_text_font(o[i], 0);
        lv_point_t sz;
        lv_text_get_size(&sz, t, f, lv_obj_get_style_text_letter_space(o[i], 0), 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        if (a.x1 < 500 || a.x2 > 770 || lv_obj_get_height(o[i]) > lv_font_get_line_height(f) ||
            (uncut && (strstr(t, "...") || sz.x > lv_obj_get_content_width(o[i])))) {
            fprintf(stderr, "sim: the clock's \"%s\" is at %d,%d-%d,%d, %d px of text\n", t, (int)a.x1, (int)a.y1,
                    (int)a.x2, (int)a.y2, (int)sz.x);
            return false;
        }
    }
    return true;
}

// The clock's shown overhead lines: how many of astro_doc's names they hold in all (a name twice counts twice), on
// how many lines, and the "+N" after them (0: none).
static int overhead_shown(lv_obj_t *view, int *lines, int *more)
{
    lv_obj_t *o[96];
    int n = all_of(view, &lv_label_class, o, 96), names = 0;
    *lines = *more = 0;
    for (int i = 0; i < n; i++) {
        const char *t = lv_label_get_text(o[i]), *plus = strstr(t, "  +");
        int k = 0;
        for (int j = 0; lv_obj_is_visible(o[i]) && j < astro_doc.nover; j++) {
            k += strstr(t, astro_doc.over[j]) != NULL;
        }
        *lines += k > 0;
        names += k;
        *more = plus && k ? atoi(plus + 3) : *more;
    }
    return names;
}

static bool covered(bool hidden);

// The clock shows astro_doc: its phase, "% lit", sunrise and heading, every overhead name on at most 4 lines or in
// the "+N", and its column fits, uncut.
static bool shows_doc(lv_obj_t *view)
{
    char lit[16];
    int lines, more;
    snprintf(lit, sizeof lit, "%d %% lit", (int)lroundf(astro_doc.illum * 100));
    return column_fits(view, true) && find(view, astro_doc.phase, false) && find(view, lit, false) &&
           find(view, astro_doc.rise, false) && find(view, astro_doc.label, false) &&
           overhead_shown(view, &lines, &more) + more == astro_doc.nover && lines <= 4;
}

// The astronomical clock, opened directly (the tour and the status-bar tap come later) over the demo's Greenwich sky
// at 8:45 PM, the mockup's time, then with no location, then at 12:45 PM the next day (the daytime sky), then with
// the longest text the contract allows, and stale. The sim's zone is CST: its clock is set to read Greenwich's time.
static int astro(void)
{
    lv_obj_t *view = lv_obj_get_child(lv_screen_active(), -2), *o[96];
    if (!lv_obj_is_hidden(view) || astro_view_is_open()) {
        return fail("the clock isn't the screen's last child, hidden until opened");
    }
    clock_back = -(6 * 3600 + 45 * 60); // DEMO_NOW is 2:00 PM; the night sky is drawn at DEMO_NOW + 45 min (run.sh)
    run(600);
    astro_view_open(false);
    run(600);
    shot("astro-night");
    if (lv_obj_is_hidden(view) || !astro_view_is_open() || !covered(true)) {
        return fail("the clock didn't open, or left what it covers shown");
    }
    // Round on the glass (Review Focus 1): across 12 diameters between the ticks, in physical pixels, the gold rim is
    // 379 px (r 189.5) and the day/night ring 445 (r 222.5), each to within 1 px. (Diameters, so it doesn't matter
    // which half pixel LVGL centres them on.)
    for (int k = 0; k < 12; k++) {
        double deg = 7.5 + 15 * k, rim = ray_centre(deg, 184, 195, true) + ray_centre(deg + 180, 184, 195, true),
               ring = ray_centre(deg, 219, 228, false) + ray_centre(deg + 180, 219, 228, false);
        if (fabs(rim - 379) > 1 || fabs(ring - 445) > 1) {
            fprintf(stderr, "sim: at %.1f deg the rim is %.2f across, the day/night ring %.2f\n", deg, rim, ring);
            return fail("the rim or the day/night ring isn't round on the glass");
        }
    }
    // The hands' lines (gold #e2c27a): the farthest point is the minute hand's tip, at r 176 and, at 8:45, on the left.
    double tip = 0, tx = 0, ty = 0;
    int n = all_of(view, &lv_line_class, o, 96);
    for (int i = 0; i < n; i++) {
        lv_area_t a;
        lv_obj_get_coords(o[i], &a);
        const lv_point_precise_t *p = lv_line_get_points(o[i]);
        for (uint32_t k = 0; lv_color_eq(lv_obj_get_style_line_color(o[i], 0), lv_color_hex(0xe2c27a)) &&
                             k < lv_line_get_point_count(o[i]); k++) {
            double r = from_dial_centre(a.x1 + p[k].x, a.y1 + p[k].y);
            if (r > tip) {
                tip = r, tx = a.x1 + p[k].x, ty = a.y1 + p[k].y;
            }
        }
    }
    if (tip > 176 || tip < 175 || tx > 80 || fabs(ty - 240) > 1) {
        fprintf(stderr, "sim: the minute hand's tip is at %.0f,%.0f (r %.1f)\n", tx, ty, tip);
        return fail("the minute hand's tip isn't at r 176 pointing at 45 minutes");
    }
    // The hour hand's ring (border #e2c27a) is centred at r 118.
    int rings = 0;
    n = all_of(view, &lv_obj_class, o, 96);
    for (int i = 0; i < n; i++) {
        lv_area_t a;
        lv_obj_get_coords(o[i], &a);
        double r = from_dial_centre((a.x1 + a.x2 + 1) / 2.0, (a.y1 + a.y2 + 1) / 2.0);
        if (lv_obj_get_style_border_width(o[i], 0) &&
            lv_color_eq(lv_obj_get_style_border_color(o[i], 0), lv_color_hex(0xe2c27a))) {
            rings++;
            if (fabs(r - 118) > 1) {
                fprintf(stderr, "sim: the hour hand's ring is centred at r %.1f\n", r);
                return fail("the hour hand's ring isn't centred at r 118");
            }
        }
    }
    if (!rings) {
        return fail("the clock has no hour ring");
    }
    lv_obj_t *sky = NULL;
    n = all_of(view, &lv_image_class, o, 96);
    for (int i = 0; i < n; i++) {
        sky = lv_obj_get_width(o[i]) == SKY_FIT_W ? o[i] : sky;
    }
    int lines, more;
    if (!sky || lv_obj_is_hidden(sky) || !find(view, "8:45", false) || !find(view, "OVERHEAD NOW", false) ||
        !shows_doc(view)) {
        return fail("the clock doesn't show the sky, or its column doesn't fit or show the night document");
    }

    astro_st = 404; // A3: no location, no sky; the time and date stay
    run(600);
    shot("astro-nolocation");
    if (!find(view, "Set WEATHER_LAT/LON for the sky", false) || find(view, "Sunrise", false) ||
        !find(view, "8:45", false) || !lv_obj_is_hidden(sky) || !column_fits(view, true)) {
        return fail("with no location the clock doesn't say so in place of its rows, or still shows a sky");
    }

    astro_st = 200; // the day: the sky tinted by daylight, the sun drawn, the list for tonight at 9 PM
    clock_back = -(22 * 3600 + 45 * 60);
    load_astro("day");
    run(600);
    shot("astro-day");
    if (lv_obj_is_hidden(sky) || !find(view, "12:45", false) || !find(view, "TONIGHT AT 9 PM", false) ||
        !shows_doc(view)) {
        return fail("the clock doesn't show the day sky, or its column doesn't fit or show the day document");
    }

    // Review Focus 5: a 23-byte phase, "—" times and 12 overhead names of 23 bytes: all on their lines, "+N" last.
    snprintf(astro_doc.phase, sizeof astro_doc.phase, "Waning crescent, faint.");
    snprintf(astro_doc.moonrise, sizeof astro_doc.moonrise, "\xe2\x80\x94");
    astro_doc.rise[0] = '\0';
    astro_doc.nover = ASTRO_OVER_MAX;
    for (int i = 0; i < ASTRO_OVER_MAX; i++) {
        snprintf(astro_doc.over[i], sizeof astro_doc.over[i], "Constellation name no%02d", i + 1);
    }
    astro_seq++;
    run(600);
    int names = overhead_shown(view, &lines, &more);
    if (lines > 4 || !more || names + more != ASTRO_OVER_MAX || !column_fits(view, false)) {
        fprintf(stderr, "sim: %d overhead names on %d lines, then \"+%d\"\n", names, lines, more);
        return fail("12 long overhead names don't wrap to 4 lines and \"+N\", or the column doesn't fit");
    }

    astro_age = 11 * 60 * 1000; // 10 min without a good poll: the sky greys
    run(600);
    if (lv_obj_get_style_image_opa(sky, 0) != LV_OPA_60) {
        return fail("the sky doesn't grey after 10 minutes without a good poll");
    }
    astro_age = 2000;
    run(600);
    if (lv_obj_get_style_image_opa(sky, 0) != LV_OPA_COVER) {
        return fail("the sky stays grey after a good poll");
    }

    // Ten minutes on, the hands have moved: what the partial redraws left must equal a full repaint (a shadow clipped
    // at its redraw margin leaves trails).
    static uint32_t moved[W * H];
    clock_back -= 10 * 60;
    run(600);
    lv_refr_now(NULL);
    memcpy(moved, fb, sizeof fb);
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(NULL);
    int trail = 0;
    for (int i = 0; i < W * H; i++) {
        trail += moved[i] != fb[i];
    }
    if (trail) {
        fprintf(stderr, "sim: %d pixels differ from a full repaint after the hands moved\n", trail);
        return fail("moving the hands leaves trails");
    }

    time_ok = false; // the clock isn't set: "--:--" and no hands
    run(600);
    bool hands = false;
    n = all_of(view, &lv_line_class, o, 96);
    for (int i = 0; i < n; i++) {
        hands |= lv_obj_is_visible(o[i]);
    }
    time_ok = true;
    if (hands || !find(view, "--:--", false)) {
        return fail("the clock shows hands, or no \"--:--\", before the time is set");
    }
    run(600);

    astro_view_close(true); // shows what it covered at once, fades out, then hides
    if (astro_view_is_open() || !covered(false)) {
        return fail("the clock still says it's open while it fades out, or keeps what it covered hidden");
    }
    run(500);
    if (!lv_obj_is_hidden(view) || lv_obj_get_style_opa(view, 0) != LV_OPA_COVER) {
        return fail("the clock didn't hide after fading out");
    }
    return 0;
}

// The open clock hides the screen's other children (the status bar, the tabs): LVGL would keep redrawing them under it.
static bool covered(bool hidden)
{
    lv_obj_t *scr = lv_screen_active();
    for (uint32_t i = 0; i + 2 < lv_obj_get_child_count(scr); i++) { // the last two children: the clock, the photo view
        if (lv_obj_is_hidden(lv_obj_get_child(scr, (int32_t)i)) != hidden) {
            return false;
        }
    }
    return true;
}

// At the end of the tour, on the Weather tab: the clock opened over the radar card stops its loop (nothing redraws
// under the clock), and after it closes the loop runs again.
static int clock_over_radar(void)
{
    lv_obj_t *tv = find_class(lv_screen_active(), &lv_tabview_class), *img = find_class(shown_tab(tv), &lv_image_class);
    if (!img) {
        return fail("no radar image on the tab");
    }
    astro_view_open(true);
    run(600); // past the fade-in, and the radar's next tick (it rewinds once when it stops being visible)
    if (!covered(true)) {
        return fail("the open clock left the status bar or the tabs shown");
    }
    const void *src = lv_image_get_src(img);
    run(3000);
    if (lv_image_get_src(img) != src) {
        return fail("the radar loop ran under the open clock");
    }
    astro_view_close(false);
    run(600);
    src = lv_image_get_src(img);
    for (int t = 0; t < 30 && lv_image_get_src(img) == src; t++) {
        run(100);
    }
    if (!covered(false) || lv_image_get_src(img) == src) {
        return fail("after the clock closed, the tabs aren't back or the radar loop didn't run again");
    }
    return 0;
}

// --- The idle tour, at the very end of the walk-through (its shots come last, so every frame before stays as it is) ---
#define IDLE_MS (5 * 60 * 1000) // the tour starts after this long without a touch

static uint32_t step_at; // when the tour's step on screen began (to 5 ms)

// The tour's catcher is the top layer's first child (under the notices, toasts and sheets), shown only while it runs.
static bool touring(void) { return !lv_obj_is_hidden(lv_obj_get_child(lv_layer_top(), 0)); }

static int step(lv_obj_t *tv) { return astro_view_is_open() ? -1 : (int)lv_tabview_get_tab_active(tv); } // -1: the clock

static void jump(uint32_t ms) // the clock jumps ahead: whatever falls due runs once
{
    now_ms += ms;
    run(5);
}

// 1 s short of `idle` ms after t0 (the sim's clock) there's no tour; within 1.5 s more it starts, on step `first`
// (see step()).
static bool tour_starts_idle(uint32_t t0, uint32_t idle, int first)
{
    jump(t0 + idle - 1000 - now_ms);
    if (touring() || astro_view_is_open()) {
        return false;
    }
    for (int t = 0; t < 1500 && !touring(); t += 5) {
        run(5);
    }
    step_at = now_ms;
    return touring() && step(find_class(lv_screen_active(), &lv_tabview_class)) == first;
}

static bool tour_starts_at(uint32_t t0) { return tour_starts_idle(t0, IDLE_MS, -1); }

static bool tour_starts(void) { return tour_starts_at(now_ms - lv_display_get_inactive_time(NULL)); } // the last touch

static bool popup_gone(void) // run until the pop-up goes (30 s after it came, unanswered)
{
    for (int t = 0; t < 31000 && find(lv_layer_top(), "A new note", false); t += 5) {
        run(5);
    }
    return !find(lv_layer_top(), "A new note", false);
}

// The tour moves from step `from` to `to` (see step()) ms after its last move: not 1 s before, and by 1 s after.
static bool tour_moves(lv_obj_t *tv, int from, int to, uint32_t ms)
{
    jump(step_at + ms - 1000 - now_ms);
    if (!touring() || step(tv) != from) {
        return false;
    }
    while (step(tv) == from && now_ms < step_at + ms + 1000) {
        run(5);
    }
    step_at = now_ms;
    return touring() && step(tv) == to;
}

static void tap_time(void) // the status bar's time, 8 px right of its text (its tap area is wider)
{
    lv_area_t a;
    lv_obj_get_coords(lv_obj_get_child(lv_obj_get_child(lv_screen_active(), 0), 0), &a);
    press(a.x2 + 8, (a.y1 + a.y2) / 2);
}

static void new_note(void) // a new unread note: it pops up
{
    memmove(&doc.notes[1], &doc.notes[0], sizeof doc.notes[0] * (PANEL_MAX_NOTES - 1));
    doc.notes[0] = (panel_note_t){.id = doc.notes[1].id + 1, .src = "Sim", .msg = "A new note", .lvl = "info"};
    doc.nnotes += doc.nnotes < PANEL_MAX_NOTES;
    doc_seq++;
}

static void new_warning(const char *key) // a tornado warning not seen before: the takeover
{
    snprintf(wx.alerts[0].key, sizeof wx.alerts[0].key, "%s", key);
    wx_seq++;
    run(300);
}

// The layout is Homelab, Planka, Weather; the escalated warning's notice is up.
static int tour(void)
{
    lv_obj_t *tv = find_class(lv_screen_active(), &lv_tabview_class), *view = lv_obj_get_child(lv_screen_active(), -2);
    lv_obj_t *content = lv_tabview_get_content(tv), *nas;
    lv_area_t a;
    tap("OK");
    tap("Planka");     // the tab before the tour
    load_astro("day"); // the panel reads 2 PM: the day sky
    if (!tour_starts()) {
        return fail("5 min without a touch didn't start the tour on the clock, or it started sooner");
    }
    run(400); // a lap, shot once each step has faded or slid in (and once mid-slide)
    shot("tour-clock");
    bool lap = tour_moves(tv, -1, 0, 60000);
    run(400);
    shot("tour-homelab");
    lap = lap && tour_moves(tv, 0, 1, 20000);
    run(100);
    shot("tour-slide");
    run(500);
    shot("tour-planka");
    lap = lap && tour_moves(tv, 1, 2, 20000);
    run(600);
    shot("tour-weather");
    if (!lap || !tour_moves(tv, 2, -1, 20000)) {
        return fail("the tour didn't show the clock 60 s, then each tab 20 s in order, then the clock again");
    }
    run(600); // the clock, over Weather
    press(400, 240);
    if (touring() || astro_view_is_open() || !lv_obj_is_hidden(view) || !covered(false) || ui_sheet_is_open() ||
        lv_tabview_get_tab_active(tv) != 1) {
        return fail("a tap on the tour's clock didn't only stop the tour and go back to the tab from before it");
    }

    // A tap on a card mid-tour only stops the tour, on that tab; the next tap works as always. (From Planka the clock
    // gives way to Homelab at once, under its fade: no slide across the tabs.)
    if (!tour_starts() || !tour_moves(tv, -1, 0, 60000)) {
        return fail("the tour didn't start again 5 min after the last touch");
    }
    if (lv_obj_get_scroll_x(content) != 0) {
        return fail("the clock's step to the first tab slid across the tabs");
    }
    run(1000);
    tap("NAS ALERTS");
    if (touring() || ui_sheet_is_open() || lv_tabview_get_tab_active(tv) != 0) {
        return fail("a tap on a card during the tour pressed it, or didn't stop the tour on its tab");
    }
    tap("NAS ALERTS");
    if (!ui_sheet_is_open()) {
        return fail("after the tour, a tap on a card doesn't open its sheet");
    }
    tap("Close");

    // Review Focus 4: a tap mid-slide (on the NAS card sliding away) and mid-fade are swallowed too.
    if (!tour_starts() || !tour_moves(tv, -1, 0, 60000) || !tour_moves(tv, 0, 1, 20000)) {
        return fail("the tour didn't start again, or didn't slide from Homelab to Planka");
    }
    run(50);
    nas = find(lv_screen_active(), "NAS ALERTS", false);
    int32_t x = lv_obj_get_scroll_x(content);
    if (!nas || x <= 0 || x >= W) {
        fprintf(stderr, "sim: the tabs are at x %d\n", (int)x);
        return fail("the slide from Homelab to Planka isn't under way");
    }
    lv_obj_get_coords(nas, &a);
    press((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
    if (touring() || ui_sheet_is_open() || lv_tabview_get_tab_active(tv) != 1 || lv_obj_get_scroll_x(content) != W) {
        return fail("a tap during a tab slide pressed a card, or didn't end the tour on the tab it slid to");
    }
    if (!tour_starts()) {
        return fail("the tour didn't start again");
    }
    run(100);
    lv_opa_t opa = lv_obj_get_style_opa(view, 0);
    if (opa == LV_OPA_TRANSP || opa == LV_OPA_COVER) {
        return fail("the tour's clock isn't fading in");
    }
    press(400, 240);
    if (touring() || astro_view_is_open() || !lv_obj_is_hidden(view) || ui_sheet_is_open() ||
        lv_tabview_get_tab_active(tv) != 1) {
        return fail("a tap during the clock's fade didn't only stop the tour and go back to the tab");
    }

    // The clock button: the status bar's time opens the clock, no tour takes it over, a tap closes it.
    tap_time();
    if (!astro_view_is_open() || touring()) {
        return fail("a tap on the status bar's time didn't open the clock");
    }
    jump(6 * 60 * 1000);
    if (!astro_view_is_open() || touring()) {
        return fail("the tour took over the clock opened by hand");
    }
    press(400, 240);
    if (astro_view_is_open() || !lv_obj_is_hidden(view) || ui_sheet_is_open()) {
        return fail("a tap on the clock opened by hand didn't close it, or pressed what's under it");
    }

    // No tour under a sheet or a pop-up, and the 5 min count only from when it goes (answered or not); a pop-up mid-tour
    // stops it.
    tap_at(LV_SYMBOL_BELL, true);
    jump(6 * 60 * 1000);
    if (touring() || astro_view_is_open()) {
        return fail("the tour started under an open sheet");
    }
    tap("Close");
    jump(IDLE_MS - 10000 - lv_display_get_inactive_time(NULL));
    new_note();
    run(600);
    if (!find(lv_layer_top(), "A new note", false)) {
        return fail("the new note didn't pop up");
    }
    jump(20000);
    if (touring() || astro_view_is_open()) {
        return fail("the tour started under a notification pop-up");
    }
    if (!popup_gone() || !tour_starts_at(now_ms)) {
        return fail("the tour didn't wait 5 min after an unanswered pop-up went");
    }
    new_note();
    run(600);
    if (touring() || astro_view_is_open() || !find(lv_layer_top(), "A new note", false)) {
        return fail("a notification pop-up didn't pause the tour");
    }
    if (!popup_gone() || !tour_starts_at(now_ms)) {
        return fail("the tour didn't wait 5 min after a pop-up that paused it went unanswered");
    }
    new_note();
    run(600);
    tap("OK");
    if (!tour_starts()) {
        return fail("the tour didn't wait 5 min after the pop-up was answered");
    }

    // Review Focus 1: a takeover mid-tour shows its notice, closes the clock, stops the tour and jumps to the radar;
    // no tour while the notice is up, and none until 5 min after its OK. Then the same over the clock opened by hand,
    // and a warning that ends without an OK. The bar and the tabs are back after each.
    run(600); // the clock fully open: the bar and the tabs hidden under it
    new_warning("tour-1");
    if (!find(lv_layer_top(), "National Weather Service", true) || touring() || astro_view_is_open() ||
        !lv_obj_is_hidden(view) || !covered(false) || lv_tabview_get_tab_active(tv) != tab_index("Weather")) {
        return fail("a takeover during the tour didn't show its notice, close the clock, stop the tour and jump");
    }
    clock_back += 3600; // for the shot only: the tour's waits have run the clock an hour, past the demo warning's end
    run(1200);
    shot("tour-takeover");
    clock_back -= 3600;
    jump(6 * 60 * 1000);
    if (touring() || astro_view_is_open()) {
        return fail("the tour started under the takeover notice");
    }
    tap("OK");
    if (!tour_starts()) {
        return fail("the tour didn't wait 5 min after the takeover notice's OK");
    }
    press(400, 240);
    tap_time();
    new_warning("tour-2");
    if (!find(lv_layer_top(), "National Weather Service", true) || astro_view_is_open() || !lv_obj_is_hidden(view) ||
        !covered(false)) {
        return fail("a takeover didn't close the clock opened by hand");
    }
    jump(6 * 60 * 1000);
    wx.nalerts = 0; // the warning ends without an OK: the notice goes, and only then do the 5 min start
    wx_seq++;
    for (int t = 0; t < 1000 && find(lv_layer_top(), "National Weather Service", true); t += 5) {
        run(5);
    }
    if (find(lv_layer_top(), "National Weather Service", true) || !tour_starts_at(now_ms)) {
        return fail("the tour didn't wait 5 min after the takeover notice went unanswered");
    }

    // A layout change mid-tour stops it, and the 5 min start again.
    load_layout("noradar.json");
    run(1000);
    if (touring() || astro_view_is_open()) {
        return fail("a layout change didn't stop the tour, or it started again at once");
    }
    load_layout("default.json");
    run(1000);

    // The layout's tour block (poked into the served document: Homelab, Planka, Weather).
    typedef struct { uint32_t idle, clock, tab; bool on, clk; uint8_t skip; } tour_cfg_t;
#define POKE(...) do { tour_cfg_t c_ = __VA_ARGS__;         lay_doc.tour_idle_ms = c_.idle; lay_doc.tour_clock_ms = c_.clock; lay_doc.tour_tab_ms = c_.tab;         lay_doc.tour_on = c_.on; lay_doc.tour_clock = c_.clk; lay_doc.tour_skip = c_.skip;         lay_seq++; run(1000); tv = find_class(lv_screen_active(), &lv_tabview_class); } while (0)
#define SHOW(i) do { lv_tabview_set_active(tv, (i), LV_ANIM_OFF); run(600); } while (0)
    // Clock off, Planka skipped, idle 60 s, 5 s a tab: from Weather it starts on Homelab, then Weather, then wraps
    // to Homelab over the switched-off clock; a tap on a card only stops it, on the tab it shows.
    POKE((tour_cfg_t){60000, 60000, 5000, true, false, 0x02});
    SHOW(2);
    if (!tour_starts_idle(now_ms - lv_display_get_inactive_time(NULL), 60000, 0) || astro_view_is_open()) {
        return fail("the layout's idle time didn't start the tour on its first wanted tab, or the clock was open");
    }
    if (!tour_moves(tv, 0, 2, 5000) || !tour_moves(tv, 2, 0, 5000)) {
        return fail("the layout's tab time, skipped tab or switched-off clock weren't honoured");
    }
    run(600);
    tap("NAS ALERTS");
    if (touring() || ui_sheet_is_open() || astro_view_is_open() || lv_tabview_get_tab_active(tv) != 0) {
        return fail("a tap during a clock-less tour pressed a card, or didn't stop it on the tab showing");
    }
    // Clock on, every tab skipped: only the clock, and it stays on past its time; a tap returns to the tab before.
    POKE((tour_cfg_t){60000, 10000, 5000, true, true, 0x07});
    SHOW(1);
    if (!tour_starts_idle(now_ms - lv_display_get_inactive_time(NULL), 60000, -1)) {
        return fail("a clock-only tour didn't start on the clock");
    }
    jump(20000);
    if (!touring() || !astro_view_is_open()) {
        return fail("a clock-only tour left the clock");
    }
    press(400, 240);
    if (touring() || astro_view_is_open() || lv_tabview_get_tab_active(tv) != 1) {
        return fail("a tap on a clock-only tour didn't go back to the tab from before it");
    }
    // Nothing to show, and the tour switched off: no tour well past the idle time.
    tour_cfg_t none[2] = {{60000, 10000, 5000, true, false, 0x07}, {60000, 10000, 5000, false, true, 0}};
    for (int i = 0; i < 2; i++) {
        POKE(none[i]);
        SHOW(1);
        jump(70000);
        run(1000);
        if (touring() || astro_view_is_open()) {
            return fail("a tour with no steps, or a switched-off one, started");
        }
    }
    // Clock off and the only step is the tab on screen: no tour, so no touch is swallowed.
    POKE((tour_cfg_t){60000, 10000, 5000, true, false, 0x06});
    SHOW(0);
    jump(70000);
    run(1000);
    if (touring()) {
        return fail("a tour whose only step is the tab already showing started");
    }
    tap("NAS ALERTS");
    if (!ui_sheet_is_open()) {
        return fail("a tap after a no-change tour was swallowed");
    }
    tap("Close");
    load_layout("default.json");
    run(1000);
    return 0;
}

// Loop states, at the very end (no shots). With a takeover active the radar loops past 3 loops and never dims; the clock
// is 15+ min past the newest frame by now, so the chip is amber; once the warning ends the conditions come back within a
// cycle and the red frame goes.
static int loop_states(void)
{
    lv_display_trigger_activity(NULL); // no idle tour during these ~52 s
    load_weather("warning.json");
    ui_show_tab("Weather");
    run(1500); // past any fade back to the radar
    if (time(NULL) - wx.frames[wx.nframes - 1] <= 900) {
        return fail("loop states: the walk should end 15+ min after the newest frame");
    }
    for (int t = 0; t < 30000; t += 100) {
        run(100);
        if (find(lv_screen_active(), "Humidity", true)) {
            return fail("the radar dimmed to the conditions during a takeover");
        }
    }
    lv_obj_t *chip = find(lv_screen_active(), "\xe2\x88\x92", true); // "−N min · 2:30 PM"
    if (!chip || !lv_color_eq(lv_obj_get_style_text_color(chip, 0), lv_color_hex(WX_AMBER))) {
        return fail("radar 15+ min old didn't turn the time chip amber");
    }
    load_weather("weather.json"); // the warning is over
    for (int t = 0; t < 20000 && !find(lv_screen_active(), "Humidity", true); t += 100) {
        run(100);
    }
    lv_obj_t *red = find_frame(lv_screen_active());
    if (!find(lv_screen_active(), "Humidity", true) || !red || !lv_obj_is_hidden(red)) {
        return fail("after the warning ended, the conditions didn't come back or the red frame stayed");
    }
    return 0;
}

// The takeover notice, the parent of the parent of its "National Weather Service" label, or NULL.
static lv_obj_t *takeover_notice(void)
{
    lv_obj_t *l = find(lv_layer_top(), "National Weather Service", true);
    return l ? lv_obj_get_parent(lv_obj_get_parent(l)) : NULL;
}

static bool overlap(const lv_area_t *a, const lv_area_t *b)
{
    return a->x1 <= b->x2 && b->x1 <= a->x2 && a->y1 <= b->y2 && b->y1 <= a->y2;
}

// Review Focus 4 (no shots): a toast and a notification pop-up that come up after the takeover notice stay behind it,
// and the toast stays readable, above it.
static int notice_on_top(void)
{
    lv_display_trigger_activity(lv_display_get_default()); // no idle tour
    load_weather("warning.json");
    new_warning("sim-top");
    ui_toast("Sim toast", COL_OK);
    // ui.c makes its toast once ("Marked done", long before): put it in front, as a toast made for the first time
    // now would be, then show one again.
    lv_obj_t *toast = find(lv_layer_top(), "Sim toast", false);
    if (toast) {
        lv_obj_move_foreground(toast);
    }
    ui_toast("Sim toast", COL_OK);
    lv_obj_t *n = takeover_notice();
    if (!n || !toast) {
        return fail("no takeover notice or toast");
    }
    if (lv_obj_get_index(n) < lv_obj_get_index(toast)) { // now, before the pop-up's own raise
        return fail("a toast came up over the takeover notice");
    }
    new_note();
    run(600);
    lv_obj_t *pop = find(lv_layer_top(), "A new note", false);
    if (!pop) {
        return fail("no pop-up over the takeover");
    }
    pop = lv_obj_get_parent(lv_obj_get_parent(pop));
    int32_t at = lv_obj_get_index(n);
    if (at < lv_obj_get_index(toast) || at < lv_obj_get_index(pop)) {
        return fail("a toast or pop-up came up over the takeover notice");
    }
    lv_area_t na, ta, pa;
    lv_obj_get_coords(n, &na);
    lv_obj_get_coords(toast, &ta);
    lv_obj_get_coords(pop, &pa);
    if (overlap(&ta, &na) || overlap(&ta, &pa) || ta.x1 < 0 || ta.y1 < 0 || ta.x2 >= W || ta.y2 >= H) {
        fprintf(stderr, "sim: the toast is at %d,%d-%d,%d, the notice %d,%d-%d,%d\n", (int)ta.x1, (int)ta.y1, (int)ta.x2,
                (int)ta.y2, (int)na.x1, (int)na.y1, (int)na.x2, (int)na.y2);
        return fail("a toast under the takeover notice can't be read");
    }
    return 0;
}

// Review Focus 5 (no shots): four alerts' chips share one row, the text box keeps its height, and the 4th chip, opened
// off the row's edge, scrolls into view.
static int sheet_four(void)
{
    lv_display_trigger_activity(lv_display_get_default()); // no idle tour
    wx.alerts[3] = wx.alerts[2];
    snprintf(wx.alerts[3].event, sizeof wx.alerts[3].event, "Flood Advisory");
    wx.nalerts = 4;
    wx_seq++;
    run(300);
    takeover_open_sheet(3);
    run(300); // its text arrives
    lv_obj_t *title = find(lv_layer_top(), "Weather alerts", true);
    lv_obj_t *box = title ? lv_obj_get_parent(title) : NULL;
    lv_obj_t *row = box ? lv_obj_get_child(box, 1) : NULL, *page = box ? lv_obj_get_child(box, 2) : NULL;
    if (!row || lv_obj_get_child_count(row) != 4) {
        return fail("the alert sheet with four alerts has no row of four chips");
    }
    lv_area_t b, a, first;
    lv_obj_get_coords(box, &b);
    lv_obj_get_coords(lv_obj_get_child(row, 0), &first);
    for (int i = 1; i < 4; i++) {
        lv_obj_get_coords(lv_obj_get_child(row, i), &a);
        if (a.y1 != first.y1) {
            return fail("the four alerts' chips aren't on one row");
        }
    }
    if (lv_obj_get_height(page) < 230) {
        fprintf(stderr, "sim: the alert sheet's text box is %d px tall\n", (int)lv_obj_get_height(page));
        return fail("four alerts' chips squeezed the alert sheet's text box");
    }
    lv_obj_t *chip = lv_obj_get_child(lv_obj_get_child(row, 3), 0);
    if (a.x1 < b.x1 || a.x2 > b.x2 || a.y1 < b.y1 || a.y2 > b.y2 || lv_obj_get_style_border_opa(chip, 0) != LV_OPA_COVER) {
        fprintf(stderr, "sim: chip 4's tap area is %d,%d-%d,%d, the sheet %d,%d-%d,%d\n", (int)a.x1, (int)a.y1, (int)a.x2,
                (int)a.y2, (int)b.x1, (int)b.y1, (int)b.x2, (int)b.y2);
        return fail("the 4th alert's chip, opened, isn't selected in view");
    }
    ui_sheet_close();
    run(100);
    return 0;
}

// The advisory badge's ⚠ is sized to its 12 px text: a 12 px symbol, 13 px of ink over 9 px capitals, so at most 4 px
// taller, as the warning badge's 16 px ⚠ is over its capitals. (The 16 px one it had is 16 px: 7 taller.)
static int badge_symbol(void)
{
    lv_display_trigger_activity(lv_display_get_default()); // no idle tour
    load_weather("weather.json");
    wx.alerts[0] = wx.alerts[1]; // the advisory
    wx.nalerts = 1;
    wx_seq++;
    run(300);
    tap("OK"); // notice_on_top()'s pop-up would cover the badge (the takeover notice has gone)
    lv_obj_t *l = find(lv_screen_active(), LV_SYMBOL_WARNING " WIND ADVISORY", true);
    if (!l) {
        return fail("no advisory badge");
    }
    lv_refr_now(NULL);
    lv_area_t a, bb; // the label's columns, the whole badge's rows (a glyph may poke out of its line)
    lv_obj_get_coords(l, &a);
    lv_obj_get_coords(lv_obj_get_parent(l), &bb);
    int top[2] = {H, H}, bot[2] = {-1, -1}, part = -1; // [0] the symbol's ink, [1] the text's
    for (int x = a.x1; x <= a.x2; x++) {
        bool ink = false;
        for (int y = bb.y1; y <= bb.y2; y++) {
            uint32_t p = fb[y * W + x];
            int d = 0;
            for (int s = 0; s < 24; s += 8) {
                d += abs((int)(p >> s & 0xff) - (int)(WX_ADVISORY >> s & 0xff));
            }
            if (d > 64) {
                part = part < 0 ? 0 : part;
                top[part] = LV_MIN(top[part], y);
                bot[part] = LV_MAX(bot[part], y);
                ink = true;
            }
        }
        part = !ink && part == 0 ? 1 : part; // the first empty column ends the symbol
    }
    if (bot[0] < 0 || bot[1] < 0 || bot[0] - top[0] > bot[1] - top[1] + 4) {
        fprintf(stderr, "sim: the badge's symbol is %d px tall, its text %d\n", bot[0] - top[0] + 1, bot[1] - top[1] + 1);
        return fail("the advisory badge's \xe2\x9a\xa0 is bigger than its text");
    }
    return 0;
}

// The first visible round object under `o` filled with rgb (a light's dot, a colour swatch), or NULL.
static lv_obj_t *find_round(lv_obj_t *o, uint32_t rgb)
{
    if (lv_obj_is_visible(o) && lv_obj_get_style_radius(o, 0) == LV_RADIUS_CIRCLE &&
        lv_obj_get_style_bg_opa(o, 0) == LV_OPA_COVER && lv_color_eq(lv_obj_get_style_bg_color(o, 0), lv_color_hex(rgb))) {
        return o;
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(o); i++) {
        lv_obj_t *f = find_round(lv_obj_get_child(o, (int32_t)i), rgb);
        if (f) {
            return f;
        }
    }
    return NULL;
}

// A light tile's brightness fill and outline: the fill (the tile's first child, behind the text, faint) is `pct` % of
// the tile's height inside its border, give or take 2 px (0: hidden), the outline is the dot's colour when on and
// the plain edge when off, and each label's text still shows through (bright pixels inside it).
static bool lit(lv_obj_t *card, int pct, uint32_t rgb, const char *what)
{
    lv_refr_now(NULL);
    lv_obj_t *level = lv_obj_get_child(card, 0), *fill = lv_obj_get_child(level, 0);
    int room = lv_obj_get_height(card) - 2 * lv_obj_get_style_border_width(card, 0);
    int h = lv_obj_is_visible(level) ? lv_obj_get_height(level) : 0, want = room * pct / 100;
    lv_area_t a, b, f;
    lv_obj_get_coords(card, &a);
    lv_obj_get_coords(level, &b);
    lv_obj_get_coords(fill, &f);
    bool ok = abs(h - want) <= 2 && (pct > 0) == (h > 0) && (pct < 100 || h == room) &&
              lv_color_eq(lv_obj_get_style_border_color(card, 0), lv_color_hex(pct ? rgb : COL_EDGE)) &&
              find_round(card, pct ? rgb : COL_EDGE) != NULL;
    if (h) { // on the tile's bottom edge, inside its border, in the dot's colour, behind everything, see-through
        ok &= b.y2 == a.y2 - 2 && b.x1 == a.x1 + 2 && b.x2 == a.x2 - 2 && f.y2 == b.y2 && lv_obj_get_height(fill) == room &&
              lv_color_eq(lv_obj_get_style_bg_color(fill, 0), lv_color_hex(rgb)) && lv_obj_get_style_bg_opa(fill, 0) <= LV_OPA_40;
    }
    for (uint32_t i = 1; ok && i < lv_obj_get_child_count(card); i++) { // the head row's labels, and the 2x2's value
        lv_obj_t *o = lv_obj_get_child(card, (int32_t)i);
        for (uint32_t k = 0; ok && k <= lv_obj_get_child_count(o); k++) {
            lv_obj_t *l = k ? lv_obj_get_child(o, (int32_t)k - 1) : o;
            if (!lv_obj_check_type(l, &lv_label_class) || !lv_label_get_text(l)[0]) {
                continue;
            }
            lv_obj_get_coords(l, &b);
            bool ink = false;
            for (int y = b.y1; y <= b.y2; y++) {
                for (int x = b.x1; x <= b.x2; x++) {
                    uint32_t px = fb[y * W + x];
                    ink |= (px >> 16 & 0xff) > 120 && (px >> 8 & 0xff) > 120 && (px & 0xff) > 120;
                }
            }
            ok &= ink;
        }
    }
    if (!ok) {
        fprintf(stderr, "sim: %s: the fill is %d px of %d (want %d %%), or its outline, colour or text is wrong\n", what, h, room, pct);
    }
    return ok;
}

// Like cards_fit(), but for the Lights tab: a light tile's fill reaches into the tile's padding on purpose.
static bool lights_fit(lv_obj_t *tv)
{
    lv_obj_t *tab = shown_tab(tv);
    for (uint32_t i = 0; i < lv_obj_get_child_count(tab); i++) {
        lv_obj_t *card = lv_obj_get_child(tab, (int32_t)i);
        lv_area_t in, a;
        lv_obj_get_content_coords(card, &in);
        for (uint32_t k = 0; k < lv_obj_get_child_count(card); k++) {
            lv_obj_t *o = lv_obj_get_child(card, (int32_t)k);
            lv_obj_get_coords(o, &a);
            if (!lv_obj_is_floating(o) && !lv_obj_is_hidden(o) &&
                (a.x1 < in.x1 || a.y1 < in.y1 || a.x2 > in.x2 || a.y2 > in.y2 || poking_out(o, &in))) {
                return false;
            }
        }
    }
    return true;
}

// --buttons: the Deck demo tab (buttons-demo.json): the button cards at each size against a pretend PC.
static int buttons(void)
{
    lv_obj_t *tv = find_class(lv_screen_active(), &lv_tabview_class), *top = lv_layer_top();
    tap("OK"); // the newest note's pop-up
    shot("buttons");
    lv_obj_t *play = card_with(tv, "Play"), *mic = card_with(tv, "Mic"), *obs = card_with(tv, "OBS"),
             *dl = card_with(tv, "Downloads"), *gone = card_with(tv, "Gone"), *next = card_with(tv, "Next");
    if (!play || !mic || !obs || !dl || !gone || !next) {
        return fail("a button card of the demo is missing");
    }
    if (!find(mic, "live", false) || !find(mic, LV_SYMBOL_MUTE, false) || !find(obs, LV_SYMBOL_VIDEO, false) ||
        !find(dl, LV_SYMBOL_DIRECTORY, false) || !find(next, LV_SYMBOL_NEXT, false) || !find(play, LV_SYMBOL_PLAY, false)) {
        return fail("the buttons don't show the demo's icons and states");
    }
    if (lv_obj_get_style_border_color(play, 0).blue != 0xff || lv_obj_get_style_border_color(mic, 0).blue == 0xff) {
        return fail("Play (on) isn't lit, or Mic (off) is");
    }
    if (lv_obj_get_style_opa(gone, 0) == LV_OPA_COVER || lv_obj_get_style_opa(mic, 0) != LV_OPA_COVER) {
        return fail("a button whose action the PC doesn't have isn't dim (or a good one is)");
    }
    touch_obj(mic, 100); // a button with a state: it flips, and says nothing
    run(1000);
    if (!find(mic, "muted", false) || lv_obj_get_style_border_color(mic, 0).blue != 0xff || find(top, "Mic", false)) {
        return fail("a press on Mic didn't mute it and light the tile (or it toasted)");
    }
    shot("buttons-muted");
    touch_obj(dl, 100); // one without: it says it ran
    run(600);
    if (!find(top, "Downloads", false)) {
        return fail("a press on Downloads didn't toast its title");
    }
    touch_obj(gone, 100); // not there: says why, asks nothing of the aggregator
    run(100);
    if (!find(top, "no such action", false) || nacts) {
        return fail("a press on a button without its action didn't say so, or sent a request");
    }
    run(3000);
    act_status = 504; // the PC took the press and never answered
    touch_obj(obs, 100);
    run(600);
    if (!find(top, "The PC didn't answer", false)) {
        return fail("a press the PC never answered didn't say so");
    }
    touch_obj(mic, 600); // a long press is not a press
    run(600);
    if (!find(mic, "muted", false)) {
        return fail("a long press on a button ran it");
    }
    return 0;
}

// A quick tap on what's labelled `text` on the top layer (80 ms down, 80 ms up): several fit inside the step
// buttons' wait.
static void quick_tap(const char *text)
{
    lv_obj_t *o = find(lv_layer_top(), text, false);
    if (!o) {
        fprintf(stderr, "sim: nothing labelled \"%s\" on the top layer\n", text);
        exit(1);
    }
    lv_area_t a;
    lv_obj_get_coords(o, &a);
    finger.x = (a.x1 + a.x2) / 2;
    finger.y = (a.y1 + a.y2) / 2;
    finger.down = true;
    run(80);
    finger.down = false;
    run(80);
}

// The light sheet's layout: every part inside the box, which doesn't scroll; the slider upright, with a touch width
// of 56 px; "+5" over "−5" right of it, each 56 px or more both ways, above the Off / On / Close row; the n
// swatches right of those in rows of three, in the table's order.
static bool sheet_laid_out(const char *title, lv_obj_t *slider, lv_obj_t **sw, int n)
{
    lv_obj_t *top = lv_layer_top(), *t = find(top, title, false), *up = find(top, "+5", false);
    lv_obj_t *down = find(top, "−5", false), *off = find(top, "Off", false), *part[16];
    if (!t || !up || !down || !off) {
        return !fail("the light sheet has no title, step buttons or Off button");
    }
    lv_obj_t *box = lv_obj_get_parent(t);
    lv_area_t b, sl, u, d, o, a, hit;
    int np = 0;
    up = lv_obj_get_parent(up), down = lv_obj_get_parent(down), off = lv_obj_get_parent(off); // the buttons, not their labels
    part[np++] = slider, part[np++] = up, part[np++] = down;
    for (int i = 0; i < n; i++) {
        part[np++] = sw[i];
    }
    lv_obj_get_coords(box, &b);
    for (int i = 0; i < np; i++) {
        lv_obj_get_coords(part[i], &a);
        if (a.x1 < b.x1 || a.y1 < b.y1 || a.x2 > b.x2 || a.y2 > b.y2) {
            fprintf(stderr, "sim: part %d of the light sheet is at %d,%d-%d,%d, its box at %d,%d-%d,%d\n", i, (int)a.x1, (int)a.y1,
                    (int)a.x2, (int)a.y2, (int)b.x1, (int)b.y1, (int)b.x2, (int)b.y2);
            return !fail("a part of the light sheet lies outside its box");
        }
    }
    lv_obj_get_coords(slider, &sl);
    lv_obj_get_coords(up, &u);
    lv_obj_get_coords(down, &d);
    lv_obj_get_coords(off, &o);
    lv_obj_get_click_area(slider, &hit);
    if (lv_obj_get_scroll_bottom(box) > 0 || lv_obj_get_scroll_right(box) > 0 || lv_area_get_height(&b) > 440) {
        return !fail("the light sheet's contents don't fit its box");
    }
    if (lv_area_get_height(&sl) <= lv_area_get_width(&sl) || lv_area_get_width(&hit) < 56) {
        return !fail("the light sheet's slider isn't upright with a 56 px touch width");
    }
    if (u.x1 <= sl.x2 || d.x1 != u.x1 || u.y2 >= d.y1 || d.y2 >= o.y1 || lv_area_get_width(&u) < 56 || lv_area_get_height(&u) < 56 ||
        lv_area_get_width(&d) < 56 || lv_area_get_height(&d) < 56) {
        fprintf(stderr, "sim: slider %d,%d-%d,%d, +5 %d,%d-%d,%d, -5 %d,%d-%d,%d, Off from y %d\n", (int)sl.x1, (int)sl.y1, (int)sl.x2,
                (int)sl.y2, (int)u.x1, (int)u.y1, (int)u.x2, (int)u.y2, (int)d.x1, (int)d.y1, (int)d.x2, (int)d.y2, (int)o.y1);
        return !fail("the step buttons aren't \"+5\" over \"-5\" right of the slider, 56 px or more, above the bottom row");
    }
    for (int i = 0; i < n; i++) {
        lv_area_t c, row, col, prev;
        lv_obj_get_coords(sw[i], &c);
        lv_obj_get_coords(sw[i - i % 3], &row); // its row's first
        lv_obj_get_coords(sw[i % 3], &col);     // its column's top
        bool ok = c.x1 > u.x2 && c.y1 == row.y1 && c.x1 == col.x1 && lv_area_get_width(&c) >= 56 && lv_area_get_height(&c) >= 56 && c.y2 < o.y1;
        if (i % 3) {
            lv_obj_get_coords(sw[i - 1], &prev);
            ok &= c.x1 > prev.x2;
        }
        if (i >= 3) {
            lv_obj_get_coords(sw[i - 3], &prev);
            ok &= c.y1 > prev.y2;
        }
        if (!ok) {
            fprintf(stderr, "sim: swatch %d is at %d,%d-%d,%d (+5 ends at x %d, Off starts at y %d)\n", i, (int)c.x1, (int)c.y1,
                    (int)c.x2, (int)c.y2, (int)u.x2, (int)o.y1);
            return !fail("the colour swatches aren't rows of three right of the step buttons, 56 px or more each way");
        }
    }
    return true;
}

// --lights: the Lights demo tab (lights-demo.json): the light and profile cards, their sheets, and that a tap (the
// controls; on/off for a switch), a hold (on/off), a swatch, the slider, the step buttons and a failed request do
// what the design says.
static int lights(void)
{
    lv_obj_t *tv = find_class(lv_screen_active(), &lv_tabview_class), *top = lv_layer_top();
    tap("OK"); // the newest note's pop-up
    shot("lights");
    lv_obj_t *desk = card_with(tv, "Desk"), *shelf = card_with(tv, "Shelf"), *fan = card_with(tv, "Fan");
    if (!desk || !shelf || !fan || !find(desk, "15%", false) || !find(shelf, "60%", false) || !find(fan, "off", false) ||
        !find_round(desk, 0xffa957) || !find_round(shelf, 0xd8b56a) || !find_round(fan, COL_EDGE)) {
        return fail("the light cards don't show the demo's states (15% soft white, 60% brass, off muted)");
    }
    const char *names[] = {"Morning", "Afternoon", "Evening", "Late night", "All off", "Desk", "Shelf", "Fan"};
    for (int i = 0; i < 8; i++) { // whole, on its tile: a cut label reads "Late ni..." or is wider than its box
        lv_obj_t *l = find(shown_tab(tv), names[i], false);
        lv_point_t sz;
        if (l) {
            lv_text_get_size(&sz, names[i], lv_obj_get_style_text_font(l, 0), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        }
        if (!l || sz.x > lv_obj_get_content_width(l)) {
            fprintf(stderr, "sim: \"%s\" is cut or missing on the Lights tab\n", names[i]);
            return 1;
        }
    }
    if (!lights_fit(tv)) {
        return fail("a card on the Lights tab spills out of its tile");
    }
    if (!lit(desk, 15, 0xffa957, "Desk at 15% soft white") || !lit(shelf, 60, 0xd8b56a, "Shelf at 60%") || !lit(fan, 0, 0, "Fan off")) {
        return 1;
    }

    touch_obj(fan, 100);
    if (!find(fan, "on", false) || !lit(fan, 100, 0xd8b56a, "Fan on")) {
        return fail("a tap on the switch's tile didn't turn it on, filled to the top");
    }
    touch_obj(fan, 100);
    if (!find(fan, "off", false) || !lit(fan, 0, 0, "Fan off again")) {
        return fail("a second tap on the switch's tile didn't turn it off and empty it");
    }
    touch_obj(fan, 600); // a hold switches too, and opens nothing: a switch has no controls
    if (ui_sheet_is_open() || !find(fan, "on", false)) {
        return fail("a hold on a switch didn't turn it on, or opened a sheet");
    }
    touch_obj(fan, 600);
    if (ui_sheet_is_open() || !find(fan, "off", false)) {
        return fail("a second hold on a switch didn't turn it off");
    }

    touch_obj(desk, 600); // a hold on a light with controls: off, then on again as it was; never the sheet
    if (ui_sheet_is_open() || !find(desk, "off", false) || !lit(desk, 0, 0, "Desk held off")) {
        return fail("a hold on the colour light didn't turn it off, or opened its sheet");
    }
    touch_obj(desk, 100); // tapped while off: the controls, the slider where the light last was, and still off
    lv_obj_t *off_slider = find_class(top, &lv_slider_class);
    if (!ui_sheet_is_open() || !off_slider || lv_slider_get_value(off_slider) != 15 || !find(top, "15%", false) || !find(desk, "off", false)) {
        return fail("an off light's sheet didn't open with the slider at the brightness it last had, or the tap switched it");
    }
    tap("Close");
    touch_obj(desk, 600);
    run(1000); // "on" at once; the 15% comes with the next cards document
    if (ui_sheet_is_open() || !find(desk, "15%", false) || !lit(desk, 15, 0xffa957, "Desk held on again")) {
        return fail("a second hold on the colour light didn't bring it back at 15%");
    }

    touch_obj(desk, 100); // a tap: the controls (slider, step buttons, all nine swatches), and the light left as it is
    lv_obj_t *slider = find_class(top, &lv_slider_class), *sw[LAMP_COLORS];
    bool swatches = true;
    for (int i = 0; i < LAMP_COLORS; i++) {
        sw[i] = find_round(top, (uint32_t)strtoul(lamp_colors[i].rgb, NULL, 16));
        swatches &= sw[i] != NULL;
    }
    if (!ui_sheet_is_open() || !slider || lv_slider_get_value(slider) != 15 || !swatches || !find(desk, "15%", false)) {
        return fail("a tap on the colour light didn't open its controls (slider at 15, nine swatches), or switched it");
    }
    if (!sheet_laid_out("Desk", slider, sw, LAMP_COLORS)) {
        return 1;
    }
    lv_area_t a, at_slider, at_up; // at_...: where the dim-only light's must be too
    lv_obj_get_coords(slider, &at_slider);
    lv_obj_get_coords(lv_obj_get_parent(find(top, "+5", false)), &at_up);
    shot("lights-sheet");
    touch_obj(find_round(top, 0x00ffff), 100); // the ninth colour
    if (!find_round(desk, 0x00ffff)) {
        return fail("a tap on the cyan swatch didn't turn the tile's dot cyan");
    }
    touch_obj(find_round(top, 0x0000ff), 100);
    if (!find_round(desk, 0x0000ff) || lv_obj_get_height(lv_obj_get_child(desk, 0)) < 14 ||
        !lv_color_eq(lv_obj_get_style_border_color(desk, 0), lv_color_hex(0x0000ff)) ||
        !lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(lv_obj_get_child(desk, 0), 0), 0), lv_color_hex(0x0000ff))) {
        return fail("a tap on the blue swatch didn't turn the tile's dot, outline and fill blue");
    }
    int posts = bri_posts, len = lv_area_get_height(&at_slider); // a drag up the slider: one request, when the finger lifts
    finger.x = (at_slider.x1 + at_slider.x2) / 2;
    finger.y = at_slider.y2 - len * 15 / 100;
    finger.down = true;
    for (int i = 0; i < 12; i++) {
        run(40);
        finger.y -= len * 5 / 100;
    }
    int mid = bri_posts;
    finger.down = false;
    run(700);
    char pct[8];
    snprintf(pct, sizeof pct, "%d%%", (int)lv_slider_get_value(slider));
    if (mid != posts || bri_posts != posts + 1 || lv_slider_get_value(slider) < 60 || !find(desk, pct, false) || !find(top, pct, false)) {
        fprintf(stderr, "sim: the slider drag sent %d requests while dragging, %d in all; slider at %d\n", mid - posts,
                bri_posts - posts, (int)lv_slider_get_value(slider));
        return fail("a drag up the slider didn't send one brightness request on release, or the tile doesn't show it");
    }

    // The step buttons go to the next multiple of 5. Quick presses go out as one request, 0.4 s after the last, and
    // the slider stays where they put it meanwhile, whatever the cards document says. Twice, half a poll apart (the
    // UI looks every 500 ms), so a look at the document falls inside one of the two waits.
    for (int k = 0; k < 2; k++) {
        int v = (int)lv_slider_get_value(slider), want = k ? LV_MAX((v - 1) / 5 * 5 - 10, 1) : LV_MIN((v / 5 + 3) * 5, 100);
        posts = bri_posts;
        for (int i = 0; i < 3; i++) {
            quick_tap(k ? "−5" : "+5");
        }
        cards_seq++; // "changed" (it still says v): the card paints from it again
        for (int t = 0; t < 280; t += 20) {
            run(20);
            if (bri_posts != posts || lv_slider_get_value(slider) != want) {
                fprintf(stderr, "sim: %d ms after three steps from %d: slider at %d (want %d), %d requests\n", t + 100, v,
                        (int)lv_slider_get_value(slider), want, bri_posts - posts);
                return fail("three quick step presses sent a request before 0.4 s, or the slider didn't stay where they put it");
            }
        }
        run(990);
        snprintf(pct, sizeof pct, "%d%%", want);
        if (bri_posts != posts + 1 || !find(desk, pct, false) || !find(top, pct, false)) {
            fprintf(stderr, "sim: three steps from %d to %d sent %d requests\n", v, want, bri_posts - posts);
            return fail("three quick step presses didn't end as one brightness request the tile shows");
        }
    }
    card_val_t *dv = (card_val_t *)cards_find(&cards_doc, "lt-desk");
    static const struct { int from; const char *button; int to; } steps[] = {
        {13, "+5", 15}, {13, "−5", 10}, {3, "−5", 1}, {1, "−5", 1}, {97, "+5", 100}, {100, "+5", 100}};
    for (int i = 0; i < 6; i++) { // from an odd value, and at the ends: nothing to do there, so no request
        lamp(dv)->bri = steps[i].from;
        lamp_show(dv);
        run(700);
        if (lv_slider_get_value(slider) != steps[i].from) {
            fprintf(stderr, "sim: the light went to %d%% (the tile shows it: %d), the sheet's slider is at %d\n", steps[i].from,
                    find(desk, steps[i].from == 13 ? "13%" : steps[i].from == 3 ? "3%" : steps[i].from == 1 ? "1%" : steps[i].from == 97 ? "97%" : "100%", false) != NULL,
                    (int)lv_slider_get_value(slider));
            return fail("the open sheet's slider didn't follow the light");
        }
        posts = bri_posts;
        tap(steps[i].button);
        run(1200); // the wait is over inside the tap's 700 ms; this is for the answer, and a look at the document after it
        if (lv_slider_get_value(slider) != steps[i].to || bri_posts != posts + (steps[i].to != steps[i].from)) {
            fprintf(stderr, "sim: %s from %d: slider at %d (want %d), %d requests\n", steps[i].button, steps[i].from,
                    (int)lv_slider_get_value(slider), steps[i].to, bri_posts - posts);
            return fail("a step button didn't go to the next multiple of 5, or sent a request with nothing to change");
        }
    }
    lamp(dv)->bri = 40; // Off right after a step: off it stays, the step is dropped
    lamp_show(dv);
    run(700);
    posts = bri_posts;
    quick_tap("+5");
    tap("Off");
    run(600);
    if (bri_posts != posts || !find(desk, "off", false)) {
        fprintf(stderr, "sim: a step and Off at once sent %d brightness requests\n", bri_posts - posts);
        return fail("Off pressed right after a step didn't leave the light off: the step went out after it");
    }
    tap("On");
    run(1000);
    if (!find(desk, "40%", false)) {
        return fail("the sheet's On after that didn't bring the light back at 40%");
    }
    lamp(dv)->bri = 68;
    lamp_show(dv);
    run(700);
    posts = bri_posts;
    quick_tap("+5");
    tap("Close"); // at once: the step still goes out, once
    if (ui_sheet_is_open()) {
        return fail("the light sheet's Close didn't close it");
    }
    run(1000);
    int slid = 70;
    snprintf(pct, sizeof pct, "%d%%", slid);
    if (bri_posts != posts + 1 || !find(desk, pct, false)) {
        fprintf(stderr, "sim: a step and Close at once sent %d brightness requests\n", bri_posts - posts);
        return fail("a step pressed just before Close was lost, or went out twice");
    }
    if (!lit(desk, slid, 0x0000ff, "Desk in blue after the steps")) {
        return 1;
    }
    shot("lights-blue");

    touch_obj(shelf, 100); // the dim-only light: the slider and step buttons where the colour light has them, no swatches
    swatches = false;
    for (int i = 0; i < LAMP_COLORS; i++) {
        swatches |= find_round(top, (uint32_t)strtoul(lamp_colors[i].rgb, NULL, 16)) != NULL;
    }
    slider = find_class(top, &lv_slider_class);
    if (!ui_sheet_is_open() || !slider || lv_slider_get_value(slider) != 60 || swatches || !find(shelf, "60%", false)) {
        return fail("the dim-only light's sheet isn't a slider at 60 without swatches, or the tap switched it");
    }
    if (!sheet_laid_out("Shelf", slider, NULL, 0)) {
        return 1;
    }
    lv_area_t at_up2;
    lv_obj_get_coords(slider, &a);
    lv_obj_get_coords(lv_obj_get_parent(find(top, "+5", false)), &at_up2);
    if (a.x1 != at_slider.x1 || at_up2.x1 != at_up.x1) {
        return fail("the dim-only light's slider and step buttons aren't where the colour light's are");
    }
    shot("lights-dim-sheet");
    tap("Off");
    if (!find(shelf, "off", false)) {
        return fail("the sheet's Off didn't turn the light off");
    }
    tap("On");
    run(1000); // "on" at once; the 60% comes with the next cards document (the UI looks every 500 ms)
    if (!find(shelf, "60%", false)) {
        return fail("the sheet's On didn't bring the light back at 60%");
    }
    tap("Close");

    dv->th = 3; // a white bulb that dims: the three whites in one row, no colours
    cards_seq++;
    run(600);
    touch_obj(desk, 100);
    slider = find_class(top, &lv_slider_class);
    for (int i = 0; i < 3; i++) {
        sw[i] = find_round(top, (uint32_t)strtoul(lamp_colors[i].rgb, NULL, 16));
    }
    if (!ui_sheet_is_open() || !slider || !sw[0] || !sw[1] || !sw[2] || find_round(top, 0xff0000) || find_round(top, 0x00ffff)) {
        return fail("a white-only light's sheet isn't a slider and the three whites");
    }
    if (!sheet_laid_out("Desk", slider, sw, 3)) {
        return 1;
    }
    tap("Close");
    dv->th = 7;
    cards_seq++;
    run(600);

    tap("Morning"); // saved in the demo data
    if (!find(top, "Morning", false)) {
        return fail("a press on a saved profile didn't toast its title");
    }
    tap("Evening");
    if (!find(top, "Hold to save the current lights as Evening", false)) {
        return fail("a press on an unsaved profile didn't say to hold it");
    }
    touch_obj(card_with(tv, "Evening"), 600);
    if (!find(top, "Save the current lights as Evening?", false)) {
        return fail("a long press on a profile didn't open its save sheet");
    }
    shot("lights-profile-save");
    tap("Save");
    if (ui_sheet_is_open() || !find(top, "Saved Evening", false)) {
        return fail("the save sheet's Save didn't toast \"Saved Evening\"");
    }
    tap("All off");
    run(1000); // a profile changes the tiles through the cards document only
    if (!find(desk, "off", false) || !find(shelf, "off", false) || !find_round(desk, COL_EDGE)) {
        return fail("\"All off\" left a light on");
    }
    tap("Evening"); // saved a moment ago: the lights as they were then
    if (!find(top, "Evening", false)) {
        return fail("a press on the profile just saved didn't toast its title");
    }
    run(1000);
    if (!find(desk, pct, false) || !find_round(desk, 0x0000ff) || !find(shelf, "60%", false)) {
        return fail("the profile saved on the panel didn't bring the lights back");
    }

    act_status = 502; // Home Assistant refuses: the tile shows "on" at once, then goes back, with a toast
    lv_obj_get_coords(fan, &a);
    finger.x = (a.x1 + a.x2) / 2;
    finger.y = (a.y1 + a.y2) / 2;
    finger.down = true;
    run(100);
    finger.down = false;
    run(100);
    if (!find(fan, "on", false) || !lit(fan, 100, 0xd8b56a, "Fan on, unanswered")) {
        return fail("a tap didn't show the expected state (text, fill, outline) before the answer came");
    }
    run(700);
    if (!find(fan, "off", false) || !lit(fan, 0, 0, "Fan rolled back") || !find(top, "Home Assistant didn't answer", false)) {
        return fail("a failed request didn't put the tile back, or didn't toast");
    }
    act_status = 204; // accepted, but the light never changes: the expected state is dropped after 10 s
    touch_obj(fan, 100);
    run(8000);
    if (!find(fan, "on", false)) {
        return fail("the expected state went before its 10 s were up");
    }
    run(2000);
    if (!find(fan, "off", false)) {
        return fail("an expected state the data never confirmed stayed past 10 s");
    }
    act_status = 204; // a hold while the last one is unanswered goes by what the tile shows: off again
    touch_obj(fan, 600);
    bool held_on = find(fan, "on", false) != NULL;
    touch_obj(fan, 600);
    if (!held_on || !find(fan, "off", false)) {
        return fail("a hold on a tile still waiting for its answer didn't go by what the tile shows");
    }

    // A step still waiting when the layout changes (below): the rebuild closes the sheet and the step goes out, once,
    // to the rebuilt card. One press before the change, then more until the sheet goes, so the last is never 0.4 s old.
    touch_obj(desk, 100);
    posts = bri_posts;
    quick_tap("−5");
    card_val_t *fv = (card_val_t *)cards_find(&cards_doc, "lt-fan"); // no state: the reason whole, under the title
    fv->st = CV_NONE;
    snprintf(fv->sub, sizeof fv->sub, "set HA_TOKEN");
    cards_seq++;
    layout_card_t *sd = NULL; // and beside it a title too long for a 1x2: one line, ending in "...", inside the tile
    for (int k = 0; k < lay_doc.tabs[0].ncards; k++) {
        sd = strcmp(lay_doc.tabs[0].cards[k].id, "lt-shelf") ? sd : &lay_doc.tabs[0].cards[k];
    }
    snprintf(sd->title, sizeof sd->title, "Bookshelf reading lamp");
    lay_seq++;
    for (int i = 0; i < 12 && ui_sheet_is_open(); i++) {
        quick_tap("−5");
    }
    run(1200);
    desk = card_with(tv, "Desk");
    snprintf(pct, sizeof pct, "%d%%", lamp(dv)->bri);
    if (ui_sheet_is_open() || bri_posts != posts + 1 || lamp(dv)->bri >= slid || !desk || !find(desk, pct, false)) {
        fprintf(stderr, "sim: steps across a layout change sent %d brightness requests; the light is at %d%%\n", bri_posts - posts,
                lamp(dv)->bri);
        return fail("a step still waiting when the layout changed was lost or sent twice, or the sheet stayed up");
    }
    fan = card_with(tv, "Fan");
    if (!fan) {
        return fail("the Fan tile went with the layout change");
    }
    shot("lights-none");
    snprintf(sd->title, sizeof sd->title, "Shelf"); // (the next layout change, below, brings it back)
    if (!find(fan, "Fan", false) || !find(fan, "set HA_TOKEN", false) || !lit(fan, 0, 0, "Fan with no state") || !lights_fit(tv)) {
        return fail("a light with no state doesn't show its title and the whole reason");
    }
    int lights_before = light_posts;
    touch_obj(fan, 100); // ignored, and a hold too: no request goes out
    touch_obj(fan, 600);
    fv->st = CV_OK;
    fv->sub[0] = '\0';
    cards_seq++;
    run(600);
    if (light_posts != lights_before || !find(fan, "off", false)) {
        return fail("a tap or a hold on a light with no state sent a request");
    }

    for (int k = 0; k < lay_doc.tabs[0].ncards; k++) { // the one-row sizes, which the demo doesn't place
        layout_card_t *d = &lay_doc.tabs[0].cards[k];
        if (!strcmp(d->id, "lt-shelf")) {
            d->col = 3, d->row = 2, d->w = 2, d->h = 1;
        } else if (!strcmp(d->id, "lt-fan")) {
            d->col = 3, d->row = 3, d->w = 1, d->h = 1;
        }
    }
    lay_seq++;
    run(1200);
    shelf = card_with(tv, "Shelf");
    fan = card_with(tv, "Fan");
    if (!shelf || !fan || lv_obj_get_height(shelf) != 51 || lv_obj_get_height(fan) != 51) {
        return fail("the Shelf and Fan tiles didn't come back one row tall");
    }
    touch_obj(fan, 100);
    shot("lights-small");
    if (!find(shelf, "60%", false) || !find(fan, "on", false) || !lit(shelf, 60, 0xd8b56a, "Shelf at 2x1") ||
        !lit(fan, 100, 0xd8b56a, "Fan on at 1x1") || !lights_fit(tv)) {
        return fail("the one-row light tiles don't show their state, fill and outline");
    }
    return 0;
}

// The idle tour starts 5 min after the last touch, on whatever its first step is.
static bool tour_begins(void)
{
    jump(IDLE_MS - 1000 - lv_display_get_inactive_time(NULL));
    if (touring()) {
        return false;
    }
    for (int t = 0; t < 1500 && !touring(); t += 5) {
        run(5);
    }
    step_at = now_ms;
    return touring();
}

// Milliseconds to redraw `o` whole (the PC's, averaged: only good for comparing one background with another).
static double redraw_ms(lv_obj_t *o)
{
    clock_t t = clock();
    for (int i = 0; i < 200; i++) {
        lv_obj_invalidate(o);
        lv_refr_now(NULL);
    }
    return (double)(clock() - t) * 1000 / CLOCKS_PER_SEC / 200;
}

// --photos: the background textures on the Homelab tab, then the tour's Photos step: after the clock, as the only
// step (the plain photo frame), with no photos on the aggregator, with the buffer refused, and switched off.
static int photos(void)
{
    lv_obj_t *scr = lv_screen_active(), *tv = find_class(scr, &lv_tabview_class);
    lv_obj_t *view = lv_obj_get_child(scr, -1), *img = lv_obj_get_child(view, 0), *box = lv_obj_get_child(view, 1);
    static uint32_t plain[W * H];
    tap("OK"); // the newest note's pop-up
    run(300);
    lv_refr_now(NULL);
    memcpy(plain, fb, sizeof fb);
    fprintf(stderr, "sim: redraw, background none: the tab %.3f ms, one card %.3f ms, a label in it %.3f ms\n",
            redraw_ms(shown_tab(tv)), redraw_ms(lv_obj_get_child(shown_tab(tv), 0)),
            redraw_ms(find_class(lv_obj_get_child(shown_tab(tv), 0), &lv_label_class)));
    static const char *const bg[] = {"dots", "grid", "lines"};
    for (int k = 0; k < 3; k++) {
        lay_doc.bg = (uint8_t)(LAYOUT_BG_DOTS + k);
        lay_seq++;
        run(1200);
        char name[32];
        snprintf(name, sizeof name, "background-%s", bg[k]);
        shot(name);
        lv_obj_t *tab = shown_tab(tv);
        int changed = 0, in_card = 0, outside = 0, loud = 0;
        for (int y = 0; y < H; y++) {
            for (int x = 0; x < W; x++) {
                uint32_t p = fb[y * W + x], q = plain[y * W + x];
                if ((p & 0xffffff) == (q & 0xffffff)) {
                    continue;
                }
                changed++;
                outside += y < 48 || y >= 416; // the status bar, the tab bar
                for (int s = 0; s < 24; s += 8) { // one step lighter, no more
                    loud += abs((int)(p >> s & 0xff) - (int)(q >> s & 0xff)) > 34;
                }
                for (uint32_t i = 0; i < lv_obj_get_child_count(tab); i++) { // (10 px in: a tile's corners are round)
                    lv_area_t a;
                    lv_obj_get_coords(lv_obj_get_child(tab, (int32_t)i), &a);
                    in_card += x >= a.x1 + 10 && x <= a.x2 - 10 && y >= a.y1 + 10 && y <= a.y2 - 10;
                }
            }
        }
        lv_obj_t *planka = lv_obj_get_child(lv_tabview_get_content(tv), 1); // a full-tab card: it covers the texture
        if (!lv_obj_get_style_bg_image_src(tab, 0) || changed < 500 || in_card || outside || loud ||
            lv_obj_get_style_bg_image_src(planka, 0)) {
            fprintf(stderr, "sim: background %s: %d pixels changed, %d inside cards, %d outside the tab, %d too bright\n", bg[k],
                    changed, in_card, outside, loud);
            return fail("a background texture isn't a faint pattern between the cards only");
        }
        fprintf(stderr, "sim: redraw, background %s: the tab %.3f ms, one card %.3f ms, a label in it %.3f ms\n", bg[k],
                redraw_ms(tab), redraw_ms(lv_obj_get_child(tab, 0)),
                redraw_ms(find_class(lv_obj_get_child(tab, 0), &lv_label_class)));
    }
    lay_doc.bg = LAYOUT_BG_NONE;
    lay_seq++;
    run(1200);
    lv_refr_now(NULL);
    if (memcmp(plain, fb, sizeof fb) || lv_obj_get_style_bg_image_src(shown_tab(tv), 0)) {
        return fail("background none isn't pixel-identical to a layout that never had one");
    }

    lay_doc.tour_photos = true; // clock, photo, Homelab, Planka, Weather
    lay_seq++;
    run(1200);
    if (!photo_enabled) {
        return fail("a layout with photos on didn't ask for the photo buffer");
    }
    run(2500);
    if (photo_wants != 1 || !photo_view_has()) {
        return fail("with photos on, no photo was fetched ahead of the tour");
    }
    char first[13];
    snprintf(first, sizeof first, "%s", photo_view_id());
    for (int visit = 0; visit < 2; visit++) { // the second visit shows another photo
        if (!tour_starts()) {
            return fail("photos on: the tour doesn't start on the clock");
        }
        jump(step_at + 60000 - 1000 - now_ms);
        if (photo_view_is_open() || !astro_view_is_open()) {
            return fail("the Photos step came before the clock's 60 s were up");
        }
        for (int t = 0; t < 2000 && !photo_view_is_open(); t += 5) {
            run(5);
        }
        step_at = now_ms;
        run(300); // mid-fade: the clock is still up underneath
        if (!photo_view_is_open() || !touring() || !astro_view_is_open() || lv_obj_get_style_image_opa(img, 0) == LV_OPA_COVER) {
            return fail("no Photos step fading in over the clock");
        }
        run(700);
        if (!visit) {
            shot("photo");
        }
        lv_refr_now(NULL);
        int same = 0;
        for (int i = 0; i < W * H; i++) {
            same += (fb[i] & 0xffffff) == (plain[i] & 0xffffff);
        }
        if (astro_view_is_open() || !lv_obj_is_hidden(tv) || lv_obj_is_hidden(img) || lv_obj_is_hidden(box) ||
            lv_obj_get_style_image_opa(img, 0) != LV_OPA_COVER || same > W * H / 20 || !find(box, "2:", true) ||
            (visit ? !strcmp(first, photo_view_id()) : strcmp(first, photo_view_id()))) {
            return fail(visit ? "the second visit to the Photos step doesn't show another photo"
                              : "the Photos step doesn't show the photo full screen with its clock, the clock and tabs closed under it");
        }
        if (!visit) { // a touch closes it and presses nothing; the photo is dropped and another asked for
            press(400, 240);
            if (photo_view_is_open() || touring() || ui_sheet_is_open() || lv_tabview_get_tab_active(tv) != 0 ||
                lv_obj_is_hidden(tv) || !lv_obj_is_hidden(view)) {
                return fail("a touch on the photo didn't just close it");
            }
            run(1500);
            if (photo_wants != 2 || !photo_view_has() || !strcmp(first, photo_view_id())) {
                return fail("closing the photo didn't fetch another one");
            }
        }
    }
    jump(step_at + 30000 - 1000 - now_ms); // photo_s: then Homelab, the first tab
    if (!photo_view_is_open()) {
        return fail("the Photos step ended before its 30 s were up");
    }
    run(2500);
    if (photo_view_is_open() || !touring() || lv_obj_is_hidden(tv) || !lv_obj_is_hidden(view) || lv_tabview_get_tab_active(tv) != 0) {
        return fail("the tour didn't go from the photo to the first tab");
    }
    press(400, 240);

    lay_doc.tour_clock = false; // the plain photo frame: the photo is the only step
    lay_doc.tour_skip = 0x3f;
    lay_seq++;
    run(2700);
    if (!tour_begins() || !photo_view_is_open()) {
        return fail("the photo frame (clock off, every tab skipped) doesn't start on a photo");
    }
    run(1000);
    shot("photo-frame");
    char held[13];
    snprintf(held, sizeof held, "%s", photo_view_id());
    photo_n = 0; // (so the three shots are the three demo pictures: the first, this third one, then the second)
    while (!lv_obj_is_hidden(img) && now_ms < step_at + 33000) { // 30 s, then it fades to dark
        run(5);
    }
    if (!lv_obj_is_hidden(img) || now_ms < step_at + 30500 || now_ms > step_at + 32000 || !photo_view_is_open() ||
        lv_obj_is_hidden(box) || !touring()) {
        fprintf(stderr, "sim: the photo went dark %d ms into the step\n", (int)(now_ms - step_at));
        return fail("the photo frame didn't fade its photo to dark after 30 s, clock still up");
    }
    for (int t = 0; t < 3000 && lv_obj_is_hidden(img); t += 5) {
        run(5);
    }
    run(300);
    if (lv_obj_is_hidden(img) || lv_obj_get_style_image_opa(img, 0) == LV_OPA_COVER) {
        return fail("the next photo didn't fade in from dark");
    }
    run(700);
    if (!strcmp(held, photo_view_id()) || lv_obj_get_style_image_opa(img, 0) != LV_OPA_COVER) {
        return fail("the photo frame's next photo isn't another one, fully shown");
    }
    shot("photo-next");

    photo_count = 0; // the aggregator has no photos: 404
    run(10000);      // (a photo fetched within the last 10 s would be kept)
    press(400, 240);
    run(2000);
    if (photo_view_has() || net_photo_status() != 404) {
        return fail("a photo is still held with none on the aggregator");
    }
    if (!tour_begins() || !photo_view_is_open()) {
        return fail("the photo frame doesn't start without a photo");
    }
    run(1000);
    shot("photo-none");
    lv_refr_now(NULL);
    int dark = 0, wants = photo_wants;
    for (int i = 0; i < W * H; i++) {
        dark += (fb[i] & 0xffffff) == COL_BG;
    }
    if (!lv_obj_is_hidden(img) || lv_obj_is_hidden(box) || !find(box, "2:", true) || dark < W * H * 8 / 10) {
        return fail("without a photo the frame isn't its clock on the dark background");
    }
    run(65000);
    if (photo_wants < wants + 2 || photo_wants > wants + 3 || !photo_view_is_open() || !touring()) {
        fprintf(stderr, "sim: %d asks in 65 s\n", photo_wants - wants);
        return fail("without a photo the frame doesn't keep asking every 30 s");
    }
    press(400, 240);

    lay_doc.tour_clock = true; // another step and no photo: the Photos step is skipped
    lay_seq++;
    run(1200);
    if (!tour_starts()) {
        return fail("clock and photos, no photo: the tour doesn't start on the clock");
    }
    jump(62000);
    if (photo_view_is_open() || !astro_view_is_open() || !touring()) {
        return fail("the Photos step wasn't skipped with no photo and another step to show");
    }
    press(400, 240);

    photo_refuse = true; // no room for the buffer: photos stay off, so this layout has nothing to tour
    lay_doc.tour_clock = false;
    lay_seq++;
    run(1200);
    jump(IDLE_MS + 2000);
    if (touring() || photo_view_is_open() || photo_enabled) {
        return fail("a refused photo buffer still gave a Photos step");
    }
    photo_refuse = false;
    lay_doc.tour_photos = false; // off in the layout: the buffer goes
    lay_seq++;
    run(1200);
    if (photo_enabled) {
        return fail("photos off in the layout kept the photo buffer");
    }

    // How many photos the aggregator has (its X-Photos). Two: the frame alternates.
    photo_count = 2;
    photo_n = -1;
    lay_doc.tour_photos = true;
    lay_seq++;
    run(3500);
    if (!tour_begins() || !photo_view_is_open() || !photo_view_has()) {
        return fail("the photo frame doesn't start with two photos");
    }
    char ids[3][13];
    snprintf(ids[0], 13, "%s", photo_view_id());
    for (int k = 1; k < 3; k++) {
        uint32_t t0 = now_ms;
        while (!lv_obj_is_hidden(img) && now_ms < t0 + 33000) {
            run(5);
        }
        bool dark = lv_obj_is_hidden(img);
        for (int t = 0; t < 3000 && lv_obj_is_hidden(img); t += 5) {
            run(5);
        }
        run(1000);
        snprintf(ids[k], 13, "%s", photo_view_id());
        if (!dark || !strcmp(ids[k], ids[k - 1])) {
            return fail("with two photos the frame doesn't alternate");
        }
    }
    if (strcmp(ids[0], ids[2])) {
        return fail("with two photos the third showing isn't the first photo again");
    }
    // One: after the fetch that says so, the picture stays up. No dark frame, no fetch, over three cycles; a count
    // request alone after 10 min; and once that says two, the frame changes again.
    photo_count = 1;
    for (int t = 0; t < 36000 && photo_known != 1; t += 5) {
        run(5);
    }
    run(3000);
    if (photo_known != 1 || !photo_view_has() || lv_obj_is_hidden(img)) {
        return fail("the frame didn't come back with the aggregator's only photo");
    }
    wants = photo_wants;
    int probes = photo_probes;
    for (int t = 0; t < 95000; t += 5) {
        run(5);
        if (lv_obj_is_hidden(img) || lv_obj_get_style_image_opa(img, 0) != LV_OPA_COVER) {
            return fail("with one photo the frame went dark");
        }
    }
    if (photo_wants != wants || photo_probes != probes || !touring()) {
        return fail("with one photo the frame fetched it again");
    }
    jump(600000);
    run(1000);
    if (photo_probes != probes + 1 || photo_wants != wants || lv_obj_is_hidden(img)) {
        return fail("with one photo the frame didn't ask for the count alone after 10 min");
    }
    photo_count = 2; // a second upload
    jump(600000);
    for (int t = 0; t < 36000 && photo_wants == wants; t += 5) {
        run(5);
    }
    run(3000);
    if (photo_probes != probes + 2 || photo_wants != wants + 1 || lv_obj_is_hidden(img) || !photo_view_has()) {
        return fail("a second photo on the aggregator wasn't noticed");
    }
    press(400, 240);

    // photo_s 5 (the layout's least): a photo still stays 10 s.
    lay_doc.tour_photo_ms = 5000;
    lay_seq++;
    run(12000);
    if (!tour_begins() || !photo_view_is_open() || lv_obj_is_hidden(img)) {
        return fail("the photo frame doesn't start with photo_s 5");
    }
    while (!lv_obj_is_hidden(img) && now_ms < step_at + 15000) {
        run(5);
    }
    if (now_ms < step_at + 10500 || now_ms > step_at + 12000) {
        fprintf(stderr, "sim: photo_s 5: the photo went after %d ms\n", (int)(now_ms - step_at));
        return fail("with photo_s 5 the photo didn't stay 10 s");
    }
    press(400, 240);

    // Clock and photo, one photo: when the step ends the photo is kept, not fetched again.
    photo_count = 1;
    lay_doc.tour_photo_ms = 30000;
    lay_doc.tour_clock = true;
    lay_seq++;
    run(3000);
    if (!tour_starts()) {
        return fail("clock and photos: the tour doesn't start on the clock");
    }
    jump(61000); // the photo, believed one of two
    run(1500);
    jump(30000); // back to the clock: that photo is dropped and another fetched, and the answer says there is one
    run(4000);
    if (photo_known != 1 || !photo_view_has() || !astro_view_is_open() || photo_view_is_open()) {
        return fail("clock and one photo: the photo isn't back after the round that learnt there is one");
    }
    wants = photo_wants;
    snprintf(ids[0], 13, "%s", photo_view_id());
    jump(61000);
    run(1500);
    if (!photo_view_is_open() || lv_obj_is_hidden(img)) {
        return fail("clock and one photo: no Photos step");
    }
    jump(30000);
    run(1500);
    if (photo_view_is_open() || !astro_view_is_open() || !photo_view_has() || photo_wants != wants ||
        strcmp(ids[0], photo_view_id())) {
        return fail("the only photo was dropped or fetched again when its step ended");
    }
    return 0;
}

// --startup: the startup screen from power-on to the first tab, a shot per state.
static int startup_walk(void)
{
    lv_obj_t *scr = lv_screen_active();
    run(600); // the fade-in runs from 300 to 900 ms
    shot("startup-fade");
    run(600);
    shot("startup-starting");
    if (!find(scr, "Starting…", false)) {
        return fail("startup: no \"Starting…\"");
    }
    wifi_state = NET_CONNECTING;
    run(600);
    shot("startup-wifi");
    wifi_state = NET_UP;
    run(600);
    shot("startup-aggregator");
    if (!find(scr, "Waiting for the aggregator…", false)) {
        return fail("startup: not waiting for the aggregator with Wi-Fi up");
    }
    lay_status = 404;
    run(600);
    shot("startup-404");
    lay_status = 0;
    agg_quiet = false;
    doc_seq++;
    run(1500); // well past the 2 s hold: with no layout it stays
    tap("OK"); // the newest note's pop-up, over the startup screen
    shot("startup-layout");
    if (!find(scr, "Loading your layout…", false)) {
        return fail("startup: gone, or not loading, with no layout yet");
    }
    load_layout("default.json");
    lv_obj_t *splash = lv_obj_get_child(scr, -1); // ui.c's next tick takes the layout, then the two 250 ms fades
    for (int i = 0; i < 60 && lv_obj_get_style_opa(splash, 0) > 150; i++) { // (the logo fades into the dark first)
        run(25);
    }
    shot("startup-fade-out");
    run(400);
    shot("startup-done");
    return find(scr, "Loading your layout…", false) ? fail("startup: still up with a layout on screen") : 0;
}

// The WoW page: live, in combat with the bags nearly full, offline, and its feed asked for only while on screen.
static int wow(void)
{
    lv_obj_t *scr = lv_screen_active();
    tap("OK"); // the newest note's pop-up
    run(500);
    shot("wow");
    const char *want[] = {"48", "Tanaris", "\xc2\xb7 Steamwheedle Port", "mounted", "XP \xc2\xb7 9%", "13.3k / 135.1k", "rested 7058",
                          "1:24:10", "+14g 20s", "10g 05s/hr", "6g 31s", "Thick Leather", "46", "6s 95c", "3g 19s", "+31", "22",
                          "0.7", "and 6 more kinds", "21 / 56 free", "9g 31s", "66g 75s", "89%"};
    for (size_t i = 0; i < sizeof want / sizeof want[0]; i++) {
        if (!find(scr, want[i], false)) {
            fprintf(stderr, "sim: the WoW page doesn't show \"%s\"\n", want[i]);
            return 1;
        }
    }
    if (!find(scr, "prices as of ", true) || find(scr, "WoW offline", true) || !wow_wanted) {
        return fail("the WoW page: no price time, or offline with fresh data, or its feed isn't asked for");
    }
    lv_obj_t *item9 = find(scr, "Firefin Snapper", false); // the document's ninth row: only eight fit
    if (item9 && lv_obj_is_visible(item9)) {
        return fail("the WoW page shows a ninth item row");
    }
    // A tap on the bags list swaps it for the professions (sim/wow.json's five); another brings the bags back.
    tap("In your bags");
    shot("wow-professions");
    const char *skills[] = {"Professions", "Skinning", "241 / 300", "+6", "Leatherworking", "212 / 225", "+15", "+2", "Fishing",
                            "150 / 150", "+75", "at cap", "Cooking", "178 / 225", "First Aid", "95 / 150", "tap for the bags"};
    for (size_t i = 0; i < sizeof skills / sizeof skills[0]; i++) {
        if (!find(scr, skills[i], false)) {
            fprintf(stderr, "sim: the WoW page's professions don't show \"%s\"\n", skills[i]);
            return 1;
        }
    }
    lv_obj_t *capped = find(scr, "at cap", false), *full = find(scr, "150 / 150", false), *below = find(scr, "241 / 300", false);
    if (find(scr, "Thick Leather", false) || find(scr, "In your bags", false) ||
        !lv_color_eq(lv_obj_get_style_text_color(capped, 0), lv_color_hex(0xf2cc0c)) || // (card_wow.c's WOW_YELLOW)
        !lv_color_eq(lv_obj_get_style_text_color(full, 0), lv_color_hex(0xf2cc0c)) ||
        !lv_color_eq(lv_obj_get_style_text_color(below, 0), lv_color_hex(COL_TEXT))) {
        return fail("the WoW page's professions: the bags list still shows, or a profession at its cap isn't yellow (or one below it is)");
    }
    wow_doc.profs[5] = (wow_prof_t){"Jewelcraftingsmith", 300, 300, 0, 0}; // six, one with the longest name the strip carries
    wow_doc.nprofs = 6;
    wow_seq++;
    run(500);
    lv_obj_t *hint = find(scr, "tap for the bags", false);
    lv_area_t ha, ta;
    lv_obj_get_coords(hint, &ha);
    lv_obj_get_coords(lv_obj_get_parent(lv_obj_get_parent(hint)), &ta); // the tile around the view
    if (!find(scr, "300 / 300", false) || ha.y2 > ta.y2 - 12) {           // (12: the tile's edge and padding)
        return fail("six professions don't fit the WoW page's tile");
    }
    wow_doc.nprofs = 0;
    wow_seq++;
    run(500);
    if (!find(scr, "No professions yet", false) || find(scr, "Skinning", false)) {
        return fail("the WoW page's professions: with none there's no note, or a row stays");
    }
    wow_doc.nprofs = 5;
    wow_seq++;
    run(500);
    tap("Professions");
    if (!find(scr, "Thick Leather", false) || find(scr, "Professions", false)) {
        return fail("a second tap doesn't bring the bags list back");
    }
    wow_doc.flying = true; // a flight path counts as mounted too: the pill says which
    wow_seq++;
    run(500);
    if (!find(scr, "flying", false)) {
        return fail("on a flight path the pill doesn't say flying");
    }
    wow_doc.flying = false;
    if (find(scr, LV_SYMBOL_ENVELOPE, false)) { // (find sees only what's visible)
        return fail("the WoW page shows mail with none waiting");
    }
    wow_doc.mail = true;
    wow_seq++;
    run(500);
    if (!find(scr, LV_SYMBOL_ENVELOPE, false)) {
        return fail("the WoW page doesn't show mail waiting");
    }
    wow_doc.mounted = false;
    wow_doc.bag_free = 3;
    wow_doc.durability = 15;
    wow_doc.gold = -1250;
    wow_doc.items[1].price = wow_doc.items[1].value = WOW_NONE;
    wow_seq++;
    run(500);
    lv_obj_t *bags = find(scr, "3 / 56 free", false), *dura = find(scr, "15%", false);
    if (!bags || !find(scr, "-12s 50c", false) || !find(scr, "last fight 150 dps", false) || find(scr, "DPS", false) ||
        !lv_color_eq(lv_obj_get_style_text_color(bags, 0), lv_color_hex(0xf2cc0c)) || // (card_wow.c's WOW_YELLOW)
        !dura || !lv_color_eq(lv_obj_get_style_text_color(dura, 0), lv_color_hex(COL_BAD))) {
        return fail("the WoW page: no loss, no last fight, the fight's figures out of combat, 3 free bag slots aren't yellow, or 15% durability isn't red");
    }
    if (!find(scr, "#e3b341 66g# #b4bcc6 75s#", false) || !find(scr, "-#b4bcc6 12s# #c27c4e 50c#", false)) {
        return fail("the WoW page: the purse or the loss isn't in its coins' colours");
    }
    wow_doc.durability = 55;
    wow_seq++;
    run(500);
    dura = find(scr, "55%", false);
    if (!dura || !lv_color_eq(lv_obj_get_style_text_color(dura, 0), lv_color_hex(0xf2cc0c))) {
        return fail("the WoW page: 55% durability isn't yellow");
    }
    // In combat one tile takes the farming tiles' place: the stats, the fight's clock, the ammunition.
    // Forever hides the damage meter until the fight is over: its figures read 0 meanwhile.
    wow_doc.combat = true;
    wow_doc.dps = 0;
    wow_doc.damage = 0;
    wow_seq++;
    run(3500);
    shot("wow-combat");
    if (!find(scr, "in combat", false) || !find(scr, "Fight", false) || !find(scr, "0:03", false) || !find(scr, "1432", false) ||
        !find(scr, "3.3%", false) || !find(scr, "440", false) || find(scr, "-12s 50c", false) || find(scr, "Thick Leather", false)) {
        return fail("the WoW page in combat: no pill, no clock, no ammunition, no stats, or the farming tiles still show");
    }
    wow_doc.combat = false; // the fight is over: what it did, and the XP it earned, for a few seconds
    wow_doc.dps = 135;
    wow_doc.damage = 2565;
    wow_doc.xp += 1250;
    wow_seq++;
    run(1000);
    if (!find(scr, "Fight over", false) || !find(scr, "135 dps", false) || !find(scr, "2565 damage", false) || !find(scr, "+1250 XP", false)) {
        return fail("the WoW page after a fight: no summary with its damage per second and the XP earned");
    }
    lv_obj_t *trend = find(scr, "last fight +7 dps", false); // sim/wow.json's fights end 143, 150
    if (!trend || !lv_color_eq(lv_obj_get_style_text_color(trend, 0), lv_color_hex(COL_OK)) || !find(scr, "DPS, last 24 fights \xc2\xb7 average 133", false)) {
        return fail("the WoW page after a fight: no graph of the session's fights, or a better fight isn't green");
    }
    wow_doc.fights[wow_doc.nfights++] = 135; // the bridge adds the fight that just ended
    wow_seq++;
    run(500);
    shot("wow-after");
    trend = find(scr, "last fight -15 dps", false);
    if (!trend || !lv_color_eq(lv_obj_get_style_text_color(trend, 0), lv_color_hex(COL_BAD))) {
        return fail("the WoW page after a fight: a worse fight isn't red");
    }
    wow_doc.nfights = 1;
    wow_seq++;
    run(500);
    if (find(scr, "DPS, last", true)) {
        return fail("the WoW page graphs a single fight");
    }
    wow_doc.nfights = 25;
    wow_seq++;
    run(9000);
    if (find(scr, "Fight over", false) || !find(scr, "Thick Leather", false) || !find(scr, "last fight 135 dps", false)) {
        return fail("the WoW page doesn't return to the farming tiles after the fight's summary");
    }
    wow_doc.combat = true; // (the tests below expect the page in combat)
    wow_seq++;
    run(500);
    ui_show_tab("Other");
    run(1000);
    if (wow_wanted) {
        return fail("the WoW feed is still asked for with another tab on screen");
    }
    wow_age = 60000; // the bridge went quiet while the tab was away
    ui_show_tab("WoW");
    run(1000);
    if (!wow_wanted || find(scr, "WoW offline", true)) {
        return fail("back on the WoW tab: the feed isn't asked for, or \"offline\" shows before the first answer could come");
    }
    run(3000);
    shot("wow-offline");
    if (!find(scr, "WoW offline", true)) {
        return fail("no \"WoW offline\" after 5 s without data");
    }
    wow_age = 300;
    run(500);
    if (find(scr, "WoW offline", true)) {
        return fail("\"WoW offline\" stays with fresh data");
    }

    // /dpl auto (the document's "sticky"): left alone, the panel goes to the WoW tab and no tour starts.
    lv_obj_t *tv = find_class(scr, &lv_tabview_class);
    wow_doc.sticky = true;
    wow_seq++;
    ui_show_tab("Other");
    for (int i = 0; i < 2; i++) { // at the idle time, and long after
        jump(IDLE_MS + 15000 - (i ? 0 : lv_display_get_inactive_time(NULL)));
        run(2000);
        if (touring() || astro_view_is_open() || lv_tabview_get_tab_active(tv) != 0) {
            return fail("/dpl auto: the idle panel isn't on the WoW tab, or the tour started");
        }
    }
    // The game goes away: the tour starts, and the WoW tab isn't one of its steps.
    wow_age = 60000;
    bool other = false, on_wow = false;
    for (int i = 0; i < 60; i++) {
        run(5000);
        bool tab_step = touring() && !astro_view_is_open() && !photo_view_is_open();
        other |= tab_step && lv_tabview_get_tab_active(tv) == 1;
        on_wow |= tab_step && lv_tabview_get_tab_active(tv) == 0;
    }
    if (!other || on_wow) {
        return fail("WoW offline: the tour didn't run, or it showed the WoW tab");
    }
    // Back, without auto: the tour goes on and shows the WoW tab again.
    wow_age = 300;
    wow_doc.sticky = false;
    wow_seq++;
    for (int i = 0; i < 60 && !on_wow; i++) {
        run(5000);
        on_wow = touring() && !astro_view_is_open() && !photo_view_is_open() && lv_tabview_get_tab_active(tv) == 0;
    }
    if (!on_wow) {
        return fail("WoW online without auto: the tour doesn't show the WoW tab");
    }
    // /dpl auto typed while the tour runs: it ends on the WoW tab.
    wow_doc.sticky = true;
    wow_seq++;
    for (int i = 0; i < 20; i++) { // through the clock and the other tab, to wherever the tour was
        run(5000);
    }
    if (touring() || astro_view_is_open() || lv_tabview_get_tab_active(tv) != 0) {
        return fail("/dpl auto during the tour: it didn't end on the WoW tab");
    }
    // A tornado warning breaks the lock: the panel behaves as without auto (here, the tour) until it is over.
    load_weather("warning.json");
    run(1000);
    tap("OK"); // the takeover's notice
    run(500);
    ui_show_tab("Other");
    jump(IDLE_MS + 15000);
    run(2000);
    if (!takeover_active() || !touring()) {
        return fail("/dpl auto holds the panel during a tornado warning");
    }
    load_weather("weather.json");
    run(15000);
    if (touring() || lv_tabview_get_tab_active(tv) != 0) {
        return fail("/dpl auto doesn't take the panel back after the warning");
    }
    return 0;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 && !strncmp(argv[1], "--", 2) ? argv[1] : "";
    bool walk_layouts = !strcmp(mode, "--layouts"), rebuilt = !strcmp(mode, "--rebuilt"),
         noradar = !strcmp(mode, "--no-radar"), nowifi = !strcmp(mode, "--no-wifi"), startup = !strcmp(mode, "--startup"),
         lamps_walk = !strcmp(mode, "--lights"), buttons_walk = !strcmp(mode, "--buttons"), photos_walk = !strcmp(mode, "--photos"), wow_walk = !strcmp(mode, "--wow");
    argc -= mode[0] != 0;
    argv += mode[0] != 0;
    clock_back = rebuilt;
    startup_off = !startup && !nowifi; // the other walk-throughs start where the startup screen has gone
    if ((argc != 4 && argc != 5) || (mode[0] && !walk_layouts && !rebuilt && !noradar && !nowifi && !startup && !lamps_walk && !buttons_walk && !photos_walk && !wow_walk)) {
        fprintf(stderr, "usage: %s [--layouts | --rebuilt | --no-radar | --no-wifi | --startup | --lights | --buttons | --photos | --wow] <panel.json> <layouts dir> <outdir> [<weather dir>]\n",
                argv[0]);
        return 2;
    }
    laydir = argv[2];
    outdir = argv[3];
    wxdir = argc == 5 ? argv[4] : NULL;
    static char json[16384];
    FILE *f = fopen(argv[1], "rb");
    size_t n = f ? fread(json, 1, sizeof json, f) : 0;
    if (!f || !panel_parse(json, n, &doc)) {
        fprintf(stderr, "sim: can't read a panel document from %s\n", argv[1]);
        return 1;
    }
    fclose(f);
    if (wxdir) {
        load_weather("weather.json");
    }
    wifi_unset = nowifi;
    if (!walk_layouts && !nowifi && !startup) {
        load_layout(noradar ? "noradar.json" : lamps_walk ? "lights-demo.json" : buttons_walk ? "buttons-demo.json" : wow_walk ? "wow-demo.json" : "default.json"); // as if the aggregator answered at once
    }
    if (startup) {
        wifi_state = NET_OFF;
        agg_quiet = true;
    }

    load_cards("cards.json");
    load_astro("night");
    if (wow_walk) {
        load_wow();
    }

    lv_init();
    lv_tick_set_cb(tick);
    lv_display_t *disp = lv_display_create(W, H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
    lv_display_set_buffers(disp, fb, NULL, sizeof fb, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(disp, flush);
    lv_indev_t *touch = lv_indev_create();
    lv_indev_set_type(touch, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(touch, read_finger);
    ui_init(disp);

    const char *card = NULL; // the first open card on the first board
    for (int c = 0; c < doc.boards[0].ncards && !card; c++) {
        card = doc.boards[0].cards[c].done ? NULL : doc.boards[0].cards[c].name;
    }

    if (startup) {
        return startup_walk();
    }
    if (rebuilt) { // the board and radar cards go (ui.c's tick at 500 ms) and come back (1000 ms) after the
        run(300);  // radar took its frames (100 ms), all in the plain tour's first 1.5 s: the clock stays the same
        load_layout("noradar.json");
        run(300);
        load_layout("default.json");
        run(900);
    } else {
        run(1500);
    }
    if (walk_layouts) {
        return layouts();
    }
    if (lamps_walk) {
        return lights();
    }
    if (buttons_walk) {
        return buttons();
    }
    if (photos_walk) {
        return photos();
    }
    if (wow_walk) {
        return wow();
    }
    if (nowifi) {
        shot("first-boot");
        return find(lv_screen_active(), "Wi-Fi isn't set up yet.", true) ? 0 : fail("no set-up note with Wi-Fi off");
    }
    if (noradar) {
        return no_radar();
    }
    if (!wxdir) { // weather isn't set up: the Weather tab says so; then the astronomical clock
        tap("OK");
        tap("Weather");
        shot("weather-unset");
        return astro();
    }
    shot("notification"); // the newest unread note pops up over the Homelab page
    tap("OK");
    shot("homelab");
    tap("NAS ALERTS");
    shot("alerts");
    tap("Close");
    tap_at(LV_SYMBOL_BELL, true);
    shot("history");
    tap("Close");
    tap("Planka");
    shot("planka");
    if (card) {
        tap(card);
        shot("done-sheet");
        tap(LV_SYMBOL_OK "  Done");
        shot("done");
    }
    run(3500);      // until the "Marked done" toast has gone
    tap("Weather"); // the radar loop starts from the oldest frame
    run(200);
    shot("weather-radar");
    lv_obj_t *home = find(lv_screen_active(), "home", false); // its parent is the marker, whose child 0 the ring
    lv_obj_t *ring = home ? lv_obj_get_child(lv_obj_get_parent(home), 0) : NULL;
    if (!ring || lv_obj_get_width(ring) != ellipse_w(28) || lv_obj_get_height(ring) != 28) {
        fprintf(stderr, "sim: the radar's home ring is %d x %d, want %d x 28\n", ring ? (int)lv_obj_get_width(ring) : 0,
                ring ? (int)lv_obj_get_height(ring) : 0, ellipse_w(28));
        return 1;
    }
    run(13000); // 3 loops of 5 frames, then the map dims under the conditions
    shot("weather-conditions");
    lv_obj_t *hum = find(lv_screen_active(), "Humidity", true); // in the text beside the icon, in the overlay
    lv_obj_t *icon = hum ? lv_obj_get_child(lv_obj_get_parent(lv_obj_get_parent(hum)), 0) : NULL;
    int discs = 0;
    for (uint32_t i = 0; icon && i < lv_obj_get_child_count(icon); i++) {
        lv_obj_t *o = lv_obj_get_child(icon, (int32_t)i);
        int w = lv_obj_get_width(o), h = lv_obj_get_height(o);
        if (lv_obj_get_style_radius(o, LV_PART_MAIN) != LV_RADIUS_CIRCLE) {
            continue;
        }
        discs++;
        if (abs(w - ellipse_w(h)) > 1) {
            fprintf(stderr, "sim: a disc of the weather icon is %d x %d, want %d \xc2\xb1 1 wide\n", w, h, ellipse_w(h));
            return 1;
        }
    }
    if (!discs) {
        fprintf(stderr, "sim: the weather icon has no discs\n");
        return 1;
    }
    lv_obj_t *cond = find(lv_screen_active(), "Partly cloudy", false), *hilo = find(lv_screen_active(), "H ", true);
    if (!cond || lv_obj_get_style_text_font(cond, 0) != font_text_22 || !hilo ||
        lv_obj_get_style_text_font(hilo, 0) != font_text_17) {
        return fail("the conditions' text isn't the mockup's 22 / 17 px");
    }
    load_weather("warning.json"); // a tornado warning covers home: back to the radar, red frame, sticky notice
    run(1500); // past the fade back to the radar, the badge mid-pulse
    shot("weather-warning");
    lv_obj_t *nws = find(lv_layer_top(), "National Weather Service", true);
    lv_obj_t *credit = find(lv_screen_active(), "\xc2\xa9 OpenStreetMap contributors", false);
    lv_area_t na, ca;
    if (!nws || !credit) {
        return fail("no takeover notice or no map credit");
    }
    lv_obj_get_coords(lv_obj_get_parent(lv_obj_get_parent(nws)), &na);
    lv_obj_get_coords(credit, &ca);
    if (na.x1 <= ca.x2 && ca.x1 <= na.x2 && na.y1 <= ca.y2 && ca.y1 <= na.y2) {
        return fail("the takeover notice covers the map credit");
    }
    lv_obj_t *tchip = find(lv_screen_active(), "\xe2\x88\x92", true); // "−N min · 2:30 PM", or "now · 2:45 PM"
    tchip = tchip ? tchip : find(lv_screen_active(), "now \xc2\xb7", true);
    lv_obj_t *nmsg = find(lv_layer_top(), "Tornado Warning for your area", true);
    if (!tchip || lv_obj_get_style_text_font(tchip, 0) != font_text_14 || !nmsg ||
        lv_obj_get_style_text_font(nmsg, 0) != font_text_17 || lv_obj_get_style_text_font(nws, 0) != font_text_14) {
        return fail("the time chip or the notice's text isn't the mockup's 14 / 17 / 14 px");
    }
    tap_at(LV_SYMBOL_WARNING, true); // the badge
    shot("weather-alert-sheet");
    lv_obj_t *hl = find(lv_layer_top(), "Tornado Warning issued", true), *when = find(lv_layer_top(), "Issued ", true);
    if (!hl || lv_obj_get_style_text_font(hl, 0) != font_text_20 || !when ||
        lv_obj_get_style_text_font(when, 0) != font_text_14 || !find(lv_layer_top(), "#ffd35a HAZARD", true)) {
        return fail("the alert sheet's headline, times or keyword isn't the mockup's");
    }
    lv_obj_scroll_to_y(lv_obj_get_parent(hl), 100000, LV_ANIM_OFF); // the instruction, at the end of the text
    lv_obj_t *act = find(lv_layer_top(), "TAKE COVER NOW!", true);
    act = act ? lv_obj_get_parent(act) : NULL;
    if (!act || lv_obj_get_style_border_side(act, 0) != LV_BORDER_SIDE_LEFT || lv_obj_get_style_border_width(act, 0) != 4 ||
        !lv_color_eq(lv_obj_get_style_border_color(act, 0), lv_color_hex(WX_RED))) {
        return fail("the alert sheet's instruction isn't in a red-edged block");
    }
    lv_area_t c; // a chip answers a tap just above it too: its tap area is 60+ px tall
    lv_obj_get_coords(lv_obj_get_parent(find(lv_layer_top(), "Tornado Watch", false)), &c);
    press(c.x1 + 20, c.y1 - 10);
    if (!find(lv_layer_top(), "Tornado Watch issued", true)) {
        fprintf(stderr, "sim: a tap just above the watch chip didn't select it\n");
        return 1;
    }
    tap("Close");
    tap("OK"); // only the notice's own OK dismisses it, and a later document doesn't bring it back
    load_weather("warning.json");
    run(500);
    if (find(lv_layer_top(), "National Weather Service", true)) {
        fprintf(stderr, "sim: the takeover notice is still up after OK\n");
        return 1;
    }
    wx.alerts[0].lvl = 1; // ...but an escalation does, worded so it can't pass for the one OK'd
    wx_seq++;
    run(500);
    lv_obj_t *m = find(lv_layer_top(), "Tornado Warning for your area", true);
    if (!m || !strstr(lv_label_get_text(m), " \xE2\x80\x94 tornado observed. Take shelter now.") ||
        !find(lv_screen_active(), LV_SYMBOL_WARNING " TORNADO OBSERVED", true)) {
        fprintf(stderr, "sim: the escalated warning didn't come back as \"tornado observed\"\n");
        return 1;
    }
    return clock_over_radar() || tour() || loop_states() || notice_on_top() || sheet_four() || badge_symbol();
}
