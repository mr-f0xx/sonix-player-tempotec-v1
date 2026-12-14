#ifndef SCREENSAVER_PULSE_H
#define SCREENSAVER_PULSE_H

#include "lvgl/lvgl.h"

// Only called on the GUI thread while the screensaver is visible and playing.
void pulse_draw(lv_obj_t *parent, int area_w, int area_h);
void pulse_release(void);

#endif
