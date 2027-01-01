#ifndef STATUSBARLAYOUT_H
#define STATUSBARLAYOUT_H

#include <stdbool.h>

// Whether the player actually uses the loaded blur behind the controls. A
// stale backdrop of the wrong shape is ignored during layout transitions.
static inline bool statusbarlayout_uses_blur(bool poster, bool vinyl, bool sticker,
		bool studio, bool immersive, bool oled, bool full_backdrop, bool band_backdrop,
		bool lcd) {
	if (poster || vinyl || sticker) return false;
	if (lcd) return false; // the LCD page is a flat readout on the theme's own ground
	if (immersive) return band_backdrop;
	if (studio) return full_backdrop;
	return !oled && full_backdrop;
}

// Album Art Max has its own preference: unlike the other layouts, its blur can
// be explicitly enabled on OLED or disabled on any other theme.
static inline bool statusbarlayout_aam_uses_blur(bool enabled, bool full_backdrop) {
	return enabled && full_backdrop;
}

#endif
