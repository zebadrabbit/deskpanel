// The WoW page (card type "wow", 4x6: the whole 800x368 tab). World of Warcraft farming stats from the bridge
// (wow/README.md), through GET /api/v1/wow, which it asks the net task to poll only while its tab is on screen.
//   top     level, zone and subzone, a state pill, the session's clock; the tile's edge beats red while in combat
//   left    the XP bar with rested XP behind it, gold earned and looted value, each with a rate;
//           every sum of money in its coins' colours: gold, silver grey, copper brown
//   combat  one tile in place of left and right: the stats, the fight's clock, the ammunition; for WOW_AFTER_MS
//           after the fight, its damage per second, damage and the XP it earned (Forever hides those in combat);
//           under them the session's fights as a graph (damage per second, the average across it) and how the
//           last one did against the one before, green for more and red for less
//   right   what's for sale in the bags: have, price each, pile value, looted this session and per hour.
//           A tap swaps it for the professions, and back: each one's level against its cap as a bar, what a lure
//           or a racial adds, and the points gained this session; yellow and "at cap" once level meets cap
//   bottom  bag space (yellow at WOW_BAGS_LOW or fewer, red when full), bag value, purse, durability (yellow at
//           WOW_DUR_WARN or under, red at WOW_DUR_BAD or under), how old the prices are
// With no fresh data for WOW_OFFLINE_MS the page dims under "WoW offline".
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "card_util.h"
#include "esp_timer.h"
#include "net.h"

#define WOW_OFFLINE_MS 5000 // the bridge posts twice a second and the panel asks once a second
#define WOW_POLL_MS    1000  // on screen
#define WOW_IDLE_POLL_MS 10000 // off screen: only to know whether the game is running (the tour asks)
#define WOW_GRACE_MS   2500 // after the tab comes on screen: time for the first answer before saying "offline"
#define WOW_BAGS_LOW   4
#define WOW_DUR_WARN   70   // percent: durability turns yellow at or under it
#define WOW_DUR_BAD    40   // ... and red
#define WOW_ROWS       8    // item rows that fit at 16 px
#define WOW_GOLD       0xe3b341
#define WOW_SILVER     0xb4bcc6
#define WOW_COPPER     0xc27c4e
#define WOW_YELLOW     0xf2cc0c // a warning: brighter than COL_WARN, which sits too near the gold
#define WOW_AFTER_MS   8000 // the fight's summary stays this long
#define WOW_AMMO_LOW   200  // the ammunition count turns yellow at or under it
#define WOW_AMMO_BAD   50   // ... and red
#define PROF_NAME_W    176  // "Leatherworking" at 20 px
#define PROF_LEVEL_W   92   // "300 / 300"
#define PROF_BONUS_W   40   // "+75", and its caption
#define PROF_GAIN_W    54   // "at cap"
#define PROF_BAR_H     14
#define LEFT_W         220
#define XP_W           (LEFT_W - 24) // the left tile's inner width: the XP bar's
#define XP_H           24

typedef struct {
    lv_obj_t *row, *name, *have, *each, *pile, *looted, *rate;
} wow_row_t;

typedef struct {
    lv_obj_t *row, *name, *fill, *level, *bonus, *gain;
    int pct; // the bar's fill as drawn: set only on a change
} prof_row_t;

static card_t *owner; // one WoW card: a second would only repeat it
static lv_obj_t *root, *message, *top;
static lv_obj_t *level, *zone, *subzone, *pill;
static lv_obj_t *xp_title, *xp_fill, *xp_rested, *xp_text, *rest_text, *clock_l, *gold, *gold_rate, *loot, *loot_rate;
static wow_row_t rows[WOW_ROWS];
static prof_row_t prof_rows[WOW_PROFS];
static lv_obj_t *bag_view, *prof_view, *prof_none; // the right tile's two views
static bool show_profs; // which one a tap chose: kept through a layout rebuild, back to the bags after a restart
static lv_obj_t *mid, *battle, *last_fight, *stats[8], *fight_title, *fight_clock, *ammo, *ammo_box, *hint, *res_dps, *res_damage, *res_xp;
static lv_obj_t *hist, *hist_title, *trend, *chart; // the session's fights: shown from the second one on
static int32_t hist_y[2][CARD_PTS];                 // the chart's lines: each fight, and the average
static int shown_fights[WOW_FIGHTS], shown_n;       // what the chart holds: it's redrawn only on a change
static bool fighting, xp_known;
static int64_t fight_us, over_us; // when the fight on show began; when it ended (0: still on, or none yet)
static long long xp0, xp_max0;    // the XP before the fight, for what it earned
static int level0;
static lv_obj_t *more, *bags, *bag_value, *purse, *dura, *prices, *mail;
static lv_timer_t *timer;
static wow_t doc;
static uint32_t seen;
static bool have_doc, was_visible, beat, stale; // stale: a document came while off screen, not drawn yet
static int64_t visible_us;

