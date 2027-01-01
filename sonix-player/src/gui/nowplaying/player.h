#ifndef PLAYER_H
#define PLAYER_H

#include "src/gui/shell/gui.h"
#include "src/gui/nowplaying/hiresbadge.h"
#include "src/system/library/library.h"
#include "src/system/streaming/podcast.h" // podcast_feed_t

#include "lvgl/lvgl.h"

extern lv_obj_t *player_screen;

void player_init(gui_config_t *cfg);

// Start playing the given file and switch its now-playing info in the UI.
// Does not bring the player up; call player_sheet_open() separately.
void player_play_file(const char *filepath);

// Re-reads the loaded track and repaints the now-playing UI. For callers
// that set up playback through device_state directly (queue jumps, list
// playback).
void player_refresh_now_playing(void);

// Redraws only the artist line, after "Use track artist" has been switched.
void player_refresh_artist(void);

// Reads the lyrics of `path` again, once an .lrc has been saved beside it, and
// brings their page in when it is the file playing.
void player_lyrics_reload(const char *path);

// Dismiss the lyrics overlay, if open; true when the back press was consumed.
bool player_lyrics_back(void);

// The "4/12" under the progress bar: the place in the queue as the screen shows
// it (the deal's order under shuffle) and the length. False, with both zero,
// where the screen shows nothing -- one track, a book, DLNA, a stream.
bool player_queue_position(int *position, int *count);

// ---------------------------------------------------------------------------
// The arrangements of the now-playing page
//
// Standard is the one this player has always had. Waveform moves the title and
// the star onto the sleeve and turns the progress bar into the shape of the
// track, all of it drawn in the sleeve's own colour. Studio centres the sleeve
// with the title across the top and the format under it, over a blurred copy of
// the same artwork filling the screen. Immersive asks for the artwork at the
// space above the deck and centre-crops it to fill that area, with controls
// drawn on a blurred reflection below. Poster scales the sleeve to the width of
// the screen and puts the deck below it on its own ground.
//
// Vinyl frames the sleeve with a thin rounded border and lets a static black
// record peek out below it. The compact deck keeps the names, seek bar and
// transport, but omits the clock row to reserve room for the record.
//
// Sticker frames the sleeve in neon with corner badges and tilted tape strips.
//
// LCD is the mono/LCD concept: the shell's status bar over a flat page, the
// sleeve at the left margin with the track's three names pitched down its
// right edge, two 7-segment clocks drawn flush to the two margins, a bar of
// progress dots (which is also the seek bar, the knob transparent), a dotted
// rule, and a foot carrying the next track and the format line. The transport
// is not on the page; the physical keys are the transport, and a double tap on
// the sleeve's halves steps as it does in Album Art Max. Measured for the
// 240x320 V1 panel and only offered on it, like AAM.
//
// Album Art Max -- AAM -- trades the media controls for the artwork, which is
// the whole of it: the sleeve at the width of the screen, the format and the
// three buttons in a row under the status bar, the artist and the album in the
// two top corners of the picture, and a minimal scrub bar along its foot over a
// quiet strip carrying the title and the place in the queue. The transport is
// not on screen at all; the physical keys are the transport, which is what the
// arrangement is a bet on (the status bar's own play/pause mark says which way
// they will go). Holding a skip key, or dragging the bar, drops the picture's
// brightness and puts the two clocks in the middle of it for as long as the
// scrub lasts. "Leftie" stands the scrub bar on the left edge instead of along
// the foot: the artwork gives up a few pixels of width, and the thumb travels
// the way a thumb prefers to travel.
//
// The setting lives in Music > Display options; these are how that page reads
// and writes it. The numbers are what goes in the config, so the first three
// keep the values they have always had.
//
// Which one is actually in force also depends on what is playing: see the note
// on layout_alternative in player.c. Waveform is for a file on the card; Studio,
// Immersive, Poster and AAM take whatever is playing, a station included. AAM
// is measured for the 240x320 V1 panel and is only offered on it; the wide
// panels fall back to the standard arrangement.
//
// The names below are the ones the code has always used; the pills say
// Normale, Waveform, Alternativo, Immersiva, Poster and Album Art Max.
// ALTERNATIVE is the one the pill calls Waveform, and STUDIO the one it calls
// Alternativo.
// ---------------------------------------------------------------------------
typedef enum {
	PLAYER_LAYOUT_STANDARD = 0,
	PLAYER_LAYOUT_ALTERNATIVE = 1,
	PLAYER_LAYOUT_STUDIO = 2,
	PLAYER_LAYOUT_IMMERSIVE = 3, // the sleeve above a reflected controls deck
	PLAYER_LAYOUT_POSTER = 4,	 // the sleeve at the width of the screen, whole from side to side, the deck below it
	PLAYER_LAYOUT_ALBUM_ART_MAX = 5, // the sleeve over the screen, the media controls traded for it
	PLAYER_LAYOUT_VINYL = 6, // rounded sleeve over a static record, compact deck below
	PLAYER_LAYOUT_STICKER = 7, // neon-framed sleeve with corner badges and tilted tape strips
	PLAYER_LAYOUT_LCD = 8, // the mono/LCD concept: sleeve and names, segment clocks, a bar of dots
} player_layout_t;

