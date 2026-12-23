// Network task: Wi-Fi with reconnect backoff, SNTP, the RTC as clock fallback, and the
// /api/v1/panel, /weather, /cards and /astro pollers. Nothing here touches LVGL; the UI reads these from its own timer.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "astro.h"
#include "cards.h"
#include "layout.h"
#include "panel.h"
#include "weather.h"
#include "wow.h"

typedef enum { NET_OFF, NET_CONNECTING, NET_UP } net_state_t;

typedef struct {
    net_state_t state;
    int rssi;     // dBm while NET_UP
    bool time_ok; // system clock set, from NTP or the RTC
} net_status_t;

void net_start(void);
net_status_t net_status(void); // cheap snapshot; safe from any task, never blocks
bool net_wifi_unset(void);      // WIFI_SSID is empty (built in and settings.txt): Wi-Fi stays off. Fixed after net_start

// Copy the newest panel document into *out if it's newer than *seen (and update *seen).
// Never blocks: if the network task is mid-copy it returns false and the UI tries next tick.
bool net_panel_take(panel_t *out, uint32_t *seen);

// Milliseconds since the last good poll (200 or 304), or -1 before the first one.
int64_t net_panel_age_ms(void);

// Mark a Planka card done: queues POST /api/v1/planka/cards/{id}/done for the network task.
// Returns false if the queue is full. Never blocks.
bool net_mark_done(const char *card_id);

typedef struct {
    char card_id[24];
    int status; // HTTP status from the aggregator (204 = done), -1 = couldn't reach it
} net_done_t;

// A finished mark-done request, if one is waiting. Never blocks.
bool net_done_result(net_done_t *out);

// Queue POST /api/v1/lights/<card>/<action> (action: "toggle", "on", "off", "bri/15", "color/blue") or
// /api/v1/profiles/<card>/<action> ("apply", "save"). False if the queue is full. Never blocks.
bool net_light(const char *card_id, const char *action);
bool net_profile(const char *card_id, const char *action);
// Ask the aggregator to run a button card's action on the PC: POST /api/v1/buttons/<card>/press. Its result comes
// back as action "press". False if the queue is full. Never blocks.
bool net_button(const char *card_id);
typedef struct { char card_id[24]; char action[16]; int status; } net_act_t; // 204 done, -1 unreachable
bool net_act_result(net_act_t *out); // a finished light or profile request, if one is waiting. Never blocks.

// Tell the aggregator every note up to `upto` has been read (OK tapped / history opened).
// Fire and forget: if it fails, the next read report covers it. Never blocks.
bool net_mark_read(int upto);

// Copy the newest weather document into *out if it's newer than *seen. Same contract as net_panel_take.
bool net_weather_take(weather_t *out, uint32_t *seen);

// The last GET /api/v1/weather status: 200/304 ok, 404 weather isn't set up on the aggregator,
// -1 unreachable, 0 not polled yet. Never blocks.
int net_weather_status(void);

// Copy the newest layout document into *out if it's newer than *seen. Same contract as net_panel_take;
// the first take after boot returns the copy saved on the SD card, if there is one. Never blocks.
bool net_layout_take(layout_t *out, uint32_t *seen);

// The last GET /api/v1/layout status: 200/304 ok, 404 aggregator too old, -1 unreachable, 5xx aggregator not
// ready, keeping what's shown (nothing is published or saved), 0 not polled yet.
int net_layout_status(void);

// Copy the newest /api/v1/cards document into *out if it's newer than *seen. Same contract as net_panel_take;
// the first take after boot returns the copy saved on the SD card, if there is one. Never blocks.
bool net_cards_take(cards_t *out, uint32_t *seen);

// Milliseconds since the last good /api/v1/cards poll (200 or 304), or -1 before the first one.
int64_t net_cards_age_ms(void);

// The last GET /api/v1/cards status, as net_layout_status: 404 means the aggregator is too old (polled every 60 s).
int net_cards_status(void);

// The newest weather document's radar frames that are fully inflated, oldest first: px[i] is the
// 800x368 RGB565 image valid at t[i]. n is below WX_FRAMES while frames are still arriving.
typedef struct {
    int n;
    long long t[WX_FRAMES];
    const uint16_t *px[WX_FRAMES];
} net_frames_t;

