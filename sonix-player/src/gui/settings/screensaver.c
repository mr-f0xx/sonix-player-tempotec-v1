#include "screensaver.h"
#include "screensaver_tapedeck.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#include "lvgl/lvgl.h"

#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/nowplaying/player.h"
#include "src/system/streaming/podcast.h"
#include "src/gui/shell/scrolltext.h"
#include "src/gui/shell/theme.h"
#include "src/system/device/clock.h"
#include "src/system/audio/visualizer.h"
#include "src/system/core/config.h"
#include "src/system/playback/device_state.h"
#include "src/system/device/power.h"
#include "src/system/device/screensaverpics.h"
#include "src/gui/video/videoplayer_ui.h"

// Movement that turns a press into a drag, and how long the slide that follows
// the release lasts. The dismiss threshold itself is a quarter of the screen,
// applied in drag_cb; short of it the panel slides back down, like the control
// centre.
#define DRAG_ENGAGE_PX 8
#define DISMISS_ANIM_MS 180

static lv_obj_t *saver;		 // the whole thing, full screen on the top layer
static lv_obj_t *cover_img;	 // the artwork: above the strip, or the whole panel under a field
static lv_obj_t *cover_placeholder; // the note, for a track that has none
static lv_obj_t *info_strip; // metadata over blur, or a translucent panel in the V1 palettes
static lv_obj_t *cover_box;	 // the artwork's area: everything above the strip, or the screen
static lv_obj_t *frame_box;	 // what cover_img sits in: all of cover_box, or the Framed sleeve
static lv_obj_t *title_label;
static lv_obj_t *artist_label;
static lv_obj_t *clock_label;
static lv_obj_t *chevron_btn, *chevron_icon;
static lv_timer_t *clock_timer;

static bool enabled;
static bool show_chevron;
static bool visualizer_selected, viz_fullscreen;
static unsigned viz_layers;
static int spectrum_h;
static lv_obj_t *spectrum, *spectrum_segments[VISUALIZER_BANDS][24];
static lv_obj_t *spectrum_rail; // the baseline the Neon bars rise from
static lv_obj_t *idle_note;		// the note shown in the field when nothing plays
static bool spectrum_idle;		// whether the spectrum is showing that note
static lv_timer_t *spectrum_timer;
// Fixed-point bar heights, and the last rendered segment count.
static int spectrum_level[VISUALIZER_BANDS], spectrum_height[VISUALIZER_BANDS];
static uint8_t spectrum_target[VISUALIZER_BANDS];
static unsigned spectrum_frame;

// The LED style: twice the bars, a fifth of the width each, on a dark red
// field. Every slot of every bar is drawn all the time -- unlit ones as dark
// red ghosts of the segment to come, lit ones blazing with the glow of a
// backlit board: a warm column of light behind the lit stack that shows in
// the gaps between its segments, and a bright cap riding the bar's peak.
// Built the first time the style is wanted rather than at init, so a player
// that never leaves Neon carries none of it.
#define LED_SEGMENTS 24
// How fast the caps fall, in the same fixed point the bars use: 32 a tick at
// 20 Hz is a touch over two seconds from full height to the floor, the slow
// drift that makes a peak hold readable rather than a second, jittery bar.
#define LED_PEAK_FALL 32
static screensaver_viz_style_t viz_style;
static bool led_built;
static lv_obj_t *led_layer; // everything LED under it: glows, segments, caps
static lv_obj_t *led_glow[VISUALIZER_LED_BANDS];
static lv_obj_t *led_segments[VISUALIZER_LED_BANDS][LED_SEGMENTS];
static lv_obj_t *led_peak_obj[VISUALIZER_LED_BANDS];
static int led_level[VISUALIZER_LED_BANDS], led_height[VISUALIZER_LED_BANDS];
static int led_peak[VISUALIZER_LED_BANDS], led_peak_shown[VISUALIZER_LED_BANDS];
static int led_glow_h[VISUALIZER_LED_BANDS]; // the glow column's last height
static uint8_t led_target[VISUALIZER_LED_BANDS];
static int led_base_y, led_cell; // the grid's geometry, worked out when built
static int led_row_top[LED_SEGMENTS], led_row_h[LED_SEGMENTS]; // and its slots

static int screen_w, screen_h;
static int strip_h;

// What the strip falls back to when there is no artwork to size it from, and
// the height it always has over a picture from the folder -- there the block
// is built to order rather than borrowed, so there is nothing to measure. The
// two V1 palettes use this same stable height for the metadata field they lay
// over the sleeve rather than under it.
#define DEFAULT_STRIP_H bp_pick(132, 250)

// How much of the sleeve still shows through that field, per palette. Amber's
// cream and amber type is bright enough to read through half; Tokyo Night's
// violet, cyan and blue are dimmer inks, so its film is a step heavier.
#define AMBER_STRIP_OPA LV_OPA_50
#define TOKYO_STRIP_OPA LV_OPA_60

// How far the clock is lifted out of its line in the strip. It is the strip's
// last line and the swipe-up sign hangs over the strip's foot, and the room
// between the two is whatever descent the face leaves under the digits -- a
// quantity that depends on the face, and on the Text size, which moves the
// centred strip above the clock as well. With MiSans at the V1's sizes the two
// come within a pixel or two of touching, and a face with a shallower descent
// runs the sign through the figures. A lift, rather than a change of the
// strip's padding: it moves the clock and nothing else, so the title and the
// artist keep the places they were tuned for, and the clock gains its air
// under every face.
#define CLOCK_LIFT bp_pick(6, 10)

// The Framed style's sleeve. It keeps at least this much of the panel free on
// either side, and above and below itself inside the area over the strip; its
// side is the largest square both allow. That is worked out once, from the
// panel and the strip's default height, so it is the same at every wake and
// one decode serves every frame drawn from it: 160 px on the V1, with 40 px
// either side and 14 above and below -- the size the player draws its own
// sleeve at, near enough -- and 400 px on the 480-wide panels.
#define FRAME_MARGIN_SIDE bp_pick(16, 40)
#define FRAME_MARGIN_VERT bp_pick(14, 32)
// The player's own sleeve radius: framed, the artwork is recognisably the
// sleeve the player shows rather than a different picture.
#define FRAME_RADIUS bp_pick(14, 18)

// ---------------------------------------------------------------------------
// Pictures from the card
//
// The other thing the screensaver can show: one of the JPEGs in the card's
// Screensaver folder, a different one each time the screen lights up. Which
// files qualify and which one comes up is screensaverpics.h; what is left here
// is the drawing and the pixels it owns.
//
// Nothing is decoded on this thread. The picture for the next wake is asked of
// the cover loader as the panel goes dark and is waiting, decoded, by the time
// the screen comes back -- so a wake costs a pointer swap rather than a card
// read, a JPEG and a blur with the interface thread standing still and the
// audio decoder sharing the one core with it.
// ---------------------------------------------------------------------------

static screensaver_source_t source;
// Whether music is playing right now; defined with the spectrum below.
static bool spectrum_music_playing(void);
// Whether the source draws a folder picture at all: Images always, Auto when
// nothing plays. The decode and the pixels it owns are shared by both.
static bool source_uses_pictures(void) {
	return source == SCREENSAVER_SOURCE_IMAGES || source == SCREENSAVER_SOURCE_AUTO;
}
// Whether the visualizer can be shown: the switch on, and a source that
// carries one -- Album always, Auto while music plays.
static bool viz_available(void) {
	return visualizer_selected && (source == SCREENSAVER_SOURCE_ALBUM || source == SCREENSAVER_SOURCE_AUTO);
}
// Whether the spectrum is the layer on screen right now. Album shows it
// whenever it is available, idle note and all; Auto only while music plays,
// and a folder picture otherwise.
static bool spectrum_now(void) {
	if (!viz_available()) {
		return false;
	}
	if (source == SCREENSAVER_SOURCE_AUTO) {
		return spectrum_music_playing();
	}
	return true;
}
static bool fullscreen_now(void) { return spectrum_now() && viz_fullscreen; }
static bool filaments_now(void) { return spectrum_now() && viz_style == SCREENSAVER_VIZ_STYLE_FILAMENTS; }
static bool pulse_now(void) { return spectrum_now() && viz_style == SCREENSAVER_VIZ_STYLE_PULSE_LINES; }
static bool tape_now(void) { return spectrum_now() && viz_style == SCREENSAVER_VIZ_STYLE_TAPE_DECK; }
static bool led_now(void) { return spectrum_now() && viz_style == SCREENSAVER_VIZ_STYLE_LED; }

// The largest picture the folder is read for. Elsewhere that is the panel
// itself, so a picture is drawn as it was made and never shrunk (see
// screensaverpics.h).
//
// The V1 is the exception. Its language files are the ones the upstream
// resource tree shipped, and the note shown when the folder holds nothing
// usable promises pictures up to 480x800. With its own 240x320 panel as the
// limit, the V1 turned every such picture away, and the note sent people
// looking for a mistake that was not theirs. So the V1 takes what the note
// promises. The cover loader brings each picture down to the panel, cropped to
// fill it like an album cover, through the scaled decode album covers use. At
// that size a picture is about 1.1 MB decoded.
#define V1_PICTURE_MAX_W 480
#define V1_PICTURE_MAX_H 800
static int picture_max_w, picture_max_h;

// The picture on screen and, outside the V1 palettes, the blurred block over
// its lower part. Owned here, not by the player: freed here whenever a
// different one is chosen or the screensaver goes away.
static cover_image_t image_pic, image_strip;
static char image_file[512]; // what image_pic was built from

// The one being prepared for the next wake: `next_file` while it is out with
// the loader, and the pixels once they have been collected.
static cover_image_t next_pic, next_strip;
static char next_file[512];
static bool next_ready;	  // next_pic/next_strip hold a collected picture
static bool next_pending; // a request is out with the loader