static lv_obj_t *tile(lv_obj_t *parent)
{
    lv_obj_t *t = lv_obj_create(parent);
    card_tile(t);
    lv_obj_set_clickable(t, false);
    return t;
}

// A label of a fixed width with its text against the right edge: a table cell.
static lv_obj_t *cell(lv_obj_t *parent, const lv_font_t *font, uint32_t color, int w)
{
    lv_obj_t *l = ui_label(parent, font, color);
    lv_label_set_recolor(l, true); // money: coins_text()
    lv_obj_set_width(l, w);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
    return l;
}

static void make_row(wow_row_t *r, lv_obj_t *parent, const lv_font_t *font, uint32_t text)
{
    r->row = card_plain(parent, LV_FLEX_FLOW_ROW, 6);
    lv_obj_set_size(r->row, LV_PCT(100), LV_SIZE_CONTENT);
    r->name = card_line(r->row, font, text);
    lv_obj_set_flex_grow(r->name, 1);
    r->have = cell(r->row, font, text, 40);
    r->each = cell(r->row, font, COL_DIM, 84);
    r->pile = cell(r->row, font, text == COL_DIM ? COL_DIM : WOW_GOLD, 84);
    r->looted = cell(r->row, font, COL_DIM, 48);
    r->rate = cell(r->row, font, COL_DIM, 40);
}

