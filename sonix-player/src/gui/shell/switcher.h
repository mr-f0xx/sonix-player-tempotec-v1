#ifndef GUI_UTILS_H
#define GUI_UTILS_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

void switch_screen(lv_obj_t *target_screen);

// Marks a scrollable page body that reopens at the top whenever its page is
// entered afresh -- from a parent menu, a row, a corner button -- and keeps
// its offset when the page is returned to by the chevron or the swipe-back
// (issue #398). switch_screen() tells the two apart: a forward step pushes
// the page being left onto the history, a step back pops it. On a forward
// step every body on the target screen marked this way is scrolled to the
// top before the screen's own load callbacks run, so a page that scrolls to
// its selected row on LV_EVENT_SCREEN_LOADED still wins.
//
// settingsrow_page() marks the list it builds; a page with a body of its own
// marks it itself. The mark is LVGL user flag 0 on the body.
void switcher_mark_fresh_start(lv_obj_t *body);
bool switcher_is_fresh_start(lv_obj_t *body);

void screen_history_reset(void); // forget the back-stack (back goes to the menu)
void switch_screen_no_history(lv_obj_t *target_screen); // load without recording
void switch_screen_return_to(lv_obj_t *target_screen); // discard newer history and load

// True when `screen` is somewhere in the back-stack: the chevron, pressed often
// enough, lands on it. The current page is not in the stack, only what was left
// to get here. For a page that has to know whether the way back to it still
// exists (the Bluetooth receiver, parked behind the equaliser).
bool switcher_history_contains(lv_obj_t *screen);

// Attach the iOS-style interactive swipe-back to a page surface (a screen or
// a scrollable list/container that swallows presses): the page follows the
// finger rightward, showing the previous page underneath.
void switcher_attach_back_gesture(lv_obj_t *screen);

// True during (and for the tap at the end of) a swipe-back drag. Click
// handlers check it, so the release of a drag doesn't also activate the row
// or button it happens to land on -- the same contract as
// player_sheet_drag_active().
bool switcher_back_drag_active(void);
void back_btn_cb(lv_event_t *e);
void switcher_navigate_back(void);
void switcher_navigate_home(void);
void switch_screen_cb(lv_event_t *e);
void back_btn_init(gui_config_t *cfg);

// Lets one page take the back chevron for itself. While `screen` is the active
// one, `handler` runs before the chevron does anything: returning true means it
// dealt with the press (put up a question, say) and the page stays; returning
// false lets the chevron leave as usual.
//
// Set once at page construction, one per screen. Registering the same screen
// again replaces its guard.
void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void));

// The guard's preview: answers "would going back stay on this page?" without
// changing anything. The swipe-back uses it to choose what to draw underneath
// the dragged page.
void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*peek)(void));

// True while the player sheet is open: parks the chevron higher, in the
// artwork's corner, instead of on the (hidden) title row.
void back_btn_player_mode(bool in_player);

// Choose the player chevron corner without affecting other pages.
void back_btn_player_right_set(bool right);

// True while the open player shows a loaded cover: the chevron sits on the
// always-dark artwork backdrop, so it goes white regardless of the theme.
void back_btn_over_cover(bool over_cover);

// Hide the chevron while the player is open, for an arrangement that has no
// corner for it (the LCD page draws its sleeve to the top-left margin). The
// sheet itself is still dragged shut from anywhere on the page. Player-scoped:
// closing the sheet clears it, as player_sheet_close does.
void back_btn_player_chevron_hidden(bool hidden);

// The player's optional cover tint also owns the chevron. `enabled` is false
// when there is no artwork or the option is off, which restores the ordinary
// player/theme colour rules above.
void back_btn_cover_tint(bool enabled, lv_color_t color);

// Horizontal offset for the chevron, so it can ride whatever is being
// dragged (the player sheet's slide uses it; the page swipe-back does its
// own). 0 puts it back in place.
void back_btn_translate(int32_t x);

// Where the chevron's middle sits while the player is open, from the top of the
// screen. For a page that wants to put something of its own on the same line as
// the way back -- the player's Studio arrangement puts the ellipsis there.
int back_btn_centre_y(void);

// Screen bounds of the visible player chevron in its normal left slot, before
// horizontal sheet motion or a layout-specific override of its ink inset.
lv_area_t back_btn_player_ink_bounds(void);

// How far under the top edge the chevron sits while the player is open, over
// the offset the panel already keeps. Zero is the player as it has always
// been, with the status bar hidden and the artwork running to the bezel.
//
// Album Art Max keeps the status bar, so there is a row of the shell above the
// player's own; the chevron has to start under it rather than in it. Callers
// pass the status bar's height, and 0 to put the chevron back.
void back_btn_player_top_inset(int inset);

// How far the chevron's own stroke stands from the left edge of the panel, in
// px. The glyph does not fill its 36 px button -- the arrow sits in the middle
// third of the canvas -- so a page that lines it up with marks of its own has
// to measure from the stroke. 0 puts the glyph back in the middle of its slot,
// which is where every other page has it.
void back_btn_player_ink_inset(int inset);

// Re-asserts the chevron's visibility against the page actually on screen:
// hidden on the main menu and the scan pages, shown everywhere else. Cheap and
// idempotent, and called from every animation-completion path, since otherwise
// an unlucky ordering can paint the chevron on the main menu for a frame.
void back_btn_sync_visibility(void);

// Removes the chevron entirely until it is put back. For a page where touch
// does not belong to LVGL -- Gearboy while a game runs: the arrow would only be
// drawn, since the screen belongs to the emulator at that moment.
void back_btn_force_hidden(bool hidden);

// Hides the chevron while `screen` is the page on screen, for a page that puts
// up a full-screen dialog with its own close button: two ways out drawn side by
// side, one of them leaving the page rather than the dialog. Scoped to the
// page, so the player sheet slid over it and every other page still show the
// chevron. Pass false with the same screen to put it back; a call naming a
// different screen than the one recorded leaves the record alone.
void back_btn_hide_on_screen(lv_obj_t *screen, bool hidden);

// Suspends the drag-to-go-back gesture. For a page that owns the whole panel
// and needs horizontal touch for itself: a Lua app running full screen, where
// a sideways drag is the app's input, not a request to leave.
void back_gesture_blocked(bool blocked);

// Marks `screen` as having been opened from the player's own menu: backing
// out of it reopens the player instead of just popping the history. Cleared
// automatically once consumed, on any jump to the main menu, and by
// screen_history_reset(); pass NULL to clear by hand.
void switcher_set_player_return(lv_obj_t *screen);

#endif