// ---------------------------------------------------------------------------
// The Framed style
//
// The album source again, but drawn from a copy decoded here instead of from
// the player's: the player's is cropped and enlarged to its own sleeve (or to
// the whole screen, in Immersive), and covering the screensaver's area with it
// is exactly the enlarging that blurs it into blocks. This one is the whole
// picture fitted inside the frame and never enlarged, so it is drawn at one
// pixel to one.
//
// It is asked of the cover loader once the player has its picture, and kept
// until the player lets go of that picture (screensaver_release_artwork), the
// style or the source changes, or the screensaver goes away. As the panel goes
// dark the request rides on the redraw that leaves the next wake's frame in
// the framebuffer, so the decode happens over a screen nobody is looking at
// and the wake opens on the finished copy. Until it lands, the player's own
// sleeve stands in -- the same picture, at most one pixel to one.
// ---------------------------------------------------------------------------

static screensaver_style_t style;
static int frame_side; // the sleeve's side, worked out once (see FRAME_MARGIN_SIDE)

// Owned here, like a folder picture: freed here and nowhere else.
static cover_image_t frame_pic;
static bool frame_pending; // a request is out with the loader
// The loader came back with nothing for the picture now up: a source the
// player could read and this decode could not. Not asked again until the
// picture changes, or every tick would ask once more; the player's own sleeve
// stands in meanwhile.
static bool frame_failed;

// Resizes the strip and gives the picture whatever it should have.
//
// LVGL draws a background image at its own size, centred, and paints whatever
// is left over in the background colour, so a strip even a few pixels taller
// than the blurred block would show a black bar above it and another below.
// The height is therefore taken from the picture, leaving nothing to paint.
//
// In the regular themes an album cover stops where its blurred strip starts.
// A folder photograph already fills the screen, and so does the artwork under
// the V1 palettes' metadata field: that field is translucent, and it is only
// over the sleeve that it means anything.
//
// Cheap, and a no-op unless something has actually changed.
static int cover_box_h;

// The palettes added for the V1 draw the metadata over the sleeve itself:
// the artwork runs the whole panel and a translucent field of the palette's
// own colour is laid over its foot. Dark and Light keep the blurred strip,
// which is the artwork the player already made for that purpose.
static bool metadata_over_art(void) {
	return theme_is_monochrome() || theme_is_tokyo_night();
}

// The album, framed. In every theme the frame stands above the words rather
// than behind them, so the palettes' field and the blurred strip have nothing
// to lie over.
static bool framed_now(void) { return source == SCREENSAVER_SOURCE_ALBUM && style == SCREENSAVER_STYLE_FRAMED; }

static void set_strip_height(int height) {
	if (height <= 0 || height >= screen_h) {
		return;
	}
	if (height != strip_h) {
		strip_h = height;
		lv_obj_set_height(info_strip, strip_h);
		lv_obj_align(info_strip, LV_ALIGN_BOTTOM_MID, 0, 0);
	}
	bool over_art = !framed_now() && (source_uses_pictures() || metadata_over_art());
	int want = over_art ? screen_h : screen_h - strip_h;
	if (want != cover_box_h) {
		cover_box_h = want;
		lv_obj_set_height(cover_box, cover_box_h);
	}
}

bool screensaver_is_visible(void) { return saver && !lv_obj_is_hidden(saver); }
bool screensaver_get_enabled(void) { return enabled; }

bool screensaver_get_show_chevron(void) { return show_chevron; }
void screensaver_set_show_chevron(bool visible) {
	show_chevron = visible;
	config_set_bool("screen", "screensaver_chevron", visible);
	config_save();
	if (chevron_btn) lv_obj_set_hidden(chevron_btn, !visible);
}

static void refresh_content(void);
static void spectrum_reset(void);
static void led_build(void);
static void led_layout(void);
static void spectrum_layout(void);
static void spectrum_apply_backdrop(void);
static void spectrum_apply_idle(bool idle);
screensaver_source_t screensaver_source(void) { return source; }
bool screensaver_get_visualizer(void) { return visualizer_selected; }
void screensaver_set_visualizer(bool on) {
	visualizer_selected = on;
	config_set_bool("screen", "screensaver_visualizer", on);
	config_save();
	if (screensaver_is_visible()) {
		visualizer_enable(VISUALIZER_SCREENSAVER, on && spectrum_now() && power_screen_is_on());
		if (spectrum_now()) lv_timer_resume(spectrum_timer); else { lv_timer_pause(spectrum_timer); spectrum_reset(); }
		refresh_content();
	}
}

screensaver_viz_style_t screensaver_visualizer_style(void) { return viz_style; }

static screensaver_viz_style_t valid_viz_style(int chosen) {
	return chosen >= SCREENSAVER_VIZ_STYLE_NEON && chosen <= SCREENSAVER_VIZ_STYLE_TAPE_DECK
			   ? (screensaver_viz_style_t)chosen : SCREENSAVER_VIZ_STYLE_NEON;
}

bool screensaver_get_visualizer_fullscreen(void) { return viz_fullscreen; }
void screensaver_set_visualizer_fullscreen(bool fullscreen) {
	viz_fullscreen = fullscreen;
	config_set_bool("screen", "screensaver_viz_fullscreen", fullscreen);
	config_save();
	if (screensaver_is_visible()) refresh_content();
}

unsigned screensaver_visualizer_layers(void) { return viz_layers; }
void screensaver_set_visualizer_layers(unsigned layers) {
	layers &= FILAMENTS_ALL;
	if (!layers || layers == viz_layers) return; // keep at least one layer on
	viz_layers = layers;
	config_set_int("screen", "screensaver_visualizer_layers", layers);
	config_save();
}

void screensaver_set_visualizer_style(screensaver_viz_style_t chosen) {
	viz_style = valid_viz_style(chosen);
	config_set_int("screen", "screensaver_visualizer_style", (int)viz_style);
	config_save();
	// The bars are only built once the style is wanted, so the first switch
	// to LED assembles them; from then on this only repaints the field.
	if (viz_style == SCREENSAVER_VIZ_STYLE_LED) {
		led_build();
	}
	if (screensaver_is_visible()) {
		spectrum_reset();
		refresh_content();
	}
}

static void request_next(void);
static void drop_next(void);
static void drop_frame(void);
static void refresh_content(void);

static screensaver_source_t valid_source(int chosen) {
	if (chosen == SCREENSAVER_SOURCE_IMAGES) {
		return SCREENSAVER_SOURCE_IMAGES;
	}
	if (chosen == SCREENSAVER_SOURCE_AUTO) {
		return SCREENSAVER_SOURCE_AUTO;
	}
	return SCREENSAVER_SOURCE_ALBUM;
}

void screensaver_set_source(screensaver_source_t chosen) {
	source = valid_source((int)chosen);
	config_set_int("screen", "screensaver_source", (int)source);
	config_save();
	if (source_uses_pictures()) {
		// The framed copy belongs to the album source; a folder picture never
		// needs it. Auto needs one too, for the moments nothing plays.
		drop_frame();
		// Asked for now rather than at the first screen-off, so the first wake
		// after the option is chosen already has a picture to show.
		request_next();
	} else {
		drop_next();
	}
	if (screensaver_is_visible()) {
		visualizer_enable(VISUALIZER_SCREENSAVER, spectrum_now() && power_screen_is_on());
		if (spectrum_now()) lv_timer_resume(spectrum_timer); else { lv_timer_pause(spectrum_timer); spectrum_reset(); }
		refresh_content();
	}
}

screensaver_style_t screensaver_style(void) { return style; }

void screensaver_set_style(screensaver_style_t chosen) {
	style = chosen == SCREENSAVER_STYLE_FRAMED ? SCREENSAVER_STYLE_FRAMED : SCREENSAVER_STYLE_FILL;
	config_set_int("screen", "screensaver_style", (int)style);
	config_save();
	// Nothing is asked for here. The framed copy is asked for by the first
	// redraw that wants one: the one below when the screensaver is up, else
	// the one that leaves it in the framebuffer as the panel next goes dark --
	// and the player's sleeve stands in should a wake come before it lands.
	if (style != SCREENSAVER_STYLE_FRAMED) {
		drop_frame();
	}
	if (screensaver_is_visible()) {
		refresh_content();
	}
}

void screensaver_set_card_root(const char *root) { screensaverpics_set_root(root); }

bool screensaver_has_images(void) { return screensaverpics_any(picture_max_w, picture_max_h); }

// Picks the next picture and puts it out to decode. Called as the panel goes
// dark, which is the whole point: the card read and the JPEG happen on the
// loader thread at background priority over a screen nobody is looking at.
//
// A no-op while one is already in hand or in flight, so the repeated wake-hook
// calls cost nothing.
static void request_next(void) {
	if (!source_uses_pictures() || next_ready || next_pending) {
		return;
	}
	char chosen[sizeof(next_file)];
	if (!screensaverpics_pick(image_file, picture_max_w, picture_max_h, chosen, sizeof(chosen))) {
		// The folder gave nothing at all -- emptied, or the card taken out.
		// What is already up stays up: it is still a picture, and black is not.
		return;
	}
	snprintf(next_file, sizeof(next_file), "%s", chosen);
	next_pending = true;
	coverloader_request_screensaver(next_file, screen_w, screen_h, screen_w, DEFAULT_STRIP_H);
}

// Takes delivery of a finished decode, if there is one. Cheap and non-blocking:
// called at every wake and on the tick while the screensaver is up.
static void collect_next(void) {
	if (!next_pending) {
		return;
	}
	bool finished = false;
	cover_image_t pic = {0}, strip = {0};
	bool found = coverloader_take_screensaver(&pic, &strip, &finished);
	if (!finished) {
		return;
	}
	next_pending = false;
	if (!found) {
		// It passed the header check and still would not decode. Forgotten, so
		// the next request picks another rather than retrying this one.
		next_file[0] = '\0';
		return;
	}
	cover_free(&next_pic);
	cover_free(&next_strip);
	next_pic = pic;
	next_strip = strip;
	next_ready = true;
}

