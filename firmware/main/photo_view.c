// The Photos step's view. One 800x480 picture lives in the net task's buffer (net_photo_*): this view shows it,
// and only asks for another (net_photo_want) once it has stopped drawing the one it had, so a download never
// overwrites a picture on screen. Changing photo is therefore photo -> dark -> the new photo, never a crossfade.
//
// Fades without a full-screen layer: a style opa on the view would make LVGL render all 800x480 through a layer
// each frame. Instead the view's background, the picture (image opa, blended straight from the buffer) and the
// small clock box fade together (level()).
#include "photo_view.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "astro_view.h"
#include "net.h"
#include "page.h"

#define FADE_MS  600
#define ASK_MS   30000  // without a photo (none yet, aggregator down, 404): ask again this often
#define GAP_MS   10000  // a photo stays at least this long: never a fetch within 10 s of the last
#define PROBE_MS 600000 // the aggregator has one photo: it stays up, and every 10 min the panel asks whether there are more

static lv_obj_t *view, *img, *box, *t_time, *t_ampm, *t_date;
static lv_image_dsc_t dsc;
static lv_obj_t *covered[8]; // the screen's children under the open view that it hid (as astro_view.c)
static int ncovered;
static bool enabled, opened, have, used; // used: the photo it has was on screen since it was taken
static bool asked;
static uint32_t seen, asked_at, probed_at;
static char id[13];
static int32_t whole, pic; // 0..255: the view's fade, and the picture's within it (their anims' vars too)

static void level(void)
{
    lv_opa_t v = (lv_opa_t)whole, p = (lv_opa_t)(whole * pic / 255);
    if (lv_obj_get_style_bg_opa(view, 0) != v) {
        lv_obj_set_style_bg_opa(view, v, 0);
    }
    if (lv_obj_get_style_opa(box, 0) != v) {
        lv_obj_set_style_opa(box, v, 0);
    }
    if (lv_obj_get_style_image_opa(img, 0) != p) {
        lv_obj_set_style_image_opa(img, p, 0);
    }
}

static void set_level(void *var, int32_t v)
{
    *(int32_t *)var = v;
    level();
}

static void fade(int32_t *var, int32_t to, lv_anim_completed_cb_t done)
{
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, var);
    lv_anim_set_exec_cb(&a, set_level);
    lv_anim_set_values(&a, *var, to);
    lv_anim_set_duration(&a, FADE_MS);
    lv_anim_set_completed_cb(&a, done);
    lv_anim_start(&a);
}

static void ask(void)
{
    net_photo_want();
    asked = true;
    asked_at = probed_at = lv_tick_get(); // (its answer brings the count too)
}

// The photo is off the screen for good: forget it and ask for another, so the next showing is a different one.
static void drop(lv_anim_t *a)
{
    LV_UNUSED(a);
    have = used = false;
    lv_obj_set_hidden(img, true);
    ask();
}

// Is the photo it has to stay? Yes while the aggregator has only this one (another fetch would bring it again: no
// fade to dark, no download; every PROBE_MS it asks for the count alone, so a second upload is noticed), and for
// GAP_MS after the last fetch.
static bool keep(void)
{
    if (net_photo_count() == 1) {
        if (lv_tick_elaps(probed_at) >= PROBE_MS) {
            probed_at = lv_tick_get();
            net_photo_probe();
        }
        return true;
    }
    return lv_tick_elaps(asked_at) < GAP_MS;
}

static void hide(lv_anim_t *a)
{
    LV_UNUSED(a);
    lv_obj_set_hidden(view, true);
    whole = 0;
    if (used && !keep()) {
        drop(NULL);
    }
}

// Fully open: the clock, if the tour came from it, closes underneath (unseen), and the screen's children below
// this view are hidden so their own updates stop repainting it. uncover() shows exactly those again.
static void cover(lv_anim_t *a)
{
    LV_UNUSED(a);
    if (astro_view_is_open()) {
        astro_view_close(false);
    }
    lv_obj_t *scr = lv_obj_get_parent(view);
    for (int32_t i = 0; i < lv_obj_get_index(view) && ncovered < 8; i++) {
        lv_obj_t *c = lv_obj_get_child(scr, i);
        if (!lv_obj_is_hidden(c)) {
            lv_obj_set_hidden(c, true);
            covered[ncovered++] = c;
        }
    }
}

static void uncover(void)
{
    while (ncovered) {
        lv_obj_set_hidden(covered[--ncovered], false);
    }
}

static void stop_fades(void)
{
    lv_anim_delete(&whole, set_level);
    lv_anim_delete(&pic, set_level);
}

