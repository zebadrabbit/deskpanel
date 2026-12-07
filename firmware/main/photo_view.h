// The full-screen photo of the idle tour's Photos step (photo_view.c): one picture from the aggregator over the
// status bar, the tabs and the astronomical clock, under the top layer, with a clock bottom-left. Opened and closed
// by the tour only (ui.c). All on the LVGL task.
#pragma once

#include <stdbool.h>

#include "lvgl.h"

void photo_view_init(lv_obj_t *screen); // creates every object once, hidden; after astro_view_init (it uses its 72 px font)
void photo_view_enable(bool on);        // a layout was applied: photos on (and the buffer there), or off (forgets the photo)
bool photo_view_has(void);              // a photo is ready to show
void photo_view_open(bool fade);        // fade: over about 600 ms; shows the photo it has, or only its clock on dark
void photo_view_close(bool fade);       // once it has gone, a photo that was shown is dropped and another asked for
bool photo_view_is_open(void);          // false from the moment a close starts
void photo_view_next(void);             // open: fade the photo to dark and ask for another, which fades in when it comes
const char *photo_view_id(void);        // the id of the photo it holds ("" without one)
void photo_view_tick(void);             // from ui.c's tick: takes a new photo, asks again every 30 s without one, the clock