static void drop_next(void) {
	if (next_pending) {
		coverloader_release_screensaver();
		next_pending = false;
	}
	cover_free(&next_pic);
	cover_free(&next_strip);
	next_ready = false;
	next_file[0] = '\0';
}

static void drop_image(void) {
	cover_free(&image_pic);
	cover_free(&image_strip);
	image_file[0] = '\0';
}

// Asks for the framed copy of the picture the player has up, when the Framed
// style wants one and none is in hand or on its way. Only once the player has
// that picture: a track with no artwork then costs nothing, and the path asked
// for is the one the player actually read it from -- a live stream's icon
// rather than the stream. A no-op otherwise, so it is safe at every redraw.
static void request_frame(void) {
	if (!enabled || !framed_now() || frame_pic.pixels || frame_pending || frame_failed || frame_side < 2) {
		return;
	}
	const char *path = player_cover_path();
	if (!path) {
		return;
	}
	frame_pending = true;
	coverloader_request_frame(path, frame_side, frame_side);
}

// Off the screen first, then freed: LVGL keeps drawing from the buffer it was
// given, and freeing it while it is still the widget's source is a
// use-after-free at the next redraw (see promote_next).
static void free_frame_pic(void) {
	if (cover_img && lv_image_get_src(cover_img) == &frame_pic.dsc) {
		lv_image_set_src(cover_img, NULL);
	}
	cover_free(&frame_pic);
}

// Takes delivery of a finished framed decode, if there is one. Cheap and
// non-blocking. True when a new picture came in, which the caller then puts up:
// unlike a folder picture this one may change while it is looked at, since it
// is the same artwork as the stand-in it replaces, only sharper.
static bool collect_frame(void) {
	if (!frame_pending) {
		return false;
	}
	bool finished = false;
	cover_image_t pic = {0};
	bool found = coverloader_take_frame(&pic, &finished);
	if (!finished) {
		return false;
	}
	frame_pending = false;
	if (!found) {
		frame_failed = true;
		return false;
	}
	// Empty by construction -- a request is only made with nothing in hand --
	// but whatever was there would be leaked, or drawn from after this.
	free_frame_pic();
	frame_pic = pic;
	return true;
}

static void drop_frame(void) {
	if (frame_pending) {
		coverloader_release_frame();
		frame_pending = false;
	}
	free_frame_pic();
	frame_failed = false;
}

void screensaver_set_enabled(bool on) {
	enabled = on;
	config_set_bool("screen", "screensaver", on);
	config_save();
	if (!on) {
		if (screensaver_is_visible()) {
			screensaver_hide(); // frees what is held on its way out
		} else {
			drop_next();
			drop_frame();
		}
	}
}

// ---------------------------------------------------------------------------
// what it shows
// ---------------------------------------------------------------------------

static void refresh_clock(void) {
	if (!clock_label) {
		return;
	}
	if (!clock_is_set()) {
		lv_label_set_text(clock_label, "--:--");
		return;
	}
	time_t now = time(NULL);
	struct tm local;
	localtime_r(&now, &local);
	char text[16];
	clock_format_hm(text, sizeof(text), local.tm_hour, local.tm_min);
	lv_label_set_text(clock_label, text);
}

// What refresh_content() last drew, so the tick below can tell an idle moment
// from a track that changed while the screensaver was up.
static char shown_file[512];
static const void *shown_cover;
// Whether music was playing when refresh_content() last drew. Auto swaps its
// layer on this, so the tick watches it as well as the track.
static bool shown_playing;

static void spectrum_sync(void) {
	bool wanted = spectrum_now() && power_screen_is_on();
	visualizer_enable(VISUALIZER_SCREENSAVER, wanted);
	if (wanted) {
		lv_timer_resume(spectrum_timer);
	} else {
		lv_timer_pause(spectrum_timer);
		spectrum_reset();
	}
}

// Runs while the screensaver is up. The clock is the obvious reason, but the
// important one is the track: the player frees its artwork at every track
// change and calls screensaver_release_artwork(), which blanks the picture, so
// this check is what puts the new one back.
static void clock_timer_cb(lv_timer_t *timer) {
	(void)timer;

	// Takes delivery of a decode that landed after the wake had already given
	// up on it -- a short dark spell, or a slow card. It is only stored, never
	// swapped in: the picture must not change while it is being looked at.
	collect_next();
	// The framed copy is the exception, and goes straight up: it is the
	// picture already on screen, only drawn from a sharper copy.
	bool framed_arrived = collect_frame();

	if (!screensaver_is_visible()) {
		refresh_clock();
		return;
	}

	device_state_t state;
	device_state_get(&state);
	bool playing = state.status == AUDIO_STATUS_PLAYING;

	// Auto swaps between the visualizer and a folder picture on this alone,
	// and it has to be seen even in full screen, where the clock below is
	// hidden and the early return would otherwise swallow it.
	if (source == SCREENSAVER_SOURCE_AUTO && playing != shown_playing) {
		spectrum_sync();
		refresh_content(); // refreshes the clock on its way through
		return;
	}

	if (fullscreen_now()) return;

	const void *cover = player_cover_image();

	const char *now = state.live ? state.metadata.title : state.current_file;
	if (framed_arrived || strcmp(now, shown_file) != 0 || cover != shown_cover) {
		refresh_content(); // refreshes the clock on its way through
		return;
	}

	refresh_clock();
}

// Puts the prepared picture on screen. Unlike the album source this owns its
// pixels, so the swap is the careful part: LVGL keeps drawing from the buffer
// it was given, and freeing the old one while it is still the widget's source
// is a use-after-free at the next redraw. Off the screen first, then free.
static void promote_next(void) {
	if (!next_ready) {
		return;
	}
	lv_image_set_src(cover_img, NULL);
	lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
	cover_free(&image_pic);
	cover_free(&image_strip);
	image_pic = next_pic;
	image_strip = next_strip;
	snprintf(image_file, sizeof(image_file), "%s", next_file);

	memset(&next_pic, 0, sizeof(next_pic));
	memset(&next_strip, 0, sizeof(next_strip));
	next_ready = false;
	next_file[0] = '\0';
}

// The V1 palettes replace the artwork-derived blur beneath their metadata with
// a fixed translucent field: black for Amber and OLED, Tokyo Night's
// blue-black panel. Either keeps the palette's ink legible over every sleeve while still
// letting the cover show through behind it. The other themes keep the blurred
// copy, or plain black when there is no artwork to blur.
static void set_info_strip_backdrop(const lv_image_dsc_t *backdrop) {
	if (framed_now()) {
		// Framed keeps the words off the artwork altogether, so there is
		// nothing for a field or a strip to do: they are read on the page
		// itself, whichever page that is (see set_page_backdrop).
		lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
		lv_obj_set_style_bg_opa(info_strip, LV_OPA_TRANSP, 0);
		return;
	}

	if (theme_is_monochrome()) {
		lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
		lv_obj_set_style_bg_color(info_strip, lv_color_black(), 0);
		lv_obj_set_style_bg_opa(info_strip, AMBER_STRIP_OPA, 0);
		return;
	}

	if (theme_is_tokyo_night()) {
		lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
		lv_obj_set_style_bg_color(info_strip, theme()->panel, 0);
		lv_obj_set_style_bg_opa(info_strip, TOKYO_STRIP_OPA, 0);
		return;
	}

	if (backdrop) {
		lv_obj_set_style_bg_image_src(info_strip, backdrop, 0);
		lv_obj_set_style_bg_opa(info_strip, LV_OPA_TRANSP, 0);
	} else {
		lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
		lv_obj_set_style_bg_color(info_strip, lv_color_black(), 0);
		lv_obj_set_style_bg_opa(info_strip, LV_OPA_60, 0);
	}
}

// What the whole page is drawn on behind a framed sleeve, in Dark and Light:
// the player's blurred copy of the artwork, when the player made it the size
// of the screen -- on the V1 it does for every arrangement but Immersive,
// whose blur is a band. NULL puts back the plain page colour. Borrowed exactly
// like the sleeve, so it is let go of in the same places: the release hook,
// and the screensaver going away.
static void set_page_backdrop(const lv_image_dsc_t *backdrop) {
	if (lv_obj_get_style_bg_image_src(saver, LV_PART_MAIN) != backdrop) {
		lv_obj_set_style_bg_image_src(saver, backdrop, 0);
	}
}

// The metadata field's ink, by palette. Amber takes the cream, amber and
// signal-orange roles sampled from its reference Now Playing screen, and OLED
// the white and grey steps of its own deck; Tokyo Night takes the violet it
// gives the deck's track name, the cyan it gives the artist line and its own
// accent blue for the time. Dark and Light have no
// field of their own: they keep the light type they have always worn over the
// blurred strip, whatever the page behind them is.
static lv_color_t chevron_ink(void) {
	return metadata_over_art() && !fullscreen_now() ? theme_player_chrome_color(THEME_PLAYER_CHROME_CHEVRON)
												  : lv_color_white();
}