// Like net_panel_take, for the frame set (one caller: the Weather page). The px buffers hold still until
// the next take that returns true; after that the net task may overwrite the old set's, so switch to the
// new pointers in the same tick. Keep calling it: a buffer is only reused once the UI has moved past it.
bool net_frames_take(net_frames_t *out, uint32_t *seen);

// Queue GET /api/v1/weather/alert/{n} for the network task. Returns false if the queue is full. Never blocks.
bool net_fetch_alert(int n);

// A finished alert fetch, if one is waiting: which alert, its HTTP status (200 ok, -1 unreachable) and the
// body (JSON for weather_alert_text), cut to fit buf. A newer fetch replaces an untaken one. Never blocks.
bool net_alert_take(int *n, int *status, char *buf, size_t cap);

// Copy the newest /api/v1/astro document into *out if it's newer than *seen. Same contract as net_panel_take;
// the first take after boot returns the copy saved on the SD card, if there is one. Never blocks.
bool net_astro_take(astro_t *out, uint32_t *seen);

// Log the internal-RAM and PSRAM free sizes as "<why>: internal ...". A no-op in the sim.
void net_log_heap(const char *why);

// The last GET /api/v1/astro status: 200/304 ok, 404 no location set on the aggregator (polled every 10 min),
// 5xx aggregator not ready (keeping what's shown), -1 unreachable, 0 not polled yet. Never blocks.
int net_astro_status(void);

// The current complete sky picture (the front buffer): 378x378 little-endian RGB565, valid at *t. Returns true
// when it is newer than *seen (and updates *seen). *px stays valid until the next take that returns true, after
// which the net task may reuse that buffer for a download; switch to the new pointer in the same tick. The first
// take after boot returns the picture saved on the SD card, if there is one. Never blocks.
bool net_sky_take(const uint16_t **px, long long *t, uint32_t *seen);

// The photo for the tour: 800x480 little-endian RGB565 in *px, its id in id[13]. Returns true when it is a new one
// since *seen (and updates *seen). *px stays valid until net_photo_want() is called again. Never blocks.
bool net_photo_take(const uint16_t **px, char id[13], uint32_t *seen);
// Ask the net task to fetch another photo into the buffer (the UI must not be showing it). No-op while one is
// being fetched. Never blocks.
void net_photo_want(void);
// 200 ok, 404 no photos on the aggregator, -1 unreachable, 0 not asked yet.
int net_photo_status(void);
// How many photos the aggregator has, from its X-Photos header on the last answer: 1 means asking again would bring
// the same picture. 0 none (404), -1 unknown (not asked yet, or an older aggregator without the header).
int net_photo_count(void);
// Ask the net task how many photos there are now, without fetching one: the buffer is not touched, so the UI may
// be showing it. Never blocks. (No request to /api/v1/photo, this or net_photo_want's, follows another within 10 s.)
void net_photo_probe(void);
// The buffer is there (photos on in the applied layout, and granted). After net_photo_enable(true) it can turn
// true a moment later, when the net task was busy with the buffer; a refused buffer never does.
bool net_photo_ready(void);
// Allocate or free the photo buffer (called when a layout is applied). False if it can't be had with 150 KB left.
// The first take after switching on returns the photo saved on the SD card, if there is one (photo.raw, rewritten
// at most every 6 h); switching off removes it.
bool net_photo_enable(bool on);

// Milliseconds since the last good /api/v1/astro poll (200 or 304), or -1 before the first one.
int64_t net_astro_age_ms(void);

// The WoW page's feed (/api/v1/wow), polled every every_ms (0: not at all): the page asks for once a second while
// its tab is on screen and slowly otherwise. Never blocks.
void net_wow_want(int every_ms);
// Copy the newest document into *out if it's newer than *seen. Same contract as net_panel_take; nothing is kept on
// the SD card (a live feed: silence is how "offline" shows).
bool net_wow_take(wow_t *out, uint32_t *seen);
// The last GET /api/v1/wow status: 200 ok, 404 not set up on the aggregator (or nothing posted yet), 500 unreadable,
// -1 unreachable, 0 not polled yet.
int net_wow_status(void);
// Milliseconds since the last good poll, or -1 before the first one. Add the document's own age_ms for its real age.
int64_t net_wow_age_ms(void);