// A dim caption with its value after it, for the bottom strip.
static lv_obj_t *pair(lv_obj_t *parent, const char *caption, uint32_t color)
{
    lv_obj_t *p = card_plain(parent, LV_FLEX_FLOW_ROW, 6);
    lv_obj_set_size(p, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_align(p, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    ui_text(ui_label(p, font_text_14, COL_DIM), caption);
    lv_obj_t *l = ui_label(p, font_text_16, color);
    lv_label_set_recolor(l, true);
    return l;
}

// A dim caption line, then a row: the value and, after it, its dim per-hour rate.
static void figure(lv_obj_t *parent, const char *caption, const lv_font_t *font, uint32_t color, lv_obj_t **value, lv_obj_t **rate)
{
    ui_text(card_line(parent, font_text_14, COL_DIM), caption);
    lv_obj_t *r = card_plain(parent, LV_FLEX_FLOW_ROW, 8);
    lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    *value = ui_label(r, font, color);
    *rate = ui_label(r, font_text_14, COL_DIM);
    lv_label_set_recolor(*value, true);
    lv_label_set_recolor(*rate, true);
}

static void thousands(char *buf, size_t n, long long v) // 13329 -> "13.3k": the XP line is narrow
{
    if (v >= 10000) {
        snprintf(buf, n, "%.1fk", (double)v / 1000);
    } else {
        snprintf(buf, n, "%lld", v);
    }
}

// wow_coins()'s text as recolor text, each coin in its metal's colour: "#e3b341 12g# #b4bcc6 34s#".
// A minus sign stays outside, in the label's own colour.
static void coins_text(char *buf, size_t n, long long copper)
{
    char plain[24], *p = plain;
    wow_coins(plain, sizeof plain, copper);
    int o = snprintf(buf, n, "%s", *p == '-' ? "-" : "");
    p += *p == '-';
    while (*p && o < (int)n) {
        int len = (int)strcspn(p, " ");
        char unit = p[len - 1];
        o += snprintf(buf + o, n - o, "%s#%06x %.*s#", o > 1 ? " " : "",
                      (unsigned)(unit == 'g' ? WOW_GOLD : unit == 's' ? WOW_SILVER : WOW_COPPER), len, p);
        p += len + (p[len] == ' ');
    }
}

static void coins_or_dash(lv_obj_t *l, long long copper)
{
    char b[64] = "\xe2\x80\x94"; // an em dash: no price
    if (copper != WOW_NONE) {
        coins_text(b, sizeof b, copper);
    }
    ui_text(l, b);
}

static void rate_text(lv_obj_t *l, long long per_hour, bool has)
{
    char b[80] = "", c[64];
    if (has) {
        coins_text(c, sizeof c, per_hour);
        snprintf(b, sizeof b, "%s/hr", c);
    }
    ui_text(l, b);
}

static void set_width(lv_obj_t *o, int w) // only on a change: every set is a redraw
{
    if (lv_obj_get_width(o) != w) {
        lv_obj_set_width(o, w);
    }
}

static void render(void)
{
    char b[96], c[64], d[24];
    snprintf(b, sizeof b, "%d", doc.level);
    ui_text(level, b);
    ui_text(zone, doc.zone);
    b[0] = '\0';
    if (doc.subzone[0]) {
        snprintf(b, sizeof b, "\xc2\xb7 %s", doc.subzone); // "· Gadgetzan"
    }
    ui_text(subzone, b);
    const char *state = doc.dead ? "dead" : doc.combat ? "in combat" : doc.flying ? "flying" : doc.mounted ? "mounted" : doc.resting ? "resting" : "";
    ui_text(pill, state);
    card_color(pill, LV_STYLE_BG_COLOR, LV_PART_MAIN, doc.combat || doc.dead ? COL_BAD : COL_EDGE);
    card_color(pill, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, doc.combat || doc.dead ? COL_TEXT : COL_DIM);
    if (state[0]) {
        lv_obj_set_hidden(pill, false);
    } else {
        lv_obj_set_hidden(pill, true);
    }

    long long max = doc.xp_max > 0 ? doc.xp_max : 1;
    long long with_rest = doc.xp + doc.rested > max ? max : doc.xp + doc.rested;
    snprintf(b, sizeof b, "XP \xc2\xb7 %d%%", (int)(doc.xp * 100 / max));
    ui_text(xp_title, b);
    set_width(xp_fill, (int)(doc.xp * XP_W / max));
    set_width(xp_rested, (int)(with_rest * XP_W / max));
    thousands(c, sizeof c, doc.xp);
    thousands(d, sizeof d, doc.xp_max);
    snprintf(b, sizeof b, "%s / %s", c, d);
    ui_text(xp_text, b);
    b[0] = '\0';
    if (doc.rested > 0) {
        thousands(c, sizeof c, doc.rested);
        snprintf(b, sizeof b, "rested %s", c);
    }
    ui_text(rest_text, b);

    b[0] = '\0';
    if (doc.dps > 0) {
        snprintf(b, sizeof b, "last fight %d dps", doc.dps);
    }
    ui_text(last_fight, b);
    for (int i = 0; i < 8; i++) {
        if (i == 6) {
            snprintf(b, sizeof b, "%.1f%%", (double)doc.crit);
        } else {
            snprintf(b, sizeof b, "%d", i < 5 ? doc.stats[i] : i == 5 ? doc.attack_power : doc.armor);
        }
        ui_text(stats[i], b);
    }
    if (doc.nfights != shown_n || memcmp(doc.fights, shown_fights, sizeof shown_fights)) {
        shown_n = doc.nfights;
        memcpy(shown_fights, doc.fights, sizeof shown_fights);
        int n = doc.nfights, peak = 0, low = n ? doc.fights[0] : 0;
        long long sum = 0;
        for (int i = 0; i < n; i++) {
            sum += doc.fights[i];
            peak = doc.fights[i] > peak ? doc.fights[i] : peak;
            low = doc.fights[i] < low ? doc.fights[i] : low;
        }
        int span = peak > low ? peak - low : 1;
        lv_obj_set_hidden(hist, n < 2); // one fight is a dot, and has nothing to be compared with
        if (n >= 2) {
            int avg = (int)(sum / n), d = doc.fights[n - 1] - doc.fights[n - 2];
            for (int i = 0; i < CARD_PTS; i++) { // the weakest fight at 4 of the plot's 63, the best at 60: the changes show
                hist_y[0][i] = i < n ? 4 + (int32_t)((long long)(doc.fights[i] - low) * 56 / span) : LV_CHART_POINT_NONE;
                hist_y[1][i] = i < n ? 4 + (int32_t)((long long)(avg - low) * 56 / span) : LV_CHART_POINT_NONE;
            }
            lv_chart_set_point_count(chart, n); // the fights so far across the whole width
            lv_chart_refresh(chart);
            snprintf(b, sizeof b, "DPS, last %d fights \xc2\xb7 average %d", n, avg);
            ui_text(hist_title, b);
            snprintf(b, sizeof b, "last fight %+d dps", d);
            ui_text(trend, b);
            card_color(trend, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, d > 0 ? COL_OK : d < 0 ? COL_BAD : COL_DIM);
        }
    }
    lv_obj_set_hidden(ammo_box, doc.ammo == WOW_NONE); // no ammunition slot, or nothing in it
    snprintf(b, sizeof b, "%d", doc.ammo);
    ui_text(ammo, b);
    card_color(ammo, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, doc.ammo <= WOW_AMMO_BAD ? COL_BAD : doc.ammo <= WOW_AMMO_LOW ? WOW_YELLOW : COL_OK);

    snprintf(b, sizeof b, "%d:%02d:%02d%s", doc.seconds / 3600, doc.seconds / 60 % 60, doc.seconds % 60, doc.paused ? " paused" : "");
    ui_text(clock_l, b);
    coins_text(c, sizeof c, doc.gold);
    snprintf(b, sizeof b, "%s%s", doc.gold > 0 ? "+" : "", c);
    ui_text(gold, b); // the sign in green or red, the coins in their own colours
    card_color(gold, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, doc.gold > 0 ? COL_OK : doc.gold < 0 ? COL_BAD : COL_TEXT);
    rate_text(gold_rate, doc.gold_per_hour, doc.has_rate);
    coins_or_dash(loot, doc.loot_value);
    rate_text(loot_rate, doc.loot_per_hour, doc.has_rate && doc.loot_per_hour != WOW_NONE);

    for (int i = 0; i < WOW_ROWS; i++) {
        wow_row_t *r = &rows[i];
        const wow_item_t *it = &doc.items[i];
        if (i >= doc.nitems) {
            lv_obj_set_hidden(r->row, true);
            continue;
        }
        lv_obj_set_hidden(r->row, false);
        ui_text(r->name, it->name);
        snprintf(b, sizeof b, "%d", it->bag);
        ui_text(r->have, b);
        coins_or_dash(r->each, it->price);
        coins_or_dash(r->pile, it->value);
        b[0] = '\0';
        if (it->looted) {
            snprintf(b, sizeof b, "+%d", it->looted);
        }
        ui_text(r->looted, b);
        b[0] = '\0';
        if (it->per_hour > 0) {
            snprintf(b, sizeof b, "%.*f", it->per_hour < 10 ? 1 : 0, (double)it->per_hour);
        }
        ui_text(r->rate, b);
    }
    int hidden = doc.more_items + (doc.nitems > WOW_ROWS ? doc.nitems - WOW_ROWS : 0);
    b[0] = '\0';
    if (doc.nitems == 0) {
        snprintf(b, sizeof b, "Nothing to sell in the bags");
    } else if (hidden) {
        snprintf(b, sizeof b, "and %d more kinds", hidden);
    }
    ui_text(more, b);

    for (int i = 0; i < WOW_PROFS; i++) {
        prof_row_t *r = &prof_rows[i];
        const wow_prof_t *p = &doc.profs[i];
        lv_obj_set_hidden(r->row, i >= doc.nprofs);
        if (i >= doc.nprofs) {
            continue;
        }
        // A cap for training can't be told from the last one: a finished profession reads "at cap" too.
        bool capped = p->max > 0 && p->rank >= p->max;
        int pct = capped ? 100 : p->max > 0 ? p->rank * 100 / p->max : 0;
        ui_text(r->name, p->name);
        if (pct != r->pct) {
            r->pct = pct;
            lv_obj_set_width(r->fill, LV_PCT(pct));
        }
        card_color(r->fill, LV_STYLE_BG_COLOR, LV_PART_MAIN, capped ? WOW_YELLOW : COL_ACCENT);
        snprintf(b, sizeof b, "%d / %d", p->rank, p->max);
        ui_text(r->level, b);
        card_color(r->level, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, capped ? WOW_YELLOW : COL_TEXT);
        b[0] = '\0';
        if (p->bonus > 0) {
            snprintf(b, sizeof b, "+%d", p->bonus);
        }
        ui_text(r->bonus, b);
        b[0] = '\0';
        if (capped) {
            snprintf(b, sizeof b, "at cap");
        } else if (p->gained > 0) {
            snprintf(b, sizeof b, "+%d", p->gained);
        }
        ui_text(r->gain, b);
        card_color(r->gain, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, capped ? WOW_YELLOW : COL_OK);
    }
    lv_obj_set_hidden(prof_none, doc.nprofs > 0);

    snprintf(b, sizeof b, "%d / %d free", doc.bag_free, doc.bag_total);
    ui_text(bags, b);
    card_color(bags, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, doc.bag_free <= 0 ? COL_BAD : doc.bag_free <= WOW_BAGS_LOW ? WOW_YELLOW : COL_TEXT);
    coins_or_dash(bag_value, doc.bag_value);
    coins_or_dash(purse, doc.money);
    snprintf(b, sizeof b, "\xe2\x80\x94");
    if (doc.durability != WOW_NONE) {
        snprintf(b, sizeof b, "%d%%", doc.durability);
    }
    ui_text(dura, b);
    card_color(dura, LV_STYLE_TEXT_COLOR, LV_PART_MAIN,
               doc.durability == WOW_NONE || doc.durability > WOW_DUR_WARN ? COL_TEXT : doc.durability > WOW_DUR_BAD ? WOW_YELLOW : COL_BAD);
    b[0] = '\0';
    if (doc.prices_as_of > 0) {
        time_t t = (time_t)doc.prices_as_of;
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(c, sizeof c, "%I:%M %p", &tm);
        snprintf(b, sizeof b, "prices as of %s", c[0] == '0' ? c + 1 : c);
    }
    ui_text(prices, b);
    lv_obj_set_hidden(mail, !doc.mail);
}

// A new document: when the fight began and ended, and the XP from before it.
static void track(int64_t now)
{
    if (doc.combat && !fighting) {
        fight_us = now;
        over_us = 0;
    } else if (!doc.combat && fighting) {
        over_us = now;
    }
    fighting = doc.combat;
    if (!doc.combat && !(over_us && now - over_us < WOW_AFTER_MS * 1000LL)) {
        xp0 = doc.xp;
        xp_max0 = doc.xp_max;
        level0 = doc.level;
        xp_known = true;
    }
}

// The combat tile, in place of the two farming tiles while fighting and for WOW_AFTER_MS after.
static void battle_draw(int64_t now)
{
    bool after = !doc.combat && over_us && now - over_us < WOW_AFTER_MS * 1000LL;
    bool on = doc.combat || after;
    lv_obj_set_hidden(mid, on);
    lv_obj_set_hidden(battle, !on);
    if (!on) {
        return;
    }
    char b[96], c[24];
    int secs = (int)(((after ? over_us : now) - fight_us) / 1000000);
    snprintf(b, sizeof b, "%d:%02d", secs / 60, secs % 60);
    ui_text(fight_clock, b);
    ui_text(fight_title, after ? "Fight over" : "Fight");
    card_color(fight_clock, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, after ? COL_TEXT : COL_BAD);
    // The client hides the damage meter until the fight is over: a hint meanwhile, the figures after.
    lv_obj_set_hidden(hint, after);
    b[0] = '\0';
    if (after && doc.dps > 0) {
        snprintf(b, sizeof b, "%d dps", doc.dps);
    }
    ui_text(res_dps, b);
    lv_obj_set_hidden(res_dps, !b[0]);
    if (b[0]) {
        thousands(c, sizeof c, doc.damage);
        snprintf(b, sizeof b, "%s damage", c);
    }
    ui_text(res_damage, b);
    lv_obj_set_hidden(res_damage, !b[0]);
    long long earned = doc.level == level0 ? doc.xp - xp0 : xp_max0 - xp0 + doc.xp;
    b[0] = '\0';
    if (after && xp_known && earned > 0) {
        thousands(c, sizeof c, earned);
        snprintf(b, sizeof b, "+%s XP", c);
    }
    ui_text(res_xp, b);
    lv_obj_set_hidden(res_xp, !b[0]);
}

// A dim caption over a figure in the largest type.
static lv_obj_t *big(lv_obj_t *parent, lv_obj_t **caption)
{
    lv_obj_t *box = card_plain(parent, LV_FLEX_FLOW_COLUMN, 0);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    *caption = ui_label(box, font_text_17, COL_DIM);
    return ui_label(box, font_text_48, COL_TEXT);
}

// A tap on the right tile: the bags list, or the professions.
static void on_swap(lv_event_t *e)
{
    show_profs = !show_profs;
    lv_obj_set_hidden(bag_view, show_profs);
    lv_obj_set_hidden(prof_view, !show_profs);
}

bool card_wow_online(void)
{
    int64_t age = net_wow_age_ms();
    // Off screen the feed is polled slowly, and just back on screen the first fast answer is still on its way.
    bool settled = was_visible && esp_timer_get_time() - visible_us >= WOW_GRACE_MS * 1000LL;
    return owner && have_doc && age >= 0 && age + doc.age_ms <= WOW_OFFLINE_MS + (settled ? 0 : WOW_IDLE_POLL_MS);
}

bool card_wow_sticky(void) { return card_wow_online() && doc.sticky; }

static void tick(lv_timer_t *t)
{
    int64_t now = esp_timer_get_time();
    bool visible = lv_obj_is_visible(root);
    if (visible != was_visible) { // once a second only while the tab is on screen
        was_visible = visible;
        visible_us = now;
        net_wow_want(visible ? WOW_POLL_MS : WOW_IDLE_POLL_MS);
    }
    if (net_wow_take(&doc, &seen)) {
        have_doc = stale = true;
        track(now);
    }
    if (!visible) {
        return;
    }
    if (stale) {
        stale = false;
        render();
    }
    battle_draw(now);
    int64_t age = net_wow_age_ms();
    bool fresh = have_doc && age >= 0 && age + doc.age_ms <= WOW_OFFLINE_MS;
    if (!fresh && now - visible_us < WOW_GRACE_MS * 1000LL) {
        return; // just came on screen: the first answer is on its way
    }
    const char *text = fresh ? "" : have_doc ? "WoW offline" : net_wow_status() == 404 ? "WoW offline\nNothing from the bridge yet" : "WoW offline";
    ui_text(message, text);
    lv_opa_t plate = text[0] ? LV_OPA_COVER : LV_OPA_TRANSP; // no plate with nothing to say
    if (lv_obj_get_style_bg_opa(message, 0) != plate) {
        lv_obj_set_style_bg_opa(message, plate, 0);
    }
    lv_opa_t opa = fresh ? LV_OPA_COVER : have_doc ? LV_OPA_30 : LV_OPA_TRANSP;
    if (lv_obj_get_style_opa(root, 0) != opa) {
        lv_obj_set_style_opa(root, opa, 0);
    }
    // In combat the top tile's edge beats red, one step a tick: an animation would redraw 30 times a second.
    beat = fresh && doc.combat && !beat;
    card_edge(top, beat ? COL_BAD : fresh && doc.combat ? 0x7a2a26 : COL_EDGE);
}

static void create(card_t *c)
{
    if (owner) {
        ui_text(card_note(c), "already on another tab");
        return;
    }
    owner = c;
    have_doc = was_visible = beat = stale = fighting = xp_known = false;
    shown_n = -1;
    over_us = 0;
    net_wow_want(WOW_IDLE_POLL_MS);
    seen = 0;
    lv_obj_t *parent = c->box;
    lv_obj_set_style_pad_all(parent, 8, 0);
    lv_obj_set_scrollable(parent, false);
    root = card_plain(parent, LV_FLEX_FLOW_COLUMN, 6);
    lv_obj_set_size(root, LV_PCT(100), LV_PCT(100));

    top = tile(root);
    lv_obj_set_size(top, LV_PCT(100), 48);
    lv_obj_set_flex_flow(top, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(top, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(top, 0, 0);
    lv_obj_set_style_pad_hor(top, 14, 0);
    lv_obj_set_style_pad_gap(top, 12, 0);
    level = ui_label(top, font_num_28, COL_ACCENT);
    zone = ui_label(top, font_text_20, COL_TEXT);
    subzone = card_line(top, font_text_20, COL_DIM);
    lv_obj_set_flex_grow(subzone, 1);
    pill = ui_pill(top, COL_EDGE);
    mail = ui_label(top, &lv_font_montserrat_28, COL_ACCENT); // the minimap envelope: auction sales land here
    ui_text(mail, LV_SYMBOL_ENVELOPE);
    lv_obj_set_hidden(mail, true);
    clock_l = ui_label(top, font_num_28, COL_TEXT);

    mid = card_plain(root, LV_FLEX_FLOW_ROW, 6);
    lv_obj_set_width(mid, LV_PCT(100));
    lv_obj_set_flex_grow(mid, 1);

    lv_obj_t *left = tile(mid);
    lv_obj_set_size(left, LEFT_W, LV_PCT(100));
    lv_obj_set_style_pad_gap(left, 4, 0);
    xp_title = card_line(left, font_text_22, COL_TEXT);
    lv_obj_t *bar = lv_obj_create(left); // rested XP behind the XP: two fills in one track
    lv_obj_remove_style_all(bar);
    lv_obj_set_size(bar, XP_W, XP_H);
    lv_obj_set_style_bg_color(bar, lv_color_hex(COL_EDGE), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(bar, 8, 0);
    lv_obj_set_style_clip_corner(bar, true, 0);
    lv_obj_set_clickable(bar, false);
    xp_rested = lv_obj_create(bar);
    xp_fill = lv_obj_create(bar);
    for (int i = 0; i < 2; i++) {
        lv_obj_t *f = i ? xp_fill : xp_rested;
        lv_obj_remove_style_all(f);
        lv_obj_set_size(f, 0, XP_H);
        lv_obj_set_style_bg_color(f, lv_color_hex(i ? COL_VIOLET : COL_ACCENT), 0);
        lv_obj_set_style_bg_opa(f, i ? LV_OPA_COVER : LV_OPA_50, 0);
        lv_obj_set_clickable(f, false);
    }
    xp_text = card_line(left, font_text_22, COL_TEXT);
    rest_text = card_line(left, font_text_17, COL_ACCENT); // the rested fill's colour
    figure(left, "Gold earned", font_text_22, COL_TEXT, &gold, &gold_rate);
    figure(left, "Looted value", font_text_22, WOW_GOLD, &loot, &loot_rate);
    last_fight = card_line(left, font_text_14, COL_DIM);

    lv_obj_t *right = tile(mid);
    lv_obj_set_height(right, LV_PCT(100));
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_clickable(right, true); // nothing inside it is: a tap anywhere on it swaps its views
    lv_obj_add_event_cb(right, on_swap, LV_EVENT_SHORT_CLICKED, NULL);
    bag_view = card_plain(right, LV_FLEX_FLOW_COLUMN, 3);
    lv_obj_set_size(bag_view, LV_PCT(100), LV_SIZE_CONTENT);
    wow_row_t head;
    make_row(&head, bag_view, font_text_12, COL_DIM);
    ui_text(head.name, "In your bags");
    ui_text(head.have, "have");
    ui_text(head.each, "each");
    ui_text(head.pile, "pile");
    ui_text(head.looted, "looted");
    ui_text(head.rate, "/hr");
    for (int i = 0; i < WOW_ROWS; i++) {
        make_row(&rows[i], bag_view, font_text_16, COL_TEXT);
        lv_obj_set_hidden(rows[i].row, true);
    }
    more = card_line(bag_view, font_text_12, COL_DIM);

    prof_view = card_plain(right, LV_FLEX_FLOW_COLUMN, 6);
    lv_obj_set_size(prof_view, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_t *prof_head = card_plain(prof_view, LV_FLEX_FLOW_ROW, 8);
    lv_obj_set_size(prof_head, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_t *prof_title = card_line(prof_head, font_text_12, COL_DIM);
    lv_obj_set_flex_grow(prof_title, 1);
    ui_text(prof_title, "Professions");
    ui_text(cell(prof_head, font_text_12, COL_DIM, PROF_LEVEL_W), "level");
    ui_text(cell(prof_head, font_text_12, COL_DIM, PROF_BONUS_W), "bonus");
    ui_text(cell(prof_head, font_text_12, COL_DIM, PROF_GAIN_W), "session");
    prof_none = card_line(prof_view, font_text_16, COL_DIM);
    ui_text(prof_none, "No professions yet");
    for (int i = 0; i < WOW_PROFS; i++) {
        prof_row_t *r = &prof_rows[i];
        r->row = card_plain(prof_view, LV_FLEX_FLOW_ROW, 8);
        lv_obj_set_size(r->row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_align(r->row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        r->name = card_line(r->row, font_text_20, COL_TEXT);
        lv_obj_set_width(r->name, PROF_NAME_W);
        lv_obj_t *track = lv_obj_create(r->row); // the level against its cap
        lv_obj_remove_style_all(track);
        lv_obj_set_height(track, PROF_BAR_H);
        lv_obj_set_flex_grow(track, 1);
        lv_obj_set_style_bg_color(track, lv_color_hex(COL_EDGE), 0);
        lv_obj_set_style_bg_opa(track, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(track, PROF_BAR_H / 2, 0);
        lv_obj_set_style_clip_corner(track, true, 0);
        lv_obj_set_clickable(track, false);
        r->fill = lv_obj_create(track);
        lv_obj_remove_style_all(r->fill);
        lv_obj_set_size(r->fill, 0, PROF_BAR_H);
        lv_obj_set_style_bg_color(r->fill, lv_color_hex(COL_ACCENT), 0);
        lv_obj_set_style_bg_opa(r->fill, LV_OPA_COVER, 0);
        lv_obj_set_clickable(r->fill, false);
        r->pct = 0;
        r->level = cell(r->row, font_text_20, COL_TEXT, PROF_LEVEL_W);
        r->bonus = cell(r->row, font_text_16, COL_OK, PROF_BONUS_W);
        r->gain = cell(r->row, font_text_16, COL_OK, PROF_GAIN_W);
        lv_obj_set_hidden(r->row, true);
    }
    ui_text(card_line(prof_view, font_text_12, COL_DIM), "tap for the bags");
    lv_obj_set_hidden(bag_view, show_profs);
    lv_obj_set_hidden(prof_view, !show_profs);

    battle = tile(root);
    lv_obj_set_width(battle, LV_PCT(100));
    lv_obj_set_flex_grow(battle, 1);
    lv_obj_set_flex_flow(battle, LV_FLEX_FLOW_ROW);
    lv_obj_set_style_pad_gap(battle, 30, 0);
    lv_obj_set_hidden(battle, true);
    lv_obj_t *col = card_plain(battle, LV_FLEX_FLOW_COLUMN, 2);
    lv_obj_set_size(col, 170, LV_SIZE_CONTENT);
    static const char *const captions[8] = {"Strength", "Agility", "Stamina", "Intellect", "Spirit", "Attack", "Crit", "Armor"};
    for (int i = 0; i < 8; i++) {
        lv_obj_t *r = card_plain(col, LV_FLEX_FLOW_ROW, 0);
        lv_obj_set_size(r, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_set_flex_align(r, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        lv_obj_t *cap = ui_label(r, font_text_16, COL_DIM);
        lv_obj_set_width(cap, 96);
        ui_text(cap, captions[i]);
        // the five stats in the page's blue; attack red, crit gold, armor green
        stats[i] = ui_label(r, font_text_20, i < 5 ? COL_ACCENT : i == 5 ? COL_BAD : i == 6 ? WOW_GOLD : COL_OK);
    }
    lv_obj_t *side = card_plain(battle, LV_FLEX_FLOW_COLUMN, 10);
    lv_obj_set_height(side, LV_SIZE_CONTENT);
    lv_obj_set_flex_grow(side, 1);
    lv_obj_t *bigs = card_plain(side, LV_FLEX_FLOW_ROW, 70);
    lv_obj_set_size(bigs, LV_PCT(100), LV_SIZE_CONTENT);
    fight_clock = big(bigs, &fight_title);
    lv_obj_t *cap;
    ammo = big(bigs, &cap);
    ui_text(cap, "Ammo");
    ammo_box = lv_obj_get_parent(ammo);
    hint = card_line(side, font_text_17, COL_DIM);
    ui_text(hint, "damage per second shows when the fight ends");
    lv_obj_t *res = card_plain(side, LV_FLEX_FLOW_ROW, 36);
    lv_obj_set_size(res, LV_PCT(100), LV_SIZE_CONTENT);
    res_dps = ui_label(res, font_num_28, COL_BAD);
    res_damage = ui_label(res, font_num_28, COL_TEXT);
    res_xp = ui_label(res, font_num_28, COL_VIOLET);
    hist = card_plain(side, LV_FLEX_FLOW_COLUMN, 4);
    lv_obj_set_size(hist, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_hidden(hist, true);
    lv_obj_t *cap_row = card_head(hist);
    hist_title = card_line(cap_row, font_text_14, COL_DIM);
    lv_obj_set_flex_grow(hist_title, 1);
    trend = ui_label(cap_row, font_text_17, COL_DIM);
    chart = card_plot(hist, hist_y, 2);
    lv_obj_set_flex_grow(chart, 0);
    lv_obj_set_height(chart, 72); // what the figures above leave of the tile

    lv_obj_t *foot = tile(root);
    lv_obj_set_size(foot, LV_PCT(100), 40);
    lv_obj_set_flex_flow(foot, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(foot, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_ver(foot, 0, 0);
    lv_obj_set_style_pad_hor(foot, 14, 0);
    lv_obj_set_style_pad_gap(foot, 20, 0);
    bags = pair(foot, "Bags", COL_TEXT);
    bag_value = pair(foot, "Bag value", WOW_GOLD);
    purse = pair(foot, "Purse", WOW_GOLD);
    dura = pair(foot, "Durability", COL_TEXT);
    prices = ui_label(foot, font_text_14, COL_DIM);
    lv_obj_set_flex_grow(prices, 1);
    lv_obj_set_style_text_align(prices, LV_TEXT_ALIGN_RIGHT, 0);
    lv_label_set_long_mode(prices, LV_LABEL_LONG_MODE_CLIP);

    lv_obj_set_style_opa(root, LV_OPA_TRANSP, 0); // nothing to show until the first document
    message = ui_label(parent, &lv_font_montserrat_28, COL_TEXT);
    lv_obj_set_style_text_align(message, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_bg_color(message, lv_color_hex(COL_BG), 0); // a plate, so it reads over the dimmed page
    lv_obj_set_style_radius(message, 10, 0);
    lv_obj_set_style_pad_hor(message, 18, 0);
    lv_obj_set_style_pad_ver(message, 10, 0);
    lv_obj_center(message);

    timer = lv_timer_create(tick, 250, NULL);
}

static void destroy(card_t *c)
{
    if (owner == c) { // ui.c deletes the objects next
        lv_timer_delete(timer);
        net_wow_want(0);
        owner = NULL;
    }
}

const card_type_t card_wow = {"wow", create, NULL, destroy, NULL};