static void screensaver_refresh_theme(void) {
	if (!saver) {
		return;
	}

	bool mono = theme_is_monochrome(); // Amber on Black and OLED
	bool tokyo = theme_is_tokyo_night();
	bool field = mono || tokyo;

	// The page behind everything. Where there is a field it is the palette's own
	// background -- both the ground the note sits on when a track has no artwork
	// and the colour the translucent field is read against; black otherwise,
	// which is what the blurred strip is built to sit on.
	lv_color_t page = spectrum_now() ? lv_color_black() : (field ? theme()->screen_bg : lv_color_black());
	lv_obj_set_style_bg_color(saver, page, 0);
	if (cover_box) {
		lv_obj_set_style_bg_color(cover_box, page, 0);
	}

	// What the words and the marks are drawn in. Over a field they take the
	// roles the palette's own Now Playing deck gives the same things: the
	// track name's colour for the title, the artist line's for the artist --
	// which is Amber's amber and Tokyo Night's cyan, the one place the two
	// palettes ask a different colour of the same role -- the accent for the
	// time and the deck's quiet chevron for the way out.
	lv_color_t ink_title = lv_color_white();
	lv_color_t ink_artist = lv_color_make(200, 200, 200);
	lv_color_t ink_clock = lv_color_white();
	if (field) {
		ink_title = theme_player_chrome_color(THEME_PLAYER_CHROME_PRIMARY);
		ink_artist = tokyo ? theme_semantic_color(THEME_SEMANTIC_CYAN)
						   : theme_player_chrome_color(THEME_PLAYER_CHROME_SECONDARY);
		ink_clock = theme()->accent;
	}

	if (cover_placeholder) {
		// The note in the middle of a screen with no artwork: the monochrome
		// palettes' secondary deck role, the palette's own secondary text
		// everywhere else.
		lv_obj_set_style_image_recolor(cover_placeholder,
									   mono ? theme_player_chrome_color(THEME_PLAYER_CHROME_SECONDARY)
											 : theme()->text_secondary,
									   0);
	}
	if (title_label) {
		lv_obj_set_style_text_color(title_label, ink_title, 0);
	}
	if (artist_label) {
		lv_obj_set_style_text_color(artist_label, ink_artist, 0);
	}
	if (clock_label) {
		lv_obj_set_style_text_color(clock_label, ink_clock, 0);
	}
	if (chevron_icon) {
		lv_obj_set_style_image_recolor(chevron_icon, chevron_ink(), 0);
	}
	if (idle_note) {
		// The note shown while nothing plays wears the accent, like the rail
		// it replaces.
		lv_obj_set_style_image_recolor(idle_note, theme()->accent, 0);
	}

	// A theme can change while this is on screen. Reapply the source-specific
	// field immediately, so a blurred frame never survives into a palette that
	// has one of its own.
	if (screensaver_is_visible()) {
		refresh_content();
	}
}

// Fill, and pictures from the folder: the frame is the whole artwork area,
// square-cornered, so whatever is drawn in it is cropped by the area's own
// edges, on the page colour.
static void frame_fill(void) {
	lv_obj_set_size(frame_box, lv_pct(100), lv_pct(100));
	lv_obj_set_style_radius(frame_box, 0, 0);
	lv_obj_set_style_clip_corner(frame_box, false, 0);
	lv_obj_set_style_bg_opa(cover_box, LV_OPA_COVER, 0);
	set_page_backdrop(NULL);
}

// Whether a picture of the player's is a sleeve -- square, give or take the
// odd pixel of rounding -- rather than Immersive's crop to the screen's shape,
// which framed would be a slice of the record rather than the record.
static bool is_sleeve(const lv_image_dsc_t *pic) {
	int w = (int)pic->header.w, h = (int)pic->header.h;
	int longer = w > h ? w : h;
	int diff = w > h ? w - h : h - w;
	return w > 0 && h > 0 && diff * 50 <= longer;
}

// The Framed style. Nothing is decoded here either: the copy made for the
// frame is drawn when it has landed, the player's sleeve until then.
static void draw_framed(const lv_image_dsc_t *backdrop) {
	set_strip_height(DEFAULT_STRIP_H);
	request_frame();

	const lv_image_dsc_t *pic = NULL;
	if (frame_pic.pixels) {
		pic = &frame_pic.dsc;
	} else if (shown_cover && is_sleeve(shown_cover)) {
		pic = shown_cover;
	}

	if (pic) {
		// One pixel to one, or smaller -- never larger. The copy made here is
		// already the frame's size, or smaller when the file's picture is,
		// and that is drawn as it is. The player's sleeve can be a few pixels
		// short of the frame (156 against 160 on the V1), which is left as it
		// is for the moment it is up, or larger (the 480 px sleeve of the
		// regular panels), which is brought down to fit.
		int w = (int)pic->header.w, h = (int)pic->header.h;
		int32_t scale = LV_SCALE_NONE;
		if (w > frame_side || h > frame_side) {
			int32_t by_w = (LV_SCALE_NONE * frame_side) / w;
			int32_t by_h = (LV_SCALE_NONE * frame_side) / h;
			scale = by_w < by_h ? by_w : by_h;
		}
		// The frame is the picture's drawn size, so its rounded corners are
		// the picture's corners. Rounded down: a frame a pixel smaller than a
		// resampled picture crops that pixel, where one a pixel larger would
		// show a line of page down one side.
		int shown_w = (int)((w * scale) / LV_SCALE_NONE);
		int shown_h = (int)((h * scale) / LV_SCALE_NONE);
		lv_obj_set_size(frame_box, shown_w > 0 ? shown_w : 1, shown_h > 0 ? shown_h : 1);
		lv_obj_set_style_radius(frame_box, FRAME_RADIUS, 0);
		lv_obj_set_style_clip_corner(frame_box, true, 0);
		lv_image_set_src(cover_img, pic);
		lv_image_set_scale(cover_img, (uint32_t)scale);
		lv_obj_set_hidden(cover_img, false);
		lv_obj_set_hidden(cover_placeholder, true);
	} else {
		lv_image_set_src(cover_img, NULL);
		lv_obj_set_hidden(cover_img, true);
		lv_obj_set_hidden(cover_placeholder, false);
	}

	// The page: the blurred copy behind everything in Dark and Light when the
	// player has one the size of the screen, the page colour otherwise -- and
	// always the page colour in the palettes, whose page is a colour by design.
	bool blur = !metadata_over_art() && backdrop && (int)backdrop->header.w == screen_w &&
				(int)backdrop->header.h == screen_h;
	set_page_backdrop(blur ? backdrop : NULL);
	lv_obj_set_style_bg_opa(cover_box, blur ? LV_OPA_TRANSP : LV_OPA_COVER, 0);
	set_info_strip_backdrop(NULL); // framed: no strip of its own
}

// Draws whatever is currently held. Nothing is decoded here.
static void draw_from_folder(void) {
	frame_fill();
	set_strip_height(DEFAULT_STRIP_H);

	if (image_pic.pixels) {
		lv_image_set_src(cover_img, &image_pic.dsc);
		// Already built at screen size by cover_load_screensaver_images: no
		// zoom to apply, and none to leave over from the album source.
		lv_image_set_scale(cover_img, 256);
		lv_obj_set_hidden(cover_img, false);
		lv_obj_set_hidden(cover_placeholder, true);
	} else {
		// An empty folder, or a card that is not there. The note in the middle
		// of a black screen, which is what the album source shows for a track
		// with no artwork -- the same screen, missing the same thing.
		lv_image_set_src(cover_img, NULL);
		lv_obj_set_hidden(cover_img, true);
		lv_obj_set_hidden(cover_placeholder, false);
	}

	set_info_strip_backdrop(image_strip.pixels ? &image_strip.dsc : NULL);
}

// The artwork is the player's own, already decoded for this track: borrowed
// for as long as the screensaver is up and dropped the moment it goes down,
// so a track change while it is hidden can never leave a stale pointer here.
// A picture from the folder is the other way round -- owned here, decoded here
// and freed here -- and so is the Framed style's copy of the artwork, which
// the player's sleeve only stands in for until it lands.
static void refresh_content(void) {
	bool viz = spectrum_now();
	bool full = fullscreen_now();
	shown_playing = spectrum_music_playing();
	lv_obj_set_hidden(info_strip, full);
	lv_obj_set_style_bg_opa(chevron_btn, full ? LV_OPA_60 : LV_OPA_TRANSP, 0);
	lv_obj_set_style_image_recolor(chevron_icon, chevron_ink(), 0);
	spectrum_layout();
	lv_obj_set_hidden(spectrum, !viz);
	lv_obj_set_hidden(cover_box, viz);
	if (viz) {
		spectrum_sync(); // the layer going up is the one being fed: start or stop the tick with it
		set_page_backdrop(NULL);
		lv_obj_set_style_bg_color(saver, lv_color_black(), 0);
		lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
		lv_obj_set_style_bg_opa(info_strip, LV_OPA_TRANSP, 0);
		spectrum_apply_idle(!spectrum_music_playing());
		spectrum_apply_backdrop();
		if (full) return;
	}

	device_state_t state;
	device_state_get(&state);

	// Recorded before anything is drawn from it, so what the tick above
	// compares against is exactly what ended up on screen. A live stream has no
	// file, so the station name stands in; without it every radio would look
	// identical to the tick and a change of station would never redraw.
	snprintf(shown_file, sizeof(shown_file), "%s",
			 state.live ? state.metadata.title : state.current_file);

	// The placeholder behind a missing cover says what kind of thing is
	// playing: a note for a track, a radio for a stream.
	if (cover_placeholder) {
		lv_image_set_src(cover_placeholder, state.live ? &icon_radio_player : &icon_music_note);
		// The radio glyph can arrive at full resolution from an icon set;
		// the note arrives downscaled, and 128 px is its built-in size.
		theme_icon_fit_scale(cover_placeholder, lv_image_get_src(cover_placeholder), 128);
	}

	if (state.live) {
		scrolltext_set(title_label, state.metadata.title);
		scrolltext_set(artist_label, state.metadata.artist);
	} else if (state.current_file[0]) {
		const char *slash = strrchr(state.current_file, '/');
		scrolltext_set(title_label, state.metadata.title[0] ? state.metadata.title
															: (slash ? slash + 1 : state.current_file));
		// A podcast episode has the show's own name in its artist field, because
		// that is the line the player and the queue want under the episode. Here
		// the line names the podcast's author instead, which only the sidecar
		// knows -- and the player already reads it for its own star. Anything
		// else, or an episode from a hand-copied file with no sidecar, keeps the
		// artist the tags give.
		podcast_feed_t feed;
		const char *artist = player_current_podcast_feed(NULL, &feed) && feed.author[0]
								? feed.author
								: metadata_shown_artist(&state.metadata);
		scrolltext_set(artist_label, artist);
	} else {
		scrolltext_set(title_label, "");
		scrolltext_set(artist_label, "");
	}

	// Recorded whatever is being drawn: the tick above compares it to notice a
	// track change, and in Images mode a track change still has to redraw the
	// title -- it just must not change the picture.
	shown_cover = player_cover_image();

	if (viz) {
		set_strip_height(DEFAULT_STRIP_H);
		refresh_clock();
		return;
	}
	lv_obj_set_style_bg_color(saver, metadata_over_art() ? theme()->screen_bg : lv_color_black(), 0);
	if (source_uses_pictures()) {
		draw_from_folder();
		refresh_clock();
		return;
	}

	const lv_image_dsc_t *backdrop = player_backdrop_image();
	if (framed_now()) {
		draw_framed(backdrop);
		refresh_clock();
		return;
	}

	// The strip first: in the regular themes the artwork is scaled into the
	// area above it. The two V1 palettes settle the same panel height, but
	// overlay it on a full-screen cover so their translucent field really has
	// the sleeve under it.
	frame_fill();
	// The player's blurred copy is as tall as whatever shows it, and one
	// arrangement shows it behind the whole screen: a strip that tall is the
	// screen, so that one keeps the default height and takes the top of the
	// picture instead. The two V1 palettes deliberately never borrow that
	// blurred copy -- their field is a colour, not a blur.
	int strip_from_backdrop = backdrop ? (int)backdrop->header.h : 0;
	set_strip_height(!metadata_over_art() && strip_from_backdrop > 0 && strip_from_backdrop < screen_h
														 ? strip_from_backdrop : DEFAULT_STRIP_H);
	const lv_image_dsc_t *cover = shown_cover;
	if (cover) {
		lv_image_set_src(cover_img, cover);
		// Fill the available artwork area, cropping the overflow: a letterboxed
		// cover with black bars would look like a bug, not a screensaver. Under
		// a field the whole screen is artwork, the field included.
		int image_h = metadata_over_art() ? screen_h : screen_h - strip_h;
		int32_t zoom_w = (256 * screen_w) / (int32_t)cover->header.w;
		int32_t zoom_h = (256 * image_h) / (int32_t)cover->header.h;
		lv_image_set_scale(cover_img, zoom_w > zoom_h ? zoom_w : zoom_h);
		lv_obj_set_hidden(cover_img, false);
		lv_obj_set_hidden(cover_placeholder, true);
	} else {
		lv_image_set_src(cover_img, NULL);
		lv_obj_set_hidden(cover_img, true);
		lv_obj_set_hidden(cover_placeholder, false);
	}

	// In Amber and Tokyo Night this clears the blurred artwork and puts the
	// palette's translucent field in its place.
	set_info_strip_backdrop(backdrop);

	refresh_clock();
}