void photo_view_open(bool animate)
{
    bool was_hidden = lv_obj_is_hidden(view);
    opened = true;
    stop_fades();
    used = have;
    static bool logged;
    if (have && !logged) { // once: the memory picture with a photo on screen
        logged = true;
        net_log_heap("photos first shown");
    }
    pic = have ? 255 : 0;
    lv_obj_set_hidden(img, !have);
    lv_obj_set_hidden(view, false);
    whole = was_hidden ? 0 : whole;
    if (animate) {
        level();
        fade(&whole, 255, cover);
    } else {
        whole = 255;
        level();
        cover(NULL);
    }
}

void photo_view_close(bool animate)
{
    opened = false;
    uncover(); // first: a fade-out shows them through
    stop_fades();
    if (animate && !lv_obj_is_hidden(view)) {
        fade(&whole, 0, hide);
    } else {
        hide(NULL);
    }
}

bool photo_view_is_open(void) { return opened; }
bool photo_view_has(void) { return enabled && have; }
const char *photo_view_id(void) { return have ? id : ""; }

void photo_view_next(void)
{
    if (opened && used && !lv_anim_get(&pic, set_level) && !keep()) {
        fade(&pic, 0, drop);
    }
}

void photo_view_enable(bool on)
{
    enabled = on;
    if (!on) { // the buffer is going: nothing of it may be drawn again
        stop_fades();
        opened = false;
        uncover();
        lv_obj_set_hidden(view, true);
        lv_obj_set_hidden(img, true);
        have = used = asked = false;
        whole = 0;
    }
}

static void clock_text(void)
{
    char t[16] = "--:--", ap[8] = "", d[48] = "";
    if (net_status().time_ok) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(t, sizeof t, "%I:%M", &tm);
        strftime(ap, sizeof ap, "%p", &tm);
        strftime(d, sizeof d, "%A, %B ", &tm);
        snprintf(d + strlen(d), sizeof d - strlen(d), "%d", tm.tm_mday); // no leading zero or space
    }
    ui_text(t_time, t[0] == '0' ? t + 1 : t);
    ui_text(t_ampm, ap);
    ui_text(t_date, d);
}

void photo_view_tick(void)
{
    if (!enabled) {
        return;
    }
    const uint16_t *px;
    if (net_photo_take(&px, id, &seen)) {
        dsc.data = (const uint8_t *)px;
        lv_image_set_src(img, &dsc);
        have = true;
        if (opened) { // it was waiting on dark: the new photo fades in
            used = true;
            lv_anim_delete(&pic, set_level);
            pic = 0;
            level();
            lv_obj_set_hidden(img, false);
            fade(&pic, 255, NULL);
        }
    }
    if (!have && (!asked || lv_tick_elaps(asked_at) >= ASK_MS)) {
        ask(); // (a no-op while one is on its way)
    }
    if (opened) {
        clock_text();
    }
}

// Outside the tour nothing opens it, and during the tour ui.c's catcher takes the touch; should a tap still land
// here, it closes the view and presses nothing underneath.
static void on_tap(lv_event_t *e) { photo_view_close(true); }

static lv_obj_t *plain(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_scrollable(o, false);
    lv_obj_set_clickable(o, false);
    return o;
}

void photo_view_init(lv_obj_t *screen)
{
    view = plain(screen);
    lv_obj_set_size(view, LV_PCT(100), LV_PCT(100));
    lv_obj_set_clickable(view, true);
    lv_obj_add_event_cb(view, on_tap, LV_EVENT_CLICKED, NULL);
    lv_obj_set_style_bg_color(view, lv_color_hex(COL_BG), 0);
    lv_obj_set_hidden(view, true);

    dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
    dsc.header.cf = LV_COLOR_FORMAT_RGB565;
    dsc.header.w = 800;
    dsc.header.h = 480;
    dsc.header.stride = 800 * 2;
    dsc.data_size = 800 * 480 * 2;
    img = lv_image_create(view);
    lv_obj_set_pos(img, 0, 0);
    lv_obj_set_hidden(img, true);

    // The clock, bottom-left, on a soft dark scrim so it reads over any picture: the time at the astronomical clock's
    // 72 px with AM/PM beside it, the date beneath.
    box = plain(view);
    lv_obj_set_size(box, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_align(box, LV_ALIGN_BOTTOM_LEFT, 24, -24);
    lv_obj_set_style_bg_color(box, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(box, 165, 0);
    lv_obj_set_style_radius(box, 18, 0);
    lv_obj_set_style_pad_hor(box, 22, 0);
    lv_obj_set_style_pad_top(box, 6, 0);
    lv_obj_set_style_pad_bottom(box, 14, 0);
    lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
    lv_obj_t *row = plain(box);
    lv_obj_set_size(row, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_column(row, 8, 0);
    t_time = ui_label(row, astro_view_font72(), COL_TEXT);
    t_ampm = ui_label(row, font_text_22, 0xc9d1d9);
    lv_obj_set_style_pad_bottom(t_ampm, 16, 0); // onto the time's baseline
    t_date = ui_label(box, font_text_22, 0xc9d1d9);
    clock_text();
    level();
}
