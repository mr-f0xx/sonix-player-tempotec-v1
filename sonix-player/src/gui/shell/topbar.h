#ifndef TOPBAR_H
#define TOPBAR_H

#include <stdbool.h>

#include "src/gui/shell/gui.h"

void topbar_init(gui_config_t *cfg);

// Repaints the clock. Called by the timer, and by the time setter the moment
// the user confirms a new time.
void topbar_refresh_clock(void);

// Repaints the volume readout. Called by the poll timer and, immediately, by
// whatever just changed the level.
void topbar_refresh_volume(int percent);

// Refreshes the wired and USB audio-output indicators from hardware. Called
// before the first repaint on wake so unplugging while the screen was dark is
// reflected in the very first visible status bar.
void topbar_refresh_audio_outputs(void);

// Repaints the play/pause indicator. The battery poll only comes round every
// five seconds, so the player calls this the moment the transport state
// changes rather than letting the glyph lag behind the button.
void topbar_refresh_playback(void);

// Repaints the two radio glyphs, left of the battery: bluetooth first, then
// wifi, then the charge percentage. Each appears only while its radio is on,
// and is drawn dimmed while that radio is up but connected to nothing -- the
// same reading as iOS's, and cheaper than a second colour. Called on its own
// timer, and straight away by the pages that switch a radio.
void topbar_refresh_radios(void);

// Detect changes, right of play/pause: the search glyph while the card is being
// looked over, the check glyph for a few seconds once the run is over, then
// nothing. IDLE takes the glyph away at once.
typedef enum {
	TOPBAR_LIBRARY_IDLE,
	TOPBAR_LIBRARY_CHECKING,
	TOPBAR_LIBRARY_CHECKED,
} topbar_library_t;
void topbar_set_library_check(topbar_library_t state);

// The accent dot beside the playback/library/sonixlink glyphs: a small circle
// in the theme accent, shown while a new firmware release is waiting to be
// installed. It is the one child of the status bar allowed to keep its press;
// tapping it runs the callback registered with topbar_set_update_tap_cb.
void topbar_set_update_available(bool shown);
void topbar_set_update_tap_cb(void (*cb)(void));

// Shows or hides the status bar. Pages that want the full screen height (the
// player, with its artwork flush to the top) hide it on entry.
void topbar_set_hidden(bool hidden);
bool topbar_is_hidden(void);

// Borrow a blurred player artwork image while the player is open; NULL restores
// the normal themed bar. The caller must detach it before freeing the image.
void topbar_set_player_frost(const lv_image_dsc_t *image);

// Optional solid player-layout ground; disabling restores the theme panel.
void topbar_set_player_ground(bool enabled, lv_color_t color);

// Optional fixed player-layout palette for the bar (Sticker): keeps text white
// and tints the volume, play/pause, Wi-Fi, Bluetooth and battery glyphs/fill in
// `accent` independently of the global theme.
void topbar_set_player_palette(bool enabled, lv_color_t accent);

// Optional fixed player-layout ink for the bar (LCD's paper and night
// palettes): both the words and the glyphs take the given colours, whatever
// the theme -- a light ground under dark ink is the reading neither the
// ground luminance nor the white-text palette can express.
void topbar_set_player_ink(bool enabled, lv_color_t fg, lv_color_t accent);

// Tint the player status icons using a cover colour; disabling restores their
// normal status and theme colours without changing the background.
void topbar_set_player_color(bool enabled, lv_color_t color);

// Draws the bar above everything else on the top layer. Both sheets ask for
// this on the way in: the control centre covers the whole screen, and the
// carousel comes down under the bar in the stock arrangement, so the clock,
// battery and volume have to stay readable over either of them.
void topbar_bring_to_front(void);

// Shows or hides the charge percentage next to the battery shell (config
// "screen"/"battery_percent", on by default). The compact 240 px bar always
// suppresses the number to keep the radios clear of the centred clock. The
// shell itself stays and says how much is left at a glance.
void topbar_set_battery_percent(bool shown);

// Where the clock sits in the bar, or that it is not shown at all (config
// "screen"/"clock_pos").
#define TOPBAR_CLOCK_LEFT 0
#define TOPBAR_CLOCK_CENTER 1
#define TOPBAR_CLOCK_RIGHT 2
#define TOPBAR_CLOCK_HIDDEN 3
void topbar_set_clock_position(int pos);

#endif // TOPBAR_H