// ---------------------------------------------------------------------------
// raising and dismissing
// ---------------------------------------------------------------------------

static void anim_y_cb(void *obj, int32_t v);

void screensaver_show(void) {
	if (!saver || !enabled || screensaver_is_visible()) {
		return;
	}

	collect_next();
	promote_next();
	collect_frame();
	refresh_content();
	lv_anim_delete(saver, anim_y_cb);
	lv_obj_set_y(saver, 0);
	lv_obj_set_hidden(saver, false);
	lv_obj_move_foreground(saver);
	lv_timer_resume(clock_timer);
	if (spectrum_now()) { visualizer_enable(VISUALIZER_SCREENSAVER, power_screen_is_on()); lv_timer_resume(spectrum_timer); }
}

// Everything that has to happen once it is really gone, whether it was
// dismissed by a tap, by a finished swipe, or by switching the option off.
static void finish_hide(void) {
	lv_obj_set_hidden(saver, true);
	lv_obj_set_y(saver, 0);
	lv_timer_pause(clock_timer);
	lv_timer_pause(spectrum_timer);
	visualizer_enable(VISUALIZER_SCREENSAVER, false);
	spectrum_reset();
	// Let go of the player's pixels: it frees them at the next track change,
	// and nothing here may still be pointing at them by then. The picture owned
	// here goes too -- about a megabyte, and the device is in use again, which
	// is exactly when that megabyte is worth having back.
	lv_image_set_src(cover_img, NULL);
	lv_obj_set_style_bg_image_src(info_strip, NULL, 0);
	set_page_backdrop(NULL);
	drop_image();
	// The one being prepared goes too. It is another megabyte, the device is in
	// use again, and the next screen-off asks for a fresh one anyway.
	drop_next();
	// And the framed copy, for the same reason: the track may well change
	// before the next screen-off, which asks for its own.
	drop_frame();
	power_notify_activity(); // dismissing it counts as using the device

	// Resume video if it was paused for the screensaver/screen-off.
	if (videoplayer_ui_is_suspended()) {
		videoplayer_ui_resume();
	}
}

static void anim_y_cb(void *obj, int32_t v) { lv_obj_set_y((lv_obj_t *)obj, v); }

// Where the slide currently running is headed. Held explicitly rather than read
// back from the final coordinate: LVGL can finish an animation a pixel or four
// short of its end value, which would answer "did it leave?" with a no and
// leave the screensaver technically visible off-screen forever.
static bool sliding_out;

static void slide_done_cb(lv_anim_t *a) {
	(void)a;
	if (sliding_out) {
		finish_hide();
	} else {
		lv_obj_set_y(saver, 0); // exactly home, whatever the last frame did
	}
}

// Animates the last stretch after the finger lets go: up and away, or back
// down into place.
static void slide_to(int y) {
	lv_anim_delete(saver, anim_y_cb);
	sliding_out = (y != 0);
	lv_anim_t a;
	lv_anim_init(&a);
	lv_anim_set_var(&a, saver);
	lv_anim_set_exec_cb(&a, anim_y_cb);
	lv_anim_set_values(&a, lv_obj_get_y(saver), y);
	lv_anim_set_duration(&a, DISMISS_ANIM_MS);
	lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
	lv_anim_set_completed_cb(&a, slide_done_cb);
	lv_anim_start(&a);
}

bool screensaver_prepare(void) {
	if (!saver || !enabled) {
		return false;
	}
	// Called once as the panel goes dark and again as it lights up, and the two
	// do different work. Going dark is when the next picture is asked for: the
	// screen is about to be off, the loader thread has it to itself, and nobody
	// is waiting. Lighting up is when it is collected and swapped in -- no card,
	// no decode, nothing between the button and the backlight.
	bool waking = power_screen_is_on();
	if (!waking) { visualizer_enable(VISUALIZER_SCREENSAVER, false); spectrum_reset(); }
	else spectrum_sync();

	if (screensaver_is_visible()) {
		collect_next();
		if (waking) {
			promote_next();
		}
		// Framed, the redraw below also asks for the framed copy as the panel
		// goes dark, if there is none yet -- and on the way back puts up the
		// one decoded meanwhile, before the first frame reaches the glass.
		collect_frame();
		refresh_content();
	} else {
		screensaver_show(); // collects and promotes on its way through
	}

	if (!waking) {
		request_next();
	}
	return screensaver_is_visible();
}

void screensaver_release_artwork(void) {
	if (!cover_img) {
		return;
	}
	if (source_uses_pictures()) {
		// Nothing here is the player's: it can free its artwork without this
		// screen losing anything, and blanking the picture would put a black
		// screen up for no reason. Auto is the same while it shows a picture,
		// and while it shows the spectrum there is no artwork to blank either.
		return;
	}

	// Whatever was on screen is gone; the tick above has to see a difference
	// so it puts the new track's picture up rather than leaving black.
	shown_cover = NULL;
	shown_file[0] = '\0';
	// Whatever happens next, nothing here may still be pointing at the
	// player's buffers when it frees them -- the page behind a framed sleeve
	// included, which is the player's blurred copy.
	lv_image_set_src(cover_img, NULL);
	lv_obj_set_hidden(cover_img, true);
	lv_obj_set_hidden(cover_placeholder, false);
	set_info_strip_backdrop(NULL);
	set_page_backdrop(NULL);
	// The player only lets go of a picture that is changing, so the framed
	// copy of it is out of date, and so is any copy still on its way. Both go;
	// the redraw asks for the next one once the player has it.
	drop_frame();
}

void screensaver_hide(void) {
	if (!saver || !screensaver_is_visible()) {
		return;
	}
	slide_to(-screen_h);
}

// The swipe up, following the finger the whole way: the screensaver slides
// with it, and the release decides whether it carries on off the top or falls
// back into place. Same feel as the control centre.
static void drag_cb(lv_event_t *e) {
	static lv_point_t start;
	static bool tracking;
	static bool engaged;

	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}

	lv_event_code_t code = lv_event_get_code(e);
	if (code == LV_EVENT_PRESSED) {
		// Count the start of the swipe once. power.c deliberately does not
		// trust LVGL's continuously refreshed pointer timestamp while this
		// lock screen is visible, so a held touch in a pocket cannot keep
		// the backlight on indefinitely.
		power_notify_activity();
		lv_indev_get_point(indev, &start);
		lv_anim_delete(saver, anim_y_cb);
		tracking = true;
		engaged = false;
		return;
	}
	if (!tracking) {
		return;
	}

	lv_point_t point;
	lv_indev_get_point(indev, &point);
	int dy = point.y - start.y;

	if (code == LV_EVENT_PRESSING) {
		if (!engaged) {
			if (dy > -DRAG_ENGAGE_PX) {
				return; // not (yet) an upward drag
			}
			engaged = true;
		}
		// Only upward: dragging down does not pull it off the bottom.
		lv_obj_set_y(saver, dy < 0 ? dy : 0);
		return;
	}

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		tracking = false;
		if (!engaged) {
			return;
		}
		engaged = false;
		// A quarter of the screen of travel and it goes; short of that it
		// falls back.
		slide_to(dy < -screen_h / 4 ? -screen_h : 0);
	}
}

