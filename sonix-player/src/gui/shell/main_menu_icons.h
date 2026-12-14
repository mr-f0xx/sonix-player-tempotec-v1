#ifndef MAIN_MENU_ICONS_H
#define MAIN_MENU_ICONS_H

#include "lvgl/lvgl.h"

// Exact-size art for the six icon-only home tiles (row-major order).
// Glyphs are A8 masks, tinted with the same semantic colors as the originals;
// Dark/Light retain their colored illustrations. Sizes without an exact
// bucket resolve to the nearest larger pre-rasterized art, which LVGL
// downscales -- the menu never enlarges a tiny source. NULL is returned only
// for an invalid tile or size.
const lv_image_dsc_t *main_menu_icon_native(int tile, bool glyph, int size);

#endif /* MAIN_MENU_ICONS_H */
