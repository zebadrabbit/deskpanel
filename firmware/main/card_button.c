// Button card (1x1, 2x1, 1x2, 2x2): runs a named action on the desk's PC, through the PC's Companion and the
// aggregator. An icon and the title, on taller tiles the action's state text under it ("muted", a track's
// title). Lit in the accent colour while its action is "on". Dim while the PC is away or doesn't know the
// action: a press then only says so. The press's answer comes back through card_light.c's reader
// (card_button_result). The panel sends the card's id and nothing else: what it runs is set on the PC.
#include <stdlib.h>
#include <string.h>

#include "card_util.h"
#include "net.h"

typedef struct button {
    struct button *next; // every button card on screen
    card_t *c;
    lv_obj_t *icon, *title, *sub;
    bool ready, stateful;
    char why[24]; // not ready: the aggregator's reason ("PC offline", "no such action")
} button_t;

static button_t *buttons;

// The aggregator's buttonIcons (companion.go), each with the built-in font's symbol for it.
static const struct { const char *name, *sym; } icons[] = {
    {"launch", LV_SYMBOL_UPLOAD}, {"play", LV_SYMBOL_PLAY}, {"pause", LV_SYMBOL_PAUSE}, {"next", LV_SYMBOL_NEXT},
    {"previous", LV_SYMBOL_PREV}, {"stop", LV_SYMBOL_STOP}, {"mute", LV_SYMBOL_MUTE}, {"volume", LV_SYMBOL_VOLUME_MAX},
    {"audio", LV_SYMBOL_AUDIO}, {"video", LV_SYMBOL_VIDEO}, {"image", LV_SYMBOL_IMAGE}, {"folder", LV_SYMBOL_DIRECTORY},
    {"file", LV_SYMBOL_FILE}, {"home", LV_SYMBOL_HOME}, {"settings", LV_SYMBOL_SETTINGS}, {"power", LV_SYMBOL_POWER},
    {"bell", LV_SYMBOL_BELL}, {"call", LV_SYMBOL_CALL}, {"mail", LV_SYMBOL_ENVELOPE}, {"refresh", LV_SYMBOL_REFRESH},
    {"download", LV_SYMBOL_DOWNLOAD}, {"upload", LV_SYMBOL_UPLOAD}, {"save", LV_SYMBOL_SAVE}, {"edit", LV_SYMBOL_EDIT},
    {"trash", LV_SYMBOL_TRASH}, {"list", LV_SYMBOL_LIST}, {"eye", LV_SYMBOL_EYE_OPEN}, {"keyboard", LV_SYMBOL_KEYBOARD},
    {"ok", LV_SYMBOL_OK}, {"close", LV_SYMBOL_CLOSE}, {"plus", LV_SYMBOL_PLUS}, {"minus", LV_SYMBOL_MINUS},
    {"warning", LV_SYMBOL_WARNING}, {"shuffle", LV_SYMBOL_SHUFFLE}, {"loop", LV_SYMBOL_LOOP}};

static const char *symbol(const char *name)
{
    for (size_t i = 0; i < sizeof icons / sizeof icons[0]; i++) {
        if (!strcmp(icons[i].name, name)) {
            return icons[i].sym;
        }
    }
    return icons[0].sym; // a name newer than this firmware
}

void card_button_result(const char *id, int status)
{
    button_t *b = buttons;
    while (b && strcmp(b->c->def->id, id)) {
        b = b->next;
    }
    if (status >= 200 && status < 300) {
        if (b && !b->stateful) { // a button with a state shows it; the others say they ran
            ui_toast(b->c->def->title[0] ? b->c->def->title : "Done", COL_OK);
        }
        return;
    }
    ui_toast(status < 0 ? "Couldn't reach the aggregator" : status == 503 ? "The PC is offline" :
             status == 504 ? "The PC didn't answer" : status == 404 ? "The PC has no such action" :
             status == 502 ? "The PC couldn't do that" : card_act_error(status), COL_BAD);
}

static void on_tap(lv_event_t *e)
{
    button_t *b = lv_event_get_user_data(e);
    if (!b->ready) {
        ui_toast(b->why[0] ? b->why : "PC offline", COL_BAD);
    } else if (!net_button(b->c->def->id)) {
        ui_toast("Busy - try again in a moment", COL_BAD);
    }
}

static void create(card_t *c)
{
    button_t *b = c->state = calloc(1, sizeof *b);
    b->c = c;
    b->next = buttons;
    buttons = b;
    card_acts_start();
    lv_obj_set_clickable(c->box, true);
    lv_obj_set_style_bg_color(c->box, lv_color_hex(COL_BG), LV_STATE_PRESSED);
    lv_obj_add_event_cb(c->box, on_tap, LV_EVENT_SHORT_CLICKED, b);
    bool tall = c->h >= 2;
    lv_obj_set_flex_flow(c->box, tall ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(c->box, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_gap(c->box, tall ? 6 : 10, 0);
    b->icon = ui_label(c->box, &lv_font_montserrat_28, COL_TEXT);
    if (tall) {
        b->title = card_line(c->box, c->w >= 2 ? font_text_20 : font_text_16, COL_TEXT);
        lv_obj_set_style_text_align(b->title, LV_TEXT_ALIGN_CENTER, 0);
        b->sub = card_line(c->box, font_text_16, COL_DIM);
        lv_obj_set_style_text_align(b->sub, LV_TEXT_ALIGN_CENTER, 0);
    } else { // one row: the icon, then the title in the room that's left
        b->title = card_line(c->box, font_text_16, COL_TEXT);
        lv_obj_set_width(b->title, LV_SIZE_CONTENT);
        lv_obj_set_style_max_width(b->title, LV_PCT(c->w >= 2 ? 40 : 70), 0);
        if (c->w >= 2) { // room for the state too
            b->sub = card_line(c->box, font_text_16, COL_DIM);
            lv_obj_set_width(b->sub, LV_SIZE_CONTENT);
            lv_obj_set_style_max_width(b->sub, LV_PCT(40), 0);
        }
    }
    ui_text(b->title, c->def->title);
    if (!c->def->title[0]) {
        lv_obj_set_flag(b->title, LV_OBJ_FLAG_HIDDEN, true);
    }
}

static void values(card_t *c, const card_val_t *v, bool stale)
{
    button_t *b = c->state;
    b->ready = v && v->st != CV_NONE && !stale;
    b->stateful = v && v->v[0];
    strlcpy(b->why, v && v->st == CV_NONE ? v->sub : "", sizeof b->why);
    bool on = v && b->ready && !strcmp(v->v, "on");
    card_opa(c, !b->ready, false);
    ui_text(b->icon, symbol(v ? v->v2 : ""));
    card_color(b->icon, LV_STYLE_TEXT_COLOR, LV_PART_MAIN, on ? COL_ACCENT : COL_TEXT);
    card_edge(c->box, on ? COL_ACCENT : COL_EDGE);
    if (b->sub) {
        ui_text(b->sub, v ? v->sub : "");
    }
}

static void destroy(card_t *c)
{
    for (button_t **at = &buttons; *at; at = &(*at)->next) {
        if (*at == c->state) {
            *at = (*at)->next;
            break;
        }
    }
    free(c->state);
}

const card_type_t card_button = {"button", create, NULL, destroy, values};