// The field the spectrum is drawn on: plain black for Neon, whose bars carry
// the theme's own colour, and the analyzer's dark red for LED -- darker at the
// top, glowing toward the floor the way a backlit LED board does.
static void spectrum_apply_backdrop(void) {
	if (!spectrum) {
		return;
	}
	if (led_now()) {
		lv_obj_set_style_bg_color(spectrum, lv_color_make(14, 0, 0), 0);
		lv_obj_set_style_bg_grad_color(spectrum, lv_color_make(52, 4, 3), 0);
		lv_obj_set_style_bg_grad_dir(spectrum, LV_GRAD_DIR_VER, 0);
	} else {
		lv_obj_set_style_bg_color(spectrum, lv_color_black(), 0);
		lv_obj_set_style_bg_grad_dir(spectrum, LV_GRAD_DIR_NONE, 0);
	}
	lv_obj_set_hidden(spectrum_rail, spectrum_idle || led_now() || filaments_now() || pulse_now() || tape_now());
	// The LED grid is one layer so it can be swapped for Neon's whole: its
	// segments are never hidden one by one, only recoloured between lit and
	// the dark red of an unlit slot. It goes with the rest of the bars when
	// nothing is playing, leaving the field to the note.
	if (led_built) {
		lv_obj_set_hidden(led_layer, !led_now() || spectrum_idle);
	}
}

// The unlit slot: the dark red ghost every bar shows of the segment that
// would light there, faint enough to read as the board behind the LEDs and
// slightly transparent, so the glow of a neighbouring lit stack washes over
// it the way the reference frame's does.
#define LED_UNLIT lv_color_make(78, 8, 3)
#define LED_UNLIT_OPA LV_OPA_80

// The lit palette, sampled off the reference frame: the body of a bar is one
// bright orange, the bottom few segments brighten through yellow to white
// where the board's light pools at the floor, and the top runs a shade
// deeper.
static lv_color_t led_segment_color(int seg) {
	if (seg < 1) {
		return lv_color_make(255, 255, 240);
	}
	if (seg < 2) {
		return lv_color_make(255, 245, 175);
	}
	if (seg < 3) {
		return lv_color_make(255, 228, 110);
	}
	if (seg < 4) {
		return lv_color_make(255, 208, 60);
	}
	if (seg < 5) {
		return lv_color_make(255, 190, 30);
	}
	if (seg < 13) {
		return lv_color_make(255, 172, 8);
	}
	return lv_color_make(255, 152, 2);
}