// In custom layouts, replace the format line with the tagged recording year
// when one is available. Standard and tracks without a year keep their format.
bool player_recording_year_get(void);
void player_recording_year_set(bool enabled);

// A separate artwork badge placement is remembered for each chosen layout.
// Album Art Max reserves both corners for text and does not show the badge.
typedef enum {
	PLAYER_HIRES_OFF = 0,
	PLAYER_HIRES_RIGHT,
	PLAYER_HIRES_LEFT,
} player_hires_position_t;
player_hires_position_t player_hires_position_get(player_layout_t layout);
void player_hires_position_set(player_layout_t layout, player_hires_position_t position);

// One design across all layouts. Defaults to the original two-line text;
// changing it does not turn a badge on or move it to another corner.
hiresbadge_style_t player_hires_style_get(void);
void player_hires_style_set(hiresbadge_style_t style);

player_layout_t player_layout_get(void);
void player_layout_set(player_layout_t layout);

// Optional themed status bar above the V1 player.
bool player_status_bar_get(void);
void player_status_bar_set(bool enabled);
bool player_status_color_get(void);
void player_status_color_set(bool enabled);

// Whether Album Art Max shows its blurred artwork behind the uncovered bands.
bool player_aam_blur_get(void);
void player_aam_blur_set(bool enabled);

// The palette the LCD arrangement draws itself in, whatever the theme is.
// THEME is the active theme's own ground and ink; PAPER is the concept's
// light readout (grey ground, near-black ink); NIGHT is the same inverted.
// Off -- THEME -- the page follows the theme like every other arrangement.
typedef enum {
	PLAYER_LCD_COLORS_THEME = 0,
	PLAYER_LCD_COLORS_PAPER = 1,
	PLAYER_LCD_COLORS_NIGHT = 2,
} player_lcd_colors_t;
player_lcd_colors_t player_lcd_colors_get(void);
void player_lcd_colors_set(player_lcd_colors_t mode);

// Whether the play/pause glyph and the played part of the progress bar take
// the playing sleeve's main colour instead of the theme's accent, in every
// arrangement and on every theme (the monochrome palettes too: the switch is
// explicit, so it wins over their one hue while it is on).
// Previous and next keep their own colour either way. Off by default; the
// switch lives beside the layout pills in Music > Display options. Changing
// it only repaints: the colour is the one already worked out from the
// artwork on screen, so nothing is decoded and playback is untouched.
// Shape of the inset artwork in Standard, Waveform and Alternative.
typedef enum {
	PLAYER_ART_ROUNDED = 0,
	PLAYER_ART_SQUARE,
	PLAYER_ART_VINYL,
} player_art_shape_t;
player_art_shape_t player_art_shape_get(void);
void player_art_shape_set(player_art_shape_t shape);

bool player_cover_tint_get(void);
void player_cover_tint_set(bool enabled);

// Whether the play/pause button sits on a filled disc, as it did in the
// original player ("legacy"), instead of being a bare glyph like previous and
// next. Off by default; the switch is in Music > Display options, under the
// cover tint it shares a colour with. In every arrangement that has the
// button -- Album Art Max trades it away. Changing it only repaints that one
// button, in place. See playbutton.h for the disc itself.
bool player_legacy_play_get(void);
void player_legacy_play_set(bool enabled);