// The LED grid: sixteen bars shoulder to shoulder, the full width of the
// panel, their segments stacked from a baseline just above the metadata
// strip right up to the top edge of the screen -- every slot placed by its
// share of the baseline, so neither the top nor the right can be left with
// a margin the reference frame never has. Built the first time the style is
// wanted (see led_built). Everything sits in one layer so the style can swap
// the whole grid for Neon's; the glows are made first so they paint under
// every segment.
static void led_build(void) {
	if (led_built) {
		return;
	}
	led_built = true;

	led_cell = LV_MAX(4, screen_w / VISUALIZER_LED_BANDS);

	led_layer = lv_obj_create(spectrum);
	// Right after the rail and Neon's bars, before the idle note, so the
	// spectrum's first children keep their places whatever order the two
	// grids were built in.
	lv_obj_move_to_index(led_layer, 1 + VISUALIZER_BANDS * 24);
	lv_obj_set_pos(led_layer, 0, 0);
	lv_obj_set_style_bg_opa(led_layer, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(led_layer, 0, 0);
	lv_obj_set_style_radius(led_layer, 0, 0);
	lv_obj_set_style_pad_all(led_layer, 0, 0);
	lv_obj_set_scrollable(led_layer, false);
	lv_obj_set_clickable(led_layer, false);
	lv_obj_set_hidden(led_layer, true);

	// The glow columns first: a warm shaft of light as tall as each bar's
	// lit stack, its shadow the halo that bleeds into the gaps between
	// segments and out over the ghosts of the bars beside it.
	for (int b = 0; b < VISUALIZER_LED_BANDS; b++) {
		lv_obj_t *glow = lv_obj_create(led_layer);
		led_glow[b] = glow;
		lv_obj_set_style_bg_color(glow, lv_color_make(255, 56, 2), 0);
		lv_obj_set_style_bg_grad_color(glow, lv_color_make(255, 16, 0), 0);
		lv_obj_set_style_bg_grad_dir(glow, LV_GRAD_DIR_VER, 0);
		lv_obj_set_style_bg_opa(glow, LV_OPA_60, 0);
		lv_obj_set_style_border_width(glow, 0, 0);
		lv_obj_set_style_radius(glow, 0, 0);
		lv_obj_set_style_shadow_width(glow, led_cell, 0);
		lv_obj_set_style_shadow_opa(glow, LV_OPA_50, 0);
		lv_obj_set_style_shadow_color(glow, lv_color_make(255, 44, 0), 0);
		lv_obj_set_clickable(glow, false);
		lv_obj_set_hidden(glow, true);
	}

	for (int b = 0; b < VISUALIZER_LED_BANDS; b++) {
		for (int y = 0; y < LED_SEGMENTS; y++) {
			lv_obj_t *segment = lv_obj_create(led_layer);
			led_segments[b][y] = segment;
			lv_obj_set_style_bg_color(segment, LED_UNLIT, 0);
			lv_obj_set_style_bg_opa(segment, LED_UNLIT_OPA, 0);
			lv_obj_set_style_border_width(segment, 0, 0);
			lv_obj_set_style_radius(segment, 0, 0);
			lv_obj_set_clickable(segment, false);
		}
		// The cap: a bright sliver that rides the peak above the bar while
		// the music falls away under it, then goes with it. It brings no
		// bloom of its own -- the halo is the glow column's, the red one
		// the board casts, not the grey fog a bright shadow leaves.
		lv_obj_t *cap = lv_obj_create(led_layer);
		led_peak_obj[b] = cap;
		lv_obj_set_width(cap, led_cell - 2);
		lv_obj_set_x(cap, b * led_cell + 1);
		lv_obj_set_style_bg_color(cap, lv_color_make(255, 232, 165), 0);
		lv_obj_set_style_bg_opa(cap, LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(cap, 0, 0);
		lv_obj_set_style_radius(cap, 0, 0);
		lv_obj_set_clickable(cap, false);
		lv_obj_set_hidden(cap, true);
		led_peak_shown[b] = -1;
	}
	if (spectrum_h) led_layout();
}

static void led_layout(void) {
	led_base_y = spectrum_h - screen_h / 40;
	lv_obj_set_size(led_layer, screen_w, spectrum_h);
	// Divide the baseline into 24 slots; the top one touches the panel edge.
	for (int y = 0; y < LED_SEGMENTS; y++) {
		led_row_top[y] = (LED_SEGMENTS - 1 - y) * led_base_y / LED_SEGMENTS;
		led_row_h[y] = (LED_SEGMENTS - y) * led_base_y / LED_SEGMENTS - led_row_top[y];
	}
	for (int b = 0; b < VISUALIZER_LED_BANDS; b++) {
		int x = b * led_cell + 1;
		lv_obj_set_pos(led_glow[b], x, led_base_y);
		lv_obj_set_size(led_glow[b], led_cell - 2, 0);
		for (int y = 0; y < LED_SEGMENTS; y++) {
			int gap = led_row_h[y] >= 6 ? 2 : 1;
			lv_obj_set_pos(led_segments[b][y], x, led_row_top[y]);
			lv_obj_set_size(led_segments[b][y], led_cell - 2, led_row_h[y] - gap);
		}
	}
}

static void spectrum_layout(void) {
	int height = fullscreen_now() ? screen_h : screen_h - DEFAULT_STRIP_H;
	if (spectrum_h == height) return;
	spectrum_reset();
	spectrum_h = height;
	lv_obj_set_size(spectrum, screen_w, height);
	int margin = screen_w / 40;
	int rail_h = LV_MAX(2, screen_h / 80);
	int rail_y = height - screen_h / 40 - rail_h;
	int step = LV_MAX(2, (rail_y - screen_h / 12) / 24);
	int cell = (screen_w - 2 * margin) / VISUALIZER_BANDS;
	lv_obj_set_pos(spectrum_rail, margin, rail_y);
	lv_obj_set_size(spectrum_rail, screen_w - 2 * margin, rail_h);
	for (int b = 0; b < VISUALIZER_BANDS; b++) {
		for (int y = 0; y < 24; y++) {
			lv_obj_set_pos(spectrum_segments[b][y], margin + b * cell + 1, rail_y - (y + 1) * step);
			lv_obj_set_size(spectrum_segments[b][y], cell - 2, step - 1);
		}
	}
	// The note is a 128 px built-in; an icon set's arrives at its own size,
	// so the scale is worked out from the source rather than from 128.
	if (idle_note) {
		const lv_image_dsc_t *src = lv_image_get_src(idle_note);
		int side = src ? (int)LV_MAX((int)src->header.w, (int)src->header.h) : 0;
		int want = LV_MAX(48, height / 2);
		if (side > 0) {
			lv_image_set_scale(idle_note, (uint32_t)(LV_SCALE_NONE * want / side));
		}
	}
	if (led_built) led_layout();
}

// The LED bars: the same attack and release Neon eases with, plus the caps
// that ride each bar's peak and sink behind the bar as it falls. Segments
// never appear or disappear -- they change between lit and ghost, so the
// board's slots are always there and only the light moves.
static void spectrum_tick_led(void) {
	for (int b = 0; b < VISUALIZER_LED_BANDS; b++) {
		int target = led_target[b] * LED_SEGMENTS * 256 / 255;
		int delta = target - led_level[b];
		int divisor = delta > 0 ? 3 : 6;
		int step = delta / divisor;
		if (!step && delta) {
			step = delta > 0 ? 1 : -1;
		}
		led_level[b] += step;
		int height = (led_level[b] + 255) / 256;
		int old = led_height[b];
		for (int y = old; y < height; y++) {
			lv_obj_set_style_bg_color(led_segments[b][y], led_segment_color(y), 0);
			lv_obj_set_style_bg_opa(led_segments[b][y], LV_OPA_COVER, 0);
		}
		for (int y = height; y < old; y++) {
			lv_obj_set_style_bg_color(led_segments[b][y], LED_UNLIT, 0);
			lv_obj_set_style_bg_opa(led_segments[b][y], LED_UNLIT_OPA, 0);
		}
		led_height[b] = height;

		// The glow follows the bar: as tall as the lit stack, a breath
		// above its top segment, and gone when there is nothing to light.
		int glow_h = 0;
		if (height > 0) {
			int glow_top = led_row_top[height - 1] - led_row_h[height - 1] / 2;
			if (glow_top < 0) {
				glow_top = 0;
			}
			glow_h = led_base_y - glow_top;
		}
		if (glow_h != led_glow_h[b]) {
			led_glow_h[b] = glow_h;
			if (glow_h > 0) {
				lv_obj_set_size(led_glow[b], led_cell - 2, glow_h);
				lv_obj_set_y(led_glow[b], led_base_y - glow_h);
				if (lv_obj_is_hidden(led_glow[b])) {
					lv_obj_set_hidden(led_glow[b], false);
				}
			} else {
				lv_obj_set_hidden(led_glow[b], true);
			}
		}

		// The cap snaps up with the music and falls a fixed step every
		// frame -- slow enough to stay readable over a falling bar.
		if (target >= led_peak[b]) {
			led_peak[b] = target;
		} else if ((led_peak[b] -= LED_PEAK_FALL) < 0) {
			led_peak[b] = 0;
		}
		int cap = (led_peak[b] + 255) / 256;
		if (cap > LED_SEGMENTS) {
			cap = LED_SEGMENTS;
		}
		// Drawn only above the bar: within it the bar's own top segment is
		// the cap, the way the reference frame draws it.
		if (cap > height) {
			if (led_peak_shown[b] != cap) {
				int slot = cap - 1;
				int gap = led_row_h[slot] >= 6 ? 2 : 1;
				lv_obj_set_y(led_peak_obj[b], led_row_top[slot]);
				lv_obj_set_height(led_peak_obj[b], led_row_h[slot] - gap);
				if (led_peak_shown[b] < 0) {
					lv_obj_set_hidden(led_peak_obj[b], false);
				}
				led_peak_shown[b] = cap;
			}
		} else if (led_peak_shown[b] >= 0) {
			lv_obj_set_hidden(led_peak_obj[b], true);
			led_peak_shown[b] = -1;
		}
	}
}

// The visual shape stays the same: only the heights ease toward the latest
// measurements. Analyse at 10 Hz and animate at 20 Hz, so the extra frames
// cost just a few integer operations and only changed segments are invalidated.
// Whether music is actually playing right now. Paused and stopped both count
// as not playing, and both leave the spectrum with nothing to show.
static bool spectrum_music_playing(void) {
	device_state_t state;
	device_state_get(&state);
	return state.status == AUDIO_STATUS_PLAYING;
}

// No music playing (stopped or paused): the rail goes and a note in the
// accent takes its place, centred in the field -- an idle screensaver reads
// as "nothing playing" rather than as a flat line at level zero. The rail
// comes back with the music.
static void spectrum_apply_idle(bool idle) {
	if (!spectrum || idle == spectrum_idle) {
		return;
	}
	if (idle) {
		spectrum_reset(); // the bars drop at once rather than decaying under the note
	}
	spectrum_idle = idle;
	lv_obj_set_hidden(spectrum_rail, idle || led_now() || filaments_now() || pulse_now() || tape_now());
	lv_obj_set_hidden(idle_note, !idle);
	if (led_built) {
		lv_obj_set_hidden(led_layer, idle || !led_now());
	}
}

static void spectrum_tick(lv_timer_t *timer) {
    (void)timer;
    if (!screensaver_is_visible() || !spectrum_now() || !power_screen_is_on()) return;
    spectrum_apply_idle(!spectrum_music_playing());
    if (spectrum_idle) return;
    if (tape_now()) { tapedeck_draw(spectrum, screen_w, spectrum_h); return; }
    if (filaments_now()) {
        filaments_draw(spectrum, screen_w, spectrum_h, viz_layers);
        return;
    }
    if (pulse_now()) {
        pulse_draw(spectrum, screen_w, spectrum_h);
        return;
    }
    if ((spectrum_frame++ & 1u) == 0) {
        if (led_now()) visualizer_led_levels(led_target);
        else visualizer_levels(spectrum_target);
    }
    if (led_now()) { spectrum_tick_led(); return; }
    for (int b = 0; b < VISUALIZER_BANDS; b++) {
        int target = spectrum_target[b] * 24 * 256 / 255;
        int delta = target - spectrum_level[b];
        // A quick attack and slower release avoid flicker while still following
        // the music; round toward the target so the bars eventually settle.
        int divisor = delta > 0 ? 3 : 6;
        int step = delta / divisor;
        if (!step && delta) step = delta > 0 ? 1 : -1;
        spectrum_level[b] += step;
        int height = (spectrum_level[b] + 255) / 256;
        int old = spectrum_height[b];
        for (int y = old; y < height; y++) lv_obj_set_hidden(spectrum_segments[b][y], false);
        for (int y = height; y < old; y++) lv_obj_set_hidden(spectrum_segments[b][y], true);
        spectrum_height[b] = height;
    }
}

static void spectrum_reset(void) {
    filaments_release();
    pulse_release();
    tapedeck_release();
    for (int b = 0; b < VISUALIZER_BANDS; b++) {
        for (int y = 0; y < spectrum_height[b]; y++) lv_obj_set_hidden(spectrum_segments[b][y], true);
        spectrum_level[b] = spectrum_height[b] = 0;
        spectrum_target[b] = 0;
    }
    if (led_built) {
        for (int b = 0; b < VISUALIZER_LED_BANDS; b++) {
            for (int y = 0; y < led_height[b]; y++) {
                lv_obj_set_style_bg_color(led_segments[b][y], LED_UNLIT, 0);
                lv_obj_set_style_bg_opa(led_segments[b][y], LED_UNLIT_OPA, 0);
            }
            if (led_peak_shown[b] >= 0) {
                lv_obj_set_hidden(led_peak_obj[b], true);
                led_peak_shown[b] = -1;
            }
            if (led_glow_h[b] > 0) {
                lv_obj_set_hidden(led_glow[b], true);
                led_glow_h[b] = 0;
            }
            led_level[b] = led_height[b] = led_peak[b] = 0;
            led_target[b] = 0;
        }
    }
    spectrum_frame = 0;
    // Back to the at-rest drawing: rail up, note away.
    spectrum_idle = false;
    if (spectrum_rail) {
        lv_obj_set_hidden(spectrum_rail, led_now() || filaments_now() || pulse_now() || tape_now());
    }
    if (idle_note) {
        lv_obj_set_hidden(idle_note, true);
    }
}

void screensaver_init(gui_config_t *cfg) {
	screen_w = cfg->screen_width;
	screen_h = cfg->screen_height;
	strip_h = DEFAULT_STRIP_H;
	picture_max_w = bp_pick(V1_PICTURE_MAX_W, screen_w);
	picture_max_h = bp_pick(V1_PICTURE_MAX_H, screen_h);

	screensaver_set_card_root(cfg->sd_root_path);
	enabled = config_get_bool("screen", "screensaver", false);
	show_chevron = config_get_bool("screen", "screensaver_chevron", true);
	visualizer_selected = config_get_bool("screen", "screensaver_visualizer", false);
	viz_style = valid_viz_style(config_get_int("screen", "screensaver_visualizer_style", SCREENSAVER_VIZ_STYLE_NEON));
	viz_fullscreen = config_get_bool("screen", "screensaver_viz_fullscreen", false);
	viz_layers = config_get_int("screen", "screensaver_visualizer_layers", FILAMENTS_ALL) & FILAMENTS_ALL;
	if (!viz_layers) viz_layers = FILAMENTS_ALL;
	source = valid_source(config_get_int("screen", "screensaver_source", SCREENSAVER_SOURCE_ALBUM));
	style = config_get_int("screen", "screensaver_style", SCREENSAVER_STYLE_FILL) == SCREENSAVER_STYLE_FRAMED
				? SCREENSAVER_STYLE_FRAMED
				: SCREENSAVER_STYLE_FILL;
	cover_box_h = screen_h - strip_h;

	// The framed sleeve's side: the largest square the margins leave inside
	// the area over a default-height strip, even so it centres on whole pixels.
	int frame_w = screen_w - 2 * FRAME_MARGIN_SIDE;
	int frame_h = screen_h - DEFAULT_STRIP_H - 2 * FRAME_MARGIN_VERT;
	frame_side = (frame_w < frame_h ? frame_w : frame_h) & ~1;

	saver = lv_obj_create(lv_layer_top());
	lv_obj_set_size(saver, screen_w, screen_h);
	lv_obj_set_pos(saver, 0, 0);
	lv_obj_set_style_bg_color(saver, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(saver, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(saver, 0, 0);
	lv_obj_set_style_radius(saver, 0, 0);
	lv_obj_set_style_pad_all(saver, 0, 0);
	lv_obj_set_scrollable(saver, false);
	lv_obj_set_clickable(saver, true);
	lv_obj_set_hidden(saver, true);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_PRESSED, NULL);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_PRESSING, NULL);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_RELEASED, NULL);
	lv_obj_add_event_cb(saver, drag_cb, LV_EVENT_PRESS_LOST, NULL);

	// The artwork: everything above the strip in the regular themes, and the
	// whole screen under the two V1 palettes, centre-cropped to fill it either
	// way -- or, Framed, the area above the strip in every theme, with the
	// sleeve centred in it. Its fill is the page colour (see
	// screensaver_refresh_theme): what shows when a track has no artwork
	// behind the note, and round a framed sleeve.
	cover_box = lv_obj_create(saver);
	lv_obj_set_size(cover_box, screen_w, screen_h - strip_h);
	lv_obj_set_pos(cover_box, 0, 0);
	lv_obj_set_style_bg_color(cover_box, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(cover_box, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(cover_box, 0, 0);
	lv_obj_set_style_radius(cover_box, 0, 0);
	lv_obj_set_style_pad_all(cover_box, 0, 0);
	lv_obj_set_style_clip_corner(cover_box, true, 0);
	lv_obj_set_scrollable(cover_box, false);
	lv_obj_set_event_bubble(cover_box, true);
	lv_obj_set_clickable(cover_box, false);

	// Nothing to show for a track with no artwork: the same note the player
	// puts in the same place, so the screensaver is recognisably the player
	// with the controls taken away rather than a different screen that has
	// gone wrong.
	cover_placeholder = lv_image_create(cover_box);
	lv_image_set_src(cover_placeholder, &icon_music_note);
	lv_obj_set_style_image_recolor_opa(cover_placeholder, LV_OPA_COVER, 0);
	lv_obj_center(cover_placeholder);

	// What the artwork is drawn in. In Fill and for the folder's pictures it
	// is the whole cover box, and the picture is cropped by the box's edges;
	// in Framed it shrinks to the sleeve, centred, and takes the player's
	// rounded corners (see draw_framed). Clear, so the box's page colour -- or
	// the blurred page behind a framed sleeve -- is what shows around it.
	frame_box = lv_obj_create(cover_box);
	lv_obj_set_size(frame_box, lv_pct(100), lv_pct(100));
	lv_obj_center(frame_box);
	lv_obj_set_style_bg_opa(frame_box, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(frame_box, 0, 0);
	lv_obj_set_style_shadow_width(frame_box, 0, 0);
	lv_obj_set_style_radius(frame_box, 0, 0);
	lv_obj_set_style_pad_all(frame_box, 0, 0);
	lv_obj_set_scrollable(frame_box, false);
	lv_obj_set_event_bubble(frame_box, true);
	lv_obj_set_clickable(frame_box, false);

	cover_img = lv_image_create(frame_box);
	lv_obj_center(cover_img);
	lv_image_set_inner_align(cover_img, LV_IMAGE_ALIGN_CENTER);

	// Metadata field: the player's blurred artwork in Dark and Light, a
	// translucent fill of the palette's own colour in the two V1 palettes (see
	// set_info_strip_backdrop).
	info_strip = lv_obj_create(saver);
	lv_obj_set_size(info_strip, screen_w, strip_h);
	lv_obj_align(info_strip, LV_ALIGN_BOTTOM_MID, 0, 0);
	lv_obj_set_style_bg_opa(info_strip, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(info_strip, 0, 0);
	lv_obj_set_style_radius(info_strip, 0, 0);
	lv_obj_set_style_pad_hor(info_strip, cfg->padding + 6, 0);
	lv_obj_set_style_pad_ver(info_strip, bp_pick(8, 18), 0);
	lv_obj_set_style_pad_gap(info_strip, 2, 0);
	lv_obj_set_scrollable(info_strip, false);
	lv_obj_set_event_bubble(info_strip, true);
	lv_obj_set_clickable(info_strip, false);
	lv_obj_set_flex_flow(info_strip, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(info_strip, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	// None of the ink is set here. What the words and the marks are drawn in
	// depends on the palette -- Amber's cream and signal orange, Tokyo Night's
	// violet, cyan and blue, the light type Dark and Light have always worn over
	// the blurred strip -- and it is all written in screensaver_refresh_theme(),
	// which runs at the end of this function and again on every theme change.
	// One place, so the two can never disagree.
	title_label = lv_label_create(info_strip);
	lv_obj_set_width(title_label, lv_pct(100));
	lv_obj_set_style_text_font(title_label, &font_ui_28, 0);
	lv_obj_set_style_text_align(title_label, LV_TEXT_ALIGN_CENTER, 0);
	scrolltext_apply(title_label);

	artist_label = lv_label_create(info_strip);
	lv_obj_set_width(artist_label, lv_pct(100));
	lv_obj_set_style_text_font(artist_label, &font_ui_22, 0);
	lv_obj_set_style_text_align(artist_label, LV_TEXT_ALIGN_CENTER, 0);
	scrolltext_apply(artist_label);

	// The time, in the largest figures the screen has -- lifted clear of the
	// sign below it (see CLOCK_LIFT).
	clock_label = lv_label_create(info_strip);
	lv_obj_set_style_text_font(clock_label, &font_ui_72, 0);
	lv_obj_set_style_pad_top(clock_label, bp_pick(2, 6), 0);
	lv_obj_set_style_translate_y(clock_label, -CLOCK_LIFT, 0);

	// The way out, spelled out: swipe up. A sign, not a button -- tapping it
	// does nothing, since the screensaver is only dismissed by dragging -- so it
	// is not clickable and a finger landing on it talks to the saver underneath,
	// where the drag gesture lives.
	chevron_btn = lv_obj_create(saver);
	lv_obj_set_style_bg_color(chevron_btn, lv_color_black(), 0);
	lv_obj_set_style_radius(chevron_btn, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_size(chevron_btn, bp_pick(48, 80), bp_pick(30, 52));
	lv_obj_align(chevron_btn, LV_ALIGN_BOTTOM_MID, 0, -4);
	lv_obj_set_style_bg_opa(chevron_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(chevron_btn, 0, 0);
	lv_obj_set_style_shadow_width(chevron_btn, 0, 0);
	lv_obj_set_style_pad_all(chevron_btn, 0, 0);
	lv_obj_set_clickable(chevron_btn, false);
	lv_obj_set_scrollable(chevron_btn, false);
	lv_obj_set_hidden(chevron_btn, !show_chevron);

	chevron_icon = lv_image_create(chevron_btn);
	lv_image_set_src(chevron_icon, &icon_chevron_up);
	lv_obj_set_style_image_recolor_opa(chevron_icon, LV_OPA_COVER, 0);
	lv_obj_set_style_image_opa(chevron_icon, LV_OPA_70, 0);
	lv_obj_center(chevron_icon);

	// The reference uses a black field, segmented bars and a rail. Both use
	// the shared accent style so theme and accent changes take effect immediately.
	// All styles share this field. Its height leaves room for the clock unless
	// the full-screen setting is active (see spectrum_layout).
	spectrum = lv_obj_create(saver);
	lv_obj_set_pos(spectrum, 0, 0);
	lv_obj_move_foreground(chevron_btn); // remains visible over the full-screen field
	lv_obj_set_style_bg_opa(spectrum, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(spectrum, 0, 0);
	lv_obj_set_style_radius(spectrum, 0, 0);
	lv_obj_set_style_pad_all(spectrum, 0, 0);
	lv_obj_set_scrollable(spectrum, false);
	lv_obj_set_clickable(spectrum, false);
	lv_obj_set_hidden(spectrum, true);
	spectrum_rail = lv_obj_create(spectrum);
	lv_obj_add_style(spectrum_rail, &theme_style_accent_bg, 0);
	lv_obj_set_style_bg_opa(spectrum_rail, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(spectrum_rail, 0, 0);
	lv_obj_set_style_radius(spectrum_rail, 0, 0);
	lv_obj_set_clickable(spectrum_rail, false);
	for (int b = 0; b < VISUALIZER_BANDS; b++) for (int y = 0; y < 24; y++) {
		lv_obj_t *segment = lv_obj_create(spectrum);
		spectrum_segments[b][y] = segment;
		lv_obj_add_style(segment, &theme_style_accent_bg, 0);
		lv_obj_set_style_bg_opa(segment, LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(segment, 0, 0);
		lv_obj_set_style_radius(segment, 0, 0);
		lv_obj_set_clickable(segment, false);
		lv_obj_set_hidden(segment, true);
	}
	spectrum_timer = lv_timer_create(spectrum_tick, 50, NULL);
	lv_timer_pause(spectrum_timer);
	power_pause_in_standby(spectrum_timer);
	// A saved LED choice gets its grid before the first wake.
	if (viz_style == SCREENSAVER_VIZ_STYLE_LED) {
		led_build();
	}
	// Nothing playing: a note in the accent, centred in the field where the
	// rail would otherwise be the only thing standing (see spectrum_apply_idle).
	// The same glyph the player shows for a track with no artwork, at half the
	// spectrum area's height, recolored with the accent in screensaver_refresh_theme.
	// Made last, after the LED grid, so the rail, bars and grid keep their
	// places as the spectrum's first children.
	idle_note = lv_image_create(spectrum);
	lv_image_set_src(idle_note, &icon_music_note);
	lv_obj_set_style_image_recolor_opa(idle_note, LV_OPA_COVER, 0);
	lv_obj_center(idle_note);
	lv_obj_set_clickable(idle_note, false);
	lv_obj_set_hidden(idle_note, true);
	spectrum_layout();
	spectrum_apply_backdrop();

	// One second, not ten: the clock only needs a minute's resolution, but the
	// same tick is what notices a track change, and a screensaver that shows
	// the previous song for ten seconds is a screensaver that looks broken.
	clock_timer = lv_timer_create(clock_timer_cb, 1000, NULL);
	lv_timer_pause(clock_timer);
	// It is drawn into the framebuffer before the blank so the next wake opens
	// on it -- but with the panel off nothing is scanned out, so ticking it
	// once a second all night buys nothing.
	power_pause_in_standby(clock_timer);
	theme_register_refresh(screensaver_refresh_theme);
	screensaver_refresh_theme();
}