// Where AAM's scrub bar stands: along the foot of the artwork (false, the
// default) or up its left edge (true, the "Leftie" of the concept). It is
// asked for in the same Display options page as the arrangement itself, and
// has no meaning in any of the others -- the standard bar is where it is, and
// changing this repaints nothing until AAM is the arrangement in force.
//
// Changing it while AAM is up moves the bar, re-measures the artwork (Leftie
// gives up a few pixels of width) and asks the worker for the picture again at
// the new box, so the sleeve is never resampled on every frame.
bool player_aam_leftie_get(void);
void player_aam_leftie_set(bool enabled);

// The output the music was going to has just been unplugged -- a jack pulled
// out, a USB-C DAC removed, headphones that walked out of range. Pauses, so
// that taking the headphones off does not cost three tracks of an album, and
// so that nothing is left playing into a socket with nothing in it.
//
// Does nothing unless something is actually playing. `what` names the output
// for the log and is not shown to anyone. Callers decide whether the output
// that went away was the one in use; this only acts on the decision.
void player_output_unplugged(const char *what);

// Pauses whatever is playing before a new stream is loaded (stopping the radio
// outright). Podcasts, Tidal and Qobuz call it when their rows
// start loading, so the transport shows paused rather than playing.
void player_pause_for_loading(void);

// ---------------------------------------------------------------------------
// The player as a sheet
//
// The player is not a page you navigate to but a panel that lives just off the
// right edge of the screen and is pulled across with a finger: drag left on
// the Music page and it slides in, drag right and it goes back. That only
// works if it can be drawn on top of whatever is behind it, so it is an object
// on the top layer rather than an LVGL screen.
// ---------------------------------------------------------------------------

// The hardware transport keys, dispatched here from the button threads.
void player_key_play_pause(void);
void player_key_next(void);
void player_key_prev(void);

// What the player's on-screen prev/next buttons do: seconds-sized skips on an
// audiobook or podcast, previous/next track otherwise. The control centre
// calls these so that it behaves exactly like the player.
void player_screen_prev(void);
void player_screen_next(void);

// The feed of the episode being played, for the control centre's star button.
// Returns true and fills id/feed when a podcast is playing.
bool player_current_podcast_feed(long long *id_out, podcast_feed_t *feed_out);

bool player_sheet_is_open(void);

// True while the gesture in progress has been claimed as a sideways drag. The
// tap handlers on the pages behind check this so that swiping the player in
// across a button does not also press it.
bool player_sheet_drag_active(void);
void player_sheet_open(bool animate);
void player_sheet_close(bool animate);

// Makes `obj` a place the sheet can be dragged from. `opening` picks the
// direction: true for a surface behind the sheet (drag left to bring it in),
// false for the sheet itself (drag right to push it away).
void player_sheet_attach_drag(lv_obj_t *obj, bool opening);

// Boot-time "Remember track": loads the remembered track, paused at position.
void player_restore_track(const char *filepath, double position);

// The boot-time restore of a queue that was a library list: the handle takes
// the place of the list of paths, so next/prev work from the first press
// instead of landing back on the remembered track. Takes ownership of `ix`.
void player_restore_index(library_index_t *ix, int start_index, const char *const *extra, const int *extra_slots,
						  int extra_count, const char *filepath, double position);

// The same for a queue saved as a plain list of paths. `custom` restores the
// queue's own custom flag, which the list of paths on its own cannot carry, and
// `ordered` restores its fixed-sequence (Smart Mix) flag.
void player_restore_list(const char *const *list, int count, int start_index, bool custom, bool ordered,
						 const char *filepath, double position);

// The loaded track's artwork, already decoded and scaled by the player: the
// cover itself, and the blurred copy the controls are drawn on. NULL when the
// track has no artwork (or its decode has not landed yet). Borrowed, not
// owned -- the player frees these at the next track change, so nothing may
// keep them across one.
const lv_image_dsc_t *player_cover_image(void);
const lv_image_dsc_t *player_backdrop_image(void);

// The path that artwork was read from: the track for a file, the downloaded
// icon or cover for a live stream. NULL whenever player_cover_image() is NULL.
// For whoever wants the same picture at another size -- the Framed screensaver
// asks the cover loader for it at the frame's -- without guessing which of the
// several places a picture can come from the player used.
const char *player_cover_path(void);

// Registers a callback run immediately before that artwork is freed, so
// whoever borrowed it can drop its references first. One at a time; NULL
// clears it.
void player_set_cover_release_cb(void (*cb)(void));


#endif
