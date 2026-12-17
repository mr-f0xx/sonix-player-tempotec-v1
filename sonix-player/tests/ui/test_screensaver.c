/* The screensaver's Framed style, on the real LVGL renderer.
 *
 * The album source used to have one look: the player's sleeve -- decoded at
 * the sleeve's size, about 156 px a side on the V1 -- enlarged across the
 * screensaver's artwork area, which blurs it into blocks. Framed is the other
 * look, and what it promises is checked here on the rendered pixels: the
 * picture whole, one pixel to one, with margins and never enlarged; decoded for
 * exactly that frame, asked of the cover loader at the right moments, and let
 * go of on every path that could otherwise leave LVGL drawing from freed
 * memory.
 *
 * Real: LVGL and its software renderer, the screensaver, the scrolling labels,
 * the themes, the settings card helpers, the translations and the config file.
 * Substituted: the player that lends the artwork, the cover loader -- driven by
 * hand, so the test decides when a decode lands and what it holds -- and the
 * device services. */
#include <assert.h>
#include <dirent.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/screensaver.h"
#include "src/system/audio/visualizer.h"
#include <math.h>
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/theme.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/device/bootlogo.h"
#include "src/system/device/clock.h"
#include "src/system/device/power.h"
#include "src/system/device/screensaverpics.h"
#include "src/system/library/metadata.h"
#include "src/system/playback/device_state.h"
#include "src/system/streaming/podcast.h"

/* ---- fonts: every face is LVGL's built-in one ---------------------------- */

// The video player the screensaver defers to is not part of this suite: the
// visualizer never suspends it, and the three questions answer themselves.
void videoplayer_ui_suspend(void) {}
void videoplayer_ui_resume(void) {}
bool videoplayer_ui_is_suspended(void) { return false; }

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32, font_ui_72;

static void init_fonts(void) {
	lv_font_t *fonts[] = {
		&font_ui_14, &font_ui_16, &font_ui_18, &font_ui_20, &font_ui_20_bold, &font_ui_22, &font_ui_22_bold,
		&font_ui_24, &font_ui_24_bold, &font_ui_26, &font_ui_28, &font_ui_32, &font_ui_72,
	};
	for (size_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++) {
		*fonts[i] = lv_font_montserrat_14;
	}
	// The faces the strip is drawn with, near the sizes the board draws them
	// at (fonts.c): 19, 16 and 36 px on the V1, 28, 22 and 72 on the regular
	// panels -- 48 for the clock there, which is the largest LVGL ships and
	// close enough for the glyph heights this test measures. The line boxes,
	// which are what the strip is laid out with, are the device's anyway (see
	// use_device_metrics).
	if (bp_is_tempotec_v1()) {
		font_ui_22 = lv_font_montserrat_16;
		font_ui_28 = lv_font_montserrat_20;
		font_ui_72 = lv_font_montserrat_36;
	} else {
		font_ui_22 = lv_font_montserrat_22;
		font_ui_28 = lv_font_montserrat_28;
		font_ui_72 = lv_font_montserrat_48;
	}
}

// The device draws its text through FreeType from MiSans, whose line boxes are
// taller than LVGL's built-in faces: at the clock's 36 px on the V1 it is 48 px
// with 11 below the baseline, where Montserrat 36 gives 40 and 7. The strip
// stacks three such lines -- title, artist, clock -- and the swipe-up sign
// hangs over the last, so it is the metrics, not the shapes, that decide
// whether the clock collides with it. The faces the strip uses are therefore
// given MiSans's line box at the size the board draws them at: FreeType's
// numbers for MiSans at 19, 16 and 36 px (the V1, after fonts.c's compact
// sizes), and at 28, 22 and 72 px on the regular panels.
static void set_line_box(lv_font_t *font, int line_height, int base_line) {
	font->line_height = line_height;
	font->base_line = base_line;
	font->cap_height = 0;
	font->x_height = 0;
}

static void use_device_metrics(void) {
	set_line_box(&font_ui_28, bp_pick(25, 37), bp_pick(6, 8));  // 19 px on the V1
	set_line_box(&font_ui_22, bp_pick(21, 29), bp_pick(5, 7));  // 16 px on the V1
	set_line_box(&font_ui_72, bp_pick(48, 95), bp_pick(11, 21)); // 36 px on the V1
}

void fonts_register_change(void (*cb)(void)) { (void)cb; }
int fonts_text_size(void) { return FONTS_TEXT_NORMAL; }

/* The settings-row page builder reaches for the switcher's swipe-back hooks and
 * the player-sheet drag guards; this test renders the rows, not the gestures,
 * so they stand in as no-ops (the same stubs test_musicsettings_rows uses). */
bool player_sheet_drag_active(void) { return false; }
bool switcher_back_drag_active(void) { return false; }
void switcher_attach_back_gesture(lv_obj_t *screen) { (void)screen; }
void switcher_mark_fresh_start(lv_obj_t *screen) { (void)screen; }

/* ---- device services ------------------------------------------------------ */

static bool screen_on; // what power_screen_is_on() answers: false going dark, true waking

void bootlogo_set(int choice, bool dark) {
	(void)choice;
	(void)dark;
}
// Whether the custom boot picture has been made: theme.c asks before it will
// answer "Custom". No copy is made in this test, so the answer is no.
bool bootpic_present(void) { return false; }
bool clock_is_set(void) { return true; }
void clock_format_hm(char *out, size_t out_size, int hour, int minute) {
	(void)hour;
	(void)minute;
	snprintf(out, out_size, "12:34"); // a fixed time, so snapshots compare
}
bool power_screen_is_on(void) { return screen_on; }
void power_notify_activity(void) {}
void power_pause_in_standby(lv_timer_t *timer) { (void)timer; }
void screensaverpics_set_root(const char *card_root) { (void)card_root; }
// The largest picture the screensaver last asked the folder for, and how many
// times it has asked. The folder itself is tested on its own
// (tests/test_screensaverpics.c); what is checked here is the limit it is
// handed.
static int folder_max_w, folder_max_h, folder_asks;
bool screensaverpics_any(int max_w, int max_h) {
	folder_max_w = max_w;
	folder_max_h = max_h;
	folder_asks++;
	return false;
}
bool screensaverpics_pick(const char *current, int max_w, int max_h, char *out, size_t out_size) {
	(void)current;
	(void)out;
	(void)out_size;
	folder_max_w = max_w;
	folder_max_h = max_h;
	folder_asks++;
	return false;
}
const char *metadata_shown_artist(const song_metadata_t *m) { return m->artist; }

/* ---- pictures, and the bookkeeping that catches a leak or a double free --- */

static int live_buffers; // pixel buffers made here and not yet freed

// A one-pixel checkerboard over two slow gradients: any resampling at all
// blends the checks, and any shift of even a pixel moves the gradients. `seed`
// tells two pictures of the same size apart.
static void make_picture(cover_image_t *img, int w, int h, int seed) {
	memset(img, 0, sizeof(*img));
	img->pixels = malloc((size_t)w * (size_t)h * 2);
	assert(img->pixels);
	live_buffers++;
	uint16_t *px = (uint16_t *)img->pixels;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			uint16_t r = (uint16_t)((x * 31) / (w > 1 ? w - 1 : 1));
			uint16_t g = (uint16_t)((((y * 63) / (h > 1 ? h - 1 : 1)) ^ (seed * 21)) & 63);
			uint16_t b = ((x + y) & 1) ? 31 : (uint16_t)(seed & 7);
			px[y * w + x] = (uint16_t)((r << 11) | (g << 5) | b);
		}
	}
	img->dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
	img->dsc.header.cf = LV_COLOR_FORMAT_RGB565;
	img->dsc.header.w = (uint32_t)w;
	img->dsc.header.h = (uint32_t)h;
	img->dsc.header.stride = (uint32_t)w * 2;
	img->dsc.data_size = (uint32_t)w * (uint32_t)h * 2;
	img->dsc.data = img->pixels;
}

void cover_free(cover_image_t *img) {
	if (!img) {
		return;
	}
	if (img->pixels) {
		live_buffers--;
		assert(live_buffers >= 0);
	}
	free(img->pixels);
	memset(img, 0, sizeof(*img));
}

/* ---- the player: what it lends ------------------------------------------- */

static cover_image_t player_cover, player_backdrop;
static char player_path[256];
static device_state_t state;

const lv_image_dsc_t *player_cover_image(void) { return player_cover.pixels ? &player_cover.dsc : NULL; }
const lv_image_dsc_t *player_backdrop_image(void) { return player_backdrop.pixels ? &player_backdrop.dsc : NULL; }
const char *player_cover_path(void) { return player_cover.pixels && player_path[0] ? player_path : NULL; }
void device_state_get(device_state_t *out) { *out = state; }

// The podcast the playing file belongs to. A test says when one does, and what
// its sidecar holds; nothing here reads a card.
static podcast_feed_t playing_feed;
static bool playing_feed_known;
bool player_current_podcast_feed(long long *id_out, podcast_feed_t *feed_out) {
	if (!playing_feed_known) {
		return false;
	}
	if (id_out) {
		*id_out = playing_feed.id;
	}
	if (feed_out) {
		*feed_out = playing_feed;
	}
	return true;
}

// A track change, the way the player makes one: the release hook first, then
// its own buffers freed, then -- for a track with artwork -- the new picture
// once its decode lands, which the screensaver notices on its next tick.
static void player_change_track(const char *path, const char *title) {
	screensaver_release_artwork();
	cover_free(&player_cover);
	cover_free(&player_backdrop);
	snprintf(player_path, sizeof(player_path), "%s", path);
	snprintf(state.current_file, sizeof(state.current_file), "%s", path);
	snprintf(state.metadata.title, sizeof(state.metadata.title), "%s", title);
}

static void player_lands_art(int sleeve_w, int sleeve_h, int seed) {
	make_picture(&player_cover, sleeve_w, sleeve_h, seed);
	// The blur, in the shape the player makes it: the whole V1 screen, the
	// deck's strip on the regular panels.
	make_picture(&player_backdrop, bp_screen_w(), bp_is_tempotec_v1() ? bp_screen_h() : 240, seed + 50);
}

/* ---- the cover loader, by hand -------------------------------------------- */

static struct {
	bool pending; // asked for, not yet collected or abandoned
	bool landed;  // the decode has finished; the next take hands it over
	bool found;
	cover_image_t result;
	char path[256];
	int w, h;
	int requests, releases;
} frame_job;

void coverloader_request_frame(const char *path, int w, int h) {
	cover_free(&frame_job.result); // newest wins: whatever was in flight is gone
	frame_job.pending = true;
	frame_job.landed = false;
	snprintf(frame_job.path, sizeof(frame_job.path), "%s", path);
	frame_job.w = w;
	frame_job.h = h;
	frame_job.requests++;
}

bool coverloader_take_frame(cover_image_t *image, bool *finished) {
	memset(image, 0, sizeof(*image));
	*finished = false;
	if (!frame_job.pending || !frame_job.landed) {
		return false;
	}
	*finished = true;
	frame_job.pending = false;
	*image = frame_job.result;
	memset(&frame_job.result, 0, sizeof(frame_job.result));
	return frame_job.found;
}

void coverloader_release_frame(void) {
	frame_job.pending = false;
	frame_job.landed = false;
	cover_free(&frame_job.result);
	frame_job.releases++;
}

// The worker finishing the decode it was asked for: `w` x `h` pixels, or
// nothing at all.
static void frame_decode_lands(int w, int h, int seed) {
	assert(frame_job.pending && !frame_job.landed);
	frame_job.landed = true;
	frame_job.found = w > 0;
	if (frame_job.found) {
		make_picture(&frame_job.result, w, h, seed);
	}
}

// The folder pictures' job: never asked to finish here.
void coverloader_request_screensaver(const char *path, int w, int h, int strip_w, int strip_h) {
	(void)path;
	(void)w;
	(void)h;
	(void)strip_w;
	(void)strip_h;
}
bool coverloader_take_screensaver(cover_image_t *image, cover_image_t *strip, bool *finished) {
	memset(image, 0, sizeof(*image));
	memset(strip, 0, sizeof(*strip));
	*finished = false;
	return false;
}
void coverloader_release_screensaver(void) {}

/* ---- the screensaver's tree, as screensaver_init() builds it -------------- */

static int screen_w, screen_h;
static int strip_h;	   // DEFAULT_STRIP_H
static int frame_side; // what the margins leave: 160 on the V1
static int radius;	   // the player's sleeve radius

static lv_obj_t *saver_obj(void) {
	assert(lv_obj_get_child_count(lv_layer_top()) >= 1);
	return lv_obj_get_child(lv_layer_top(), 0);
}
static lv_obj_t *cover_box(void) { return lv_obj_get_child(saver_obj(), 0); }
static lv_obj_t *placeholder(void) { return lv_obj_get_child(cover_box(), 0); }
static lv_obj_t *frame(void) { return lv_obj_get_child(cover_box(), 1); }
static lv_obj_t *picture(void) { return lv_obj_get_child(frame(), 0); }
static lv_obj_t *info_strip(void) { return lv_obj_get_child(saver_obj(), 1); }
// The strip's three lines, in the order init() makes them: title, artist, time.
static lv_obj_t *strip_label(int index) { return lv_obj_get_child(info_strip(), index); }
// The swipe-up sign at the foot of the screen: the saver's last child, hung
// over the strip's lower edge.
static lv_obj_t *chevron_btn(void) { return lv_obj_get_child(saver_obj(), 3); }
static lv_obj_t *chevron_icon(void) { return lv_obj_get_child(chevron_btn(), 0); }

// The picture on screen, as the screensaver holds it: the descriptor LVGL was
// given is the first member of the cover_image_t that owns the pixels.
static const cover_image_t *shown_picture(void) {
	const lv_image_dsc_t *dsc = lv_image_get_src(picture());
	assert(dsc);
	return (const cover_image_t *)((const uint8_t *)dsc - offsetof(cover_image_t, dsc));
}

static void pump(uint32_t ms) {
	for (uint32_t t = 0; t < ms; t += 10) {
		lv_tick_inc(10);
		lv_timer_handler();
	}
}

// One tick of the screensaver's own once-a-second timer.
static void tick(void) { pump(1010); }

static int spectrum_bar_height(lv_obj_t *spectrum, int band) {
    int height = 0;
    for (int y = 0; y < 24; y++)
        if (!lv_obj_is_hidden(lv_obj_get_child(spectrum, 1 + band * 24 + y))) height++;
    return height;
}

// The same for the LED style: its grid lives in one layer after Neon's rail
// and bars. Inside the layer come the sixteen glow columns, then each band's
// 24 segments and its peak cap.
static lv_obj_t *led_layer_of(lv_obj_t *spectrum) { return lv_obj_get_child(spectrum, 1 + VISUALIZER_BANDS * 24); }
static lv_obj_t *led_glow_of(lv_obj_t *spectrum, int band) { return lv_obj_get_child(led_layer_of(spectrum), band); }
static lv_obj_t *led_seg(lv_obj_t *spectrum, int band, int y) {
    return lv_obj_get_child(led_layer_of(spectrum), VISUALIZER_LED_BANDS + band * 25 + y);
}
static lv_obj_t *led_cap(lv_obj_t *spectrum, int band) {
    return lv_obj_get_child(led_layer_of(spectrum), VISUALIZER_LED_BANDS + band * 25 + 24);
}

// An unlit slot: the dark red ghost every bar shows of the segment that would
// light there. A bar's height is therefore how many of its slots are NOT
// ghosts -- the grid never hides anything, it only moves the light.
#define LED_UNLIT lv_color_make(78, 8, 3)

static bool led_slot_lit(lv_obj_t *segment) {
    return !lv_color_eq(lv_obj_get_style_bg_color(segment, 0), LED_UNLIT);
}

static int led_bar_height(lv_obj_t *spectrum, int band) {
    int height = 0;
    for (int y = 0; y < 24; y++)
        if (led_slot_lit(led_seg(spectrum, band, y))) height++;
    return height;
}

static void hide_now(void) {
	screensaver_hide();
	for (int i = 0; i < 100 && screensaver_is_visible(); i++) {
		pump(10);
	}
	assert(!screensaver_is_visible());
}

static lv_indev_data_t touch;

static void read_touch(lv_indev_t *indev, lv_indev_data_t *data) {
	(void)indev;
	*data = touch;
}

static void dismiss_with_swipe(void) {
	lv_obj_update_layout(saver_obj());
	lv_indev_t *indev = lv_indev_create();
	lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(indev, read_touch);
	touch.point = (lv_point_t){screen_w / 2, screen_h - 18}; // where the chevron usually sits
	touch.state = LV_INDEV_STATE_PRESSED;
	lv_indev_read(indev);
	for (int i = 0; i < 4; i++) {
		touch.point.y -= screen_h / 10;
		lv_tick_inc(20);
		lv_indev_read(indev);
		lv_obj_update_layout(saver_obj());
	}
	touch.state = LV_INDEV_STATE_RELEASED;
	lv_indev_read(indev);
	lv_indev_delete(indev);
	pump(300);
	assert(!screensaver_is_visible());
}

static void go_dark(void) {
	screen_on = false;
	assert(screensaver_prepare());
}

static void wake(void) {
	screen_on = true;
	assert(screensaver_prepare());
}

/* Optional real-renderer snapshots for review, kept out of Git. */
static void dump_snapshot(const char *name) {
	const char *prefix = getenv("SONIX_SCREENSAVER_SNAPSHOTS");
	if (!prefix || !prefix[0]) {
		return;
	}
	lv_obj_update_layout(saver_obj());
	lv_draw_buf_t *shot = lv_snapshot_take(saver_obj(), LV_COLOR_FORMAT_RGB888);
	assert(shot);
	char path[512];
	snprintf(path, sizeof(path), "%s-%d-%s.ppm", prefix, screen_w, name);
	FILE *file = fopen(path, "wb");
	assert(file);
	fprintf(file, "P6\n%u %u\n255\n", shot->header.w, shot->header.h);
	for (uint32_t y = 0; y < shot->header.h; y++) {
		const uint8_t *row = shot->data + y * shot->header.stride;
		for (uint32_t x = 0; x < shot->header.w; x++) {
			uint8_t rgb[] = {row[x * 3 + 2], row[x * 3 + 1], row[x * 3]};
			assert(fwrite(rgb, sizeof(rgb), 1, file) == 1);
		}
	}
	assert(fclose(file) == 0);
	lv_draw_buf_destroy(shot);
}

/* ---- what Framed promises ------------------------------------------------- */

// Every pixel of the frame outside its rounded corners is the picture's own,
// untouched: drawn one to one, not shifted, not blended with a neighbour. Any
// resampling at all fails this -- the picture is a one-pixel checkerboard --
// and it is what "never enlarged, never pixelated" looks like on the glass.
static void check_one_to_one(const cover_image_t *pic) {
	lv_obj_update_layout(saver_obj());
	assert(lv_image_get_src(picture()) == &pic->dsc);
	assert(lv_image_get_scale(picture()) == LV_SCALE_NONE);
	lv_area_t f;
	lv_obj_get_coords(frame(), &f);
	int w = (int)lv_area_get_width(&f), h = (int)lv_area_get_height(&f);
	assert(w == (int)pic->dsc.header.w && h == (int)pic->dsc.header.h);

	lv_draw_buf_t *shot = lv_snapshot_take(saver_obj(), LV_COLOR_FORMAT_RGB565);
	assert(shot && (int)shot->header.w == screen_w && (int)shot->header.h == screen_h);
	int checked = 0;
	for (int y = 0; y < h; y++) {
		for (int x = 0; x < w; x++) {
			if ((x < radius || x >= w - radius) && (y < radius || y >= h - radius)) {
				continue; // a rounded corner: the page shows there by design
			}
			uint16_t got, want;
			memcpy(&got, shot->data + (size_t)(f.y1 + y) * shot->header.stride + (size_t)(f.x1 + x) * 2, 2);
			memcpy(&want, pic->pixels + ((size_t)y * (size_t)w + (size_t)x) * 2, 2);
			assert(got == want);
			checked++;
		}
	}
	assert(checked == w * h - 4 * radius * radius); // all of it but the corner squares
	lv_draw_buf_destroy(shot);
}

// The frame: `w` x `h`, centred in the area above the strip with at least the
// margins round it, the corners rounded like the player's sleeve; the words
// below it on the page itself, no strip of their own.
static void check_frame(int w, int h) {
	lv_obj_update_layout(saver_obj());
	assert(!lv_obj_is_hidden(picture()));
	assert(lv_obj_is_hidden(placeholder()));
	assert(w <= frame_side && h <= frame_side);

	lv_area_t box, f, s;
	lv_obj_get_coords(cover_box(), &box);
	lv_obj_get_coords(frame(), &f);
	lv_obj_get_coords(info_strip(), &s);
	assert(lv_area_get_width(&f) == w && lv_area_get_height(&f) == h);
	assert(box.y1 == 0 && lv_area_get_height(&box) == screen_h - strip_h);
	assert(s.y1 == screen_h - strip_h && lv_area_get_height(&s) == strip_h);
	assert(abs((f.x1 + f.x2) - (screen_w - 1)) <= 1);
	assert(abs((f.y1 + f.y2) - (box.y1 + box.y2)) <= 1);
	int side_margin = bp_pick(16, 40), vert_margin = bp_pick(14, 32);
	assert(f.x1 >= side_margin && f.x2 <= screen_w - 1 - side_margin);
	assert(f.y1 >= vert_margin && f.y2 <= s.y1 - 1 - vert_margin);
	assert(lv_obj_get_style_radius(frame(), 0) == radius);
	assert(lv_obj_get_style_clip_corner(frame(), 0));
	assert(lv_obj_get_style_bg_opa(info_strip(), 0) == LV_OPA_TRANSP);
	assert(lv_obj_get_style_bg_image_src(info_strip(), 0) == NULL);
}

// What the page round the frame is: the player's blurred copy when it made
// one the size of the screen, in Dark and Light; the palette's own colour in
// the palettes; black otherwise.
static void check_page(void) {
	bool field = theme_is_monochrome() || theme_is_tokyo_night();
	const lv_image_dsc_t *backdrop = player_backdrop_image();
	bool blur = !field && backdrop && (int)backdrop->header.w == screen_w && (int)backdrop->header.h == screen_h;
	assert(lv_obj_get_style_bg_image_src(saver_obj(), 0) == (blur ? (const void *)backdrop : NULL));
	assert(lv_obj_get_style_bg_opa(cover_box(), 0) == (blur ? LV_OPA_TRANSP : LV_OPA_COVER));
	lv_color_t page = field ? theme()->screen_bg : lv_color_black();
	assert(lv_color_eq(lv_obj_get_style_bg_color(saver_obj(), 0), page));
	assert(lv_color_eq(lv_obj_get_style_bg_color(cover_box(), 0), page));
}

// Fill as it always was: the artwork covers its whole area, enlarged to do it
// wherever it is smaller than the area -- on the V1 it always is, which is the
// reason Framed exists -- with the frame square and the size of the area, and
// nothing borrowed behind the page.
static void check_fill(const cover_image_t *sleeve) {
	lv_obj_update_layout(saver_obj());
	assert(lv_image_get_src(picture()) == &sleeve->dsc);
	int32_t scale = lv_image_get_scale(picture());
	int area_w = (int)lv_obj_get_width(cover_box()), area_h = (int)lv_obj_get_height(cover_box());
	int drawn_w = (int)(((int32_t)sleeve->dsc.header.w * scale) / LV_SCALE_NONE);
	int drawn_h = (int)(((int32_t)sleeve->dsc.header.h * scale) / LV_SCALE_NONE);
	// Edge to edge, give or take the pixel the zoom's rounding loses, and no
	// larger than covering takes: one side fits.
	assert(drawn_w >= area_w - 1 && drawn_h >= area_h - 1);
	assert(drawn_w <= area_w + 1 || drawn_h <= area_h + 1);
	if (bp_is_tempotec_v1()) {
		assert(scale > LV_SCALE_NONE); // the V1's sleeve is smaller than any area it fills
	}
	assert(lv_obj_get_width(frame()) == lv_obj_get_width(cover_box()));
	assert(lv_obj_get_height(frame()) == lv_obj_get_height(cover_box()));
	assert(lv_obj_get_style_radius(frame(), 0) == 0);
	assert(lv_obj_get_style_bg_image_src(saver_obj(), 0) == NULL);
	assert(lv_obj_get_style_bg_opa(cover_box(), 0) == LV_OPA_COVER);
	bool field = theme_is_monochrome() || theme_is_tokyo_night();
	if (field) {
		assert(lv_obj_get_height(cover_box()) == screen_h); // under the palettes' field
	}
}

// The first row of the icon that carries any ink. The chevron's square is
// mostly empty -- only the two strokes of the sign are drawn -- so where the
// object starts is not where the sign starts.
static int icon_first_ink_row(const lv_image_dsc_t *icon) {
	assert(icon && icon->header.cf == LV_COLOR_FORMAT_ARGB8888);
	for (uint32_t y = 0; y < icon->header.h; y++) {
		const uint8_t *row = icon->data + (size_t)y * icon->header.stride;
		for (uint32_t x = 0; x < icon->header.w; x++) {
			if (row[x * 4 + 3]) { // ARGB8888: the alpha is the fourth byte
				return (int)y;
			}
		}
	}
	assert(false);
	return 0;
}

// Whether a pixel of a rendered frame carries any ink. Over the flat black the
// strip falls back to, everything with a little light in it is text or the
// sign.
static bool pixel_lit(const lv_draw_buf_t *shot, int x, int y) {
	uint16_t p;
	memcpy(&p, shot->data + (size_t)y * shot->header.stride + (size_t)x * 2, sizeof(p));
	int r = (p >> 11) & 0x1F, g = (p >> 5) & 0x3F, b = p & 0x1F;
	return (r * 255 / 31 + g * 255 / 63 + b * 255 / 31) / 3 > 40;
}

// The clock against the swipe-up sign. The clock is the strip's last line, the
// sign hangs over the strip's foot, and the room between the two is whatever
// descent the face leaves under the digits -- so they come closest on the
// device's own line boxes (see use_device_metrics), which is the pair the test
// checks. Measured on the rendered pixels, above the sign's own first inked
// row, which is where a collision would show.
#define CLOCK_CLEARANCE_PX 6

static void check_clock_clearance(void) {
	lv_obj_update_layout(saver_obj());
	const lv_image_dsc_t *icon = lv_image_get_src(chevron_icon());
	assert(icon);
	lv_area_t icon_area;
	lv_obj_get_coords(chevron_icon(), &icon_area);
	int sign_top = (int)icon_area.y1 + icon_first_ink_row(icon);

	// Nothing but the words on the strip: what the scan below finds is the
	// clock's own ink and no picture's.
	assert(lv_obj_get_style_bg_image_src(info_strip(), 0) == NULL);

	lv_draw_buf_t *shot = lv_snapshot_take(saver_obj(), LV_COLOR_FORMAT_RGB565);
	assert(shot && (int)shot->header.w == screen_w && (int)shot->header.h == screen_h);
	int clock_bottom = 0;
	for (int y = 0; y < sign_top; y++) {
		for (int x = 0; x < screen_w; x++) {
			if (pixel_lit(shot, x, y)) {
				clock_bottom = y;
				break;
			}
		}
	}
	lv_draw_buf_destroy(shot);

	assert(clock_bottom > 0);
	int gap = sign_top - clock_bottom - 1; // rows of air between the two
	assert(gap >= CLOCK_CLEARANCE_PX);
}

static void check_nothing_held(void) {
	assert(!frame_job.pending);
	assert(live_buffers == (player_cover.pixels ? 1 : 0) + (player_backdrop.pixels ? 1 : 0));
}

/* ---- the settings control ------------------------------------------------- */

static void noop_cb(lv_event_t *e) { (void)e; }

static bool is_ini(const char *name) {
	size_t n = strlen(name);
	return n > 4 && strcmp(name + n - 4, ".ini") == 0;
}

// The card on the Screen page: the switch, Album, Pictures and Visualizer +
// Picture, and under them a captioned second row for how the album is drawn.
// Built with the same helpers settings.c uses; the wiring that hides the
// group is a single line there (screensaver_refresh).
static void check_settings_card(const char *language_dir) {
	lv_obj_t *previous = lv_screen_active();
	lv_obj_t *page = lv_obj_create(NULL);
	lv_obj_set_size(page, screen_w, screen_h);
	lv_obj_set_flex_flow(page, LV_FLEX_FLOW_COLUMN);
	lv_screen_load(page);

	lv_obj_t *toggle = NULL, *pills = NULL, *style_pills = NULL;
	lv_obj_t *card = settingsrow_toggle_pills(page, "screensaver", noop_cb, &toggle, &pills);
	lv_obj_t *album = settingsrow_pill(pills, "screensaver_source_album", 0, noop_cb);
	settingsrow_pill(pills, "screensaver_source_images", 1, noop_cb);
	settingsrow_pill(pills, "screensaver_source_auto", 2, noop_cb);
	lv_obj_t *group = settingsrow_pills_group(card, "screensaver_album_art", &style_pills);
	lv_obj_t *fill = settingsrow_pill(style_pills, "screensaver_style_fill", SCREENSAVER_STYLE_FILL, noop_cb);
	lv_obj_t *framed = settingsrow_pill(style_pills, "screensaver_style_framed", SCREENSAVER_STYLE_FRAMED, noop_cb);
	settingsrow_pill_active(fill, false);
	settingsrow_pill_active(framed, true);
	// Settings helpers on the V1's compact panel, including wrapped layer pills.
	lv_obj_t *viz_switch = NULL, *viz_pills = NULL;
	lv_obj_t *viz_card = settingsrow_toggle_pills(page, "screensaver_visualizer", noop_cb, &viz_switch, &viz_pills);
	lv_obj_t *neon = settingsrow_pill(viz_pills, "screensaver_viz_neon", SCREENSAVER_VIZ_STYLE_NEON, noop_cb);
	lv_obj_t *led = settingsrow_pill(viz_pills, "screensaver_viz_led", SCREENSAVER_VIZ_STYLE_LED, noop_cb);
	lv_obj_t *itunes = settingsrow_pill(viz_pills, "screensaver_viz_filaments", SCREENSAVER_VIZ_STYLE_FILAMENTS, noop_cb);
	lv_obj_t *pulse = settingsrow_pill(viz_pills, "screensaver_viz_pulse_lines", SCREENSAVER_VIZ_STYLE_PULSE_LINES, noop_cb);
	lv_obj_t *layer_pills = NULL;
	lv_obj_t *layer_group = settingsrow_pills_group(viz_card, "screensaver_viz_layers", &layer_pills);
	settingsrow_pill(layer_pills, "screensaver_viz_sharp", FILAMENTS_SHARP, noop_cb);
	settingsrow_pill(layer_pills, "screensaver_viz_soft", FILAMENTS_SOFT, noop_cb);
	settingsrow_pill(layer_pills, "screensaver_viz_sparks", FILAMENTS_SPARKS, noop_cb);
	settingsrow_pill(layer_pills, "screensaver_viz_tunnel", FILAMENTS_TUNNEL, noop_cb);
	lv_obj_t *full_row = settingsrow_toggle(page, "screensaver_viz_fullscreen", NULL, noop_cb);
	lv_obj_t *chevron_row = settingsrow_toggle(page, "screensaver_chevron", NULL, noop_cb);
	lv_obj_update_layout(page);

	assert(lv_obj_get_parent(viz_pills) == viz_card);
	assert(lv_obj_get_parent(neon) == viz_pills && lv_obj_get_parent(led) == viz_pills);
	assert(strcmp(lv_label_get_text(lv_obj_get_child(neon, 0)), "Neon") == 0);
	assert(strcmp(lv_label_get_text(lv_obj_get_child(led, 0)), "LED") == 0);
	assert(strcmp(lv_label_get_text(lv_obj_get_child(itunes, 0)), "iTunes") == 0);
	assert(strcmp(lv_label_get_text(lv_obj_get_child(pulse, 0)), "Pulse Lines") == 0);

	assert(lv_obj_get_parent(group) == card && lv_obj_get_parent(style_pills) == group);
	lv_obj_t *caption = lv_obj_get_child(group, 0);
	assert(lv_obj_check_type(caption, &lv_label_class));
	assert(strcmp(lv_label_get_text(caption), "Album art") == 0);
	assert(strcmp(lv_label_get_text(lv_obj_get_child(fill, 0)), "Fill") == 0);
	assert(strcmp(lv_label_get_text(lv_obj_get_child(framed, 0)), "Framed") == 0);

	// Under the first row, inside the card, the two pills side by side, laid
	// out exactly as the first row's are.
	lv_area_t c, g, a, f1, f2;
	lv_obj_get_coords(card, &c);
	lv_obj_get_coords(group, &g);
	lv_obj_get_coords(album, &a);
	lv_obj_get_coords(fill, &f1);
	lv_obj_get_coords(framed, &f2);
	assert(g.y1 > a.y2);
	assert(g.x1 >= c.x1 && g.x2 <= c.x2 && g.y2 <= c.y2);
	assert(f1.y1 == f2.y1 && f2.x1 > f1.x2);
	assert(f2.x2 <= c.x2);
	assert(lv_obj_get_height(fill) == lv_obj_get_height(album));
	assert(lv_obj_get_style_pad_column(style_pills, 0) == lv_obj_get_style_pad_column(pills, 0));
	assert(lv_obj_get_style_pad_row(style_pills, 0) == lv_obj_get_style_pad_row(pills, 0));

	// Hidden, it gives its room back.
	int32_t tall = lv_obj_get_height(card);
	lv_obj_set_hidden(group, true);
	lv_obj_update_layout(page);
	assert(lv_obj_get_height(card) < tall);
	lv_obj_set_hidden(group, false);

	// Every language has the new texts -- a missing one would show its
	// bare tag -- and what is on screen follows a switch.
	const char *keys[] = {"screensaver_album_art", "screensaver_style_fill", "screensaver_style_framed",
						  "screensaver_source_auto",
						  "screensaver_viz_neon", "screensaver_viz_led", "screensaver_viz_filaments", "screensaver_viz_pulse_lines",
						  "screensaver_viz_fullscreen", "screensaver_chevron", "screensaver_viz_layers", "screensaver_viz_sharp",
						  "screensaver_viz_soft", "screensaver_viz_sparks", "screensaver_viz_tunnel"};
	DIR *dir = opendir(language_dir);
	assert(dir);
	int languages = 0;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (!is_ini(entry->d_name)) {
			continue;
		}
		char name[256];
		snprintf(name, sizeof(name), "%.*s", (int)(strlen(entry->d_name) - 4), entry->d_name);
		assert(lang_set(name));
		for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
			const char *text = tr(keys[i]);
			assert(text && text[0] && strcmp(text, keys[i]) != 0);
		}
		assert(strcmp(lv_label_get_text(caption), tr("screensaver_album_art")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(fill, 0)), tr("screensaver_style_fill")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(framed, 0)), tr("screensaver_style_framed")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(neon, 0)), tr("screensaver_viz_neon")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(led, 0)), tr("screensaver_viz_led")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(itunes, 0)), tr("screensaver_viz_filaments")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(pulse, 0)), tr("screensaver_viz_pulse_lines")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(full_row, 0)), tr("screensaver_viz_fullscreen")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(chevron_row, 0)), tr("screensaver_chevron")) == 0);
		assert(strcmp(lv_label_get_text(lv_obj_get_child(layer_group, 0)), tr("screensaver_viz_layers")) == 0);
		lv_obj_update_layout(page);
		lv_area_t row, pill;
		lv_obj_get_coords(layer_pills, &row);
		for (int i = 0; i < 4; i++) {
			lv_obj_get_coords(lv_obj_get_child(layer_pills, i), &pill);
			assert(pill.x1 >= row.x1 && pill.x2 <= row.x2);
		}
		languages++;
	}
	closedir(dir);
	// The eleven this firmware ships. A twelfth added to the folder is meant to
	// make this fail, so its texts get checked the same way.
	assert(languages == 11);
	assert(lang_set("English"));
	assert(strcmp(lv_label_get_text(caption), "Album art") == 0);
	lv_screen_load(previous);
	lv_obj_delete(page);
}

/* ---- the Screensaver folder's size limit ---------------------------------- */

static int note_max_w, note_max_h; // the size the empty-folder note promises

// The size the note shown for an empty folder promises, in WxH form, or false.
static bool note_size(const char *note, int *w, int *h) {
	for (const char *p = note; *p; p++) {
		if (*p >= '0' && *p <= '9' && (p == note || p[-1] < '0' || p[-1] > '9') && sscanf(p, "%dx%d", w, h) == 2) {
			return true;
		}
	}
	return false;
}

// The limit the screensaver hands the folder is the one its own note states, in
// every language. Until this was checked, the V1 told people pictures could be
// up to 480x800, from the R1 texts it ships, while it allowed nothing larger
// than its 240x320 panel and so turned away every picture made to the note.
static void check_picture_limit(const char *language_dir) {
	DIR *dir = opendir(language_dir);
	assert(dir);
	int languages = 0;
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (!is_ini(entry->d_name)) {
			continue;
		}
		char name[256];
		snprintf(name, sizeof(name), "%.*s", (int)(strlen(entry->d_name) - 4), entry->d_name);
		assert(lang_set(name));
		int w = 0, h = 0;
		assert(note_size(tr("screensaver_empty_note"), &w, &h));
		if (languages == 0) {
			note_max_w = w;
			note_max_h = h;
		}
		assert(w == note_max_w && h == note_max_h); // one promise, in every language
		languages++;
	}
	closedir(dir);
	// The eleven this firmware ships. A twelfth added to the folder is meant to
	// make this fail, so its texts get checked the same way.
	assert(languages == 11);
	assert(lang_set("English"));

	int asks = folder_asks;
	assert(!screensaver_has_images());
	assert(folder_asks == asks + 1);
	assert(folder_max_w == note_max_w && folder_max_h == note_max_h);
	if (bp_is_tempotec_v1()) {
		// Larger than the panel, so the loader is asked for the panel's size
		// and brings the picture down to it.
		assert(note_max_w > screen_w && note_max_h > screen_h);
	}
}

int main(int argc, char **argv) {
	assert(argc == 2 || argc == 3);
	bool saved_framed = argc == 3 && strcmp(argv[2], "saved") == 0;

	char dir[] = "/tmp/sonix-screensaver-test-XXXXXX";
	assert(mkdtemp(dir));
	char config[256];
	snprintf(config, sizeof(config), "%s/device_config.ini", dir);
	config_init(config);
	config_set_bool("screen", "screensaver", true);
	if (saved_framed) {
		config_set_int("screen", "screensaver_style", SCREENSAVER_STYLE_FRAMED);
		config_set_bool("screen", "screensaver_chevron", false);
	}
	assert(config_save());
	assert(config_init(config));
	config_set("ui", "language", "English");
	lang_init(argv[1]);
	init_fonts();
	use_device_metrics();
	lv_init();

	screen_w = bp_screen_w();
	screen_h = bp_screen_h();
	strip_h = bp_pick(132, 250);
	radius = bp_pick(14, 18);
	int side_w = screen_w - 2 * bp_pick(16, 40);
	int side_h = screen_h - strip_h - 2 * bp_pick(14, 32);
	frame_side = (side_w < side_h ? side_w : side_h) & ~1;
	if (bp_is_tempotec_v1()) {
		// The V1: about the size the player draws its own sleeve, with 40 px
		// either side and 14 above and below.
		assert(screen_w == 240 && screen_h == 320 && frame_side == 160);
	} else {
		assert(frame_side == 400);
	}

	gui_config_t cfg = {screen_w, screen_h, bp_padding(), bp_status_bar_h(), "/tmp"};
	lv_display_t *display = lv_display_create(cfg.screen_width, cfg.screen_height);
	lv_display_delete_refr_timer(display); // nothing to flush to; timers below are the screensaver's own
	theme_init();
	theme_set_kind(THEME_KIND_DARK);

	// The player's sleeve, at the size the player decodes it: 156 px on the
	// V1, the panel's whole 480 px width on the regular panels -- larger than
	// their frame, so it has to come down to fit.
	int sleeve = bp_pick(156, 480);
	player_change_track("/mnt/sd/Music/OK Computer/02 Paranoid Android.flac", "Paranoid Android");
	snprintf(state.metadata.artist, sizeof(state.metadata.artist), "Radiohead");
	player_lands_art(sleeve, sleeve, 1);

	screensaver_init(&cfg);
	assert(screensaver_get_enabled());
	assert(screensaver_get_show_chevron() == !saved_framed);
	assert(lv_obj_is_hidden(chevron_btn()) == saved_framed);
	if (saved_framed) {
		screensaver_set_show_chevron(true);
		assert(!lv_obj_is_hidden(chevron_btn()));
	}
	assert(!screensaver_get_visualizer_fullscreen());
	assert(screensaver_visualizer_layers() == FILAMENTS_ALL);
	assert(screensaver_source() == SCREENSAVER_SOURCE_ALBUM);
	check_picture_limit(argv[1]);
	assert(screensaver_style() == (saved_framed ? SCREENSAVER_STYLE_FRAMED : SCREENSAVER_STYLE_FILL));
	assert(lv_obj_check_type(placeholder(), &lv_image_class));
	assert(lv_obj_check_type(picture(), &lv_image_class));

	/* The clock against the swipe-up sign, before there is any artwork: with
	 * nothing behind them the strip is flat black, so the lowest inked row
	 * above the sign is the clock's own. The faces carry MiSans's line boxes
	 * here, which is what the strip is laid out with on the device. */
	cover_free(&player_cover);
	cover_free(&player_backdrop);
	go_dark();
	wake();
	assert(lv_image_get_src(picture()) == NULL);
	check_clock_clearance();
	dump_snapshot("clock-clearance");
	hide_now();
	check_nothing_held();
	player_lands_art(sleeve, sleeve, 1); // the sleeve the rest of the run uses

	/* Fill, unchanged: the default, and what an existing setup keeps. */
	screensaver_set_style(SCREENSAVER_STYLE_FILL);
	assert(config_init(config) && config_get_int("screen", "screensaver_style", -1) == SCREENSAVER_STYLE_FILL);
	go_dark();
	wake();
	check_fill(&player_cover);
	assert(frame_job.requests == 0); // Fill never asks for a decode
	dump_snapshot("fill-dark");
	hide_now();
	check_nothing_held();

	/* Framed. Chosen and saved; nothing decoded until the screen goes dark. */
	screensaver_set_style(SCREENSAVER_STYLE_FRAMED);
	assert(screensaver_style() == SCREENSAVER_STYLE_FRAMED);
	assert(config_init(config) && config_get_int("screen", "screensaver_style", -1) == SCREENSAVER_STYLE_FRAMED);
	assert(frame_job.requests == 0);

	// Going dark asks for the copy at exactly the frame's size, of the file
	// the player read its picture from...
	go_dark();
	assert(frame_job.pending && frame_job.requests == 1);
	assert(strcmp(frame_job.path, player_path) == 0);
	assert(frame_job.w == frame_side && frame_job.h == frame_side);
	// ...and until it lands the player's sleeve stands in, never enlarged:
	// one to one where it fits, brought down where it does not.
	if (sleeve <= frame_side) {
		check_frame(sleeve, sleeve);
		check_one_to_one(&player_cover);
	} else {
		int32_t scale = lv_image_get_scale(picture());
		assert(scale < LV_SCALE_NONE);
		check_frame(sleeve * scale / LV_SCALE_NONE, sleeve * scale / LV_SCALE_NONE);
	}
	check_page();

	// The decode lands while the panel is dark; the wake opens on it.
	frame_decode_lands(frame_side, frame_side, 2);
	wake();
	assert(!frame_job.pending && frame_job.requests == 1);
	const cover_image_t *held = shown_picture(); // the screensaver's own copy
	assert(held != &player_cover && held->pixels);
	check_frame(frame_side, frame_side);
	check_one_to_one(held);
	check_page();
	if (bp_is_tempotec_v1()) {
		// The numbers the panel actually shows: 40 px either side, 14 above
		// and below, the strip's 132 px under it.
		lv_area_t f;
		lv_obj_get_coords(frame(), &f);
		assert(f.x1 == 40 && f.y1 == 14 && f.x2 == 199 && f.y2 == 173);
	}

	// Every theme: same frame, same pixels, the page each one asks for -- and
	// no decode asked for again just because the colours changed.
	for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
		theme_set_kind((theme_kind_t)kind);
		check_frame(frame_side, frame_side);
		check_one_to_one(held);
		check_page();
		char name[32];
		snprintf(name, sizeof(name), "framed-theme%d", kind);
		dump_snapshot(name);
	}
	theme_set_kind(THEME_KIND_DARK);
	assert(frame_job.requests == 1);

	/* A track change while it is up: let go of everything, then the next
	 * picture -- stand-in first, its own copy on a later tick. */
	int live_before = live_buffers;
	player_change_track("/mnt/sd/Music/Kid A/01 Everything In Its Right Place.flac", "Everything In Its Right Place");
	assert(live_buffers == live_before - 3); // the framed copy and the player's two
	assert(lv_image_get_src(picture()) == NULL && lv_obj_is_hidden(picture()));
	assert(!lv_obj_is_hidden(placeholder()));
	assert(lv_obj_get_style_bg_image_src(saver_obj(), 0) == NULL); // the blur was the player's
	// No artwork yet: nothing to ask for.
	tick();
	assert(frame_job.requests == 1 && !lv_obj_is_hidden(placeholder()));
	player_lands_art(sleeve, sleeve, 3);
	tick();
	assert(frame_job.pending && frame_job.requests == 2 && strcmp(frame_job.path, player_path) == 0);
	assert(lv_image_get_src(picture()) == &player_cover.dsc);
	frame_decode_lands(frame_side, frame_side, 4);
	tick(); // collected and put straight up: the same picture, only sharper
	held = shown_picture();
	assert(held != &player_cover);
	check_frame(frame_side, frame_side);
	check_one_to_one(held);

	/* A track change with the decode still in flight abandons it. */
	player_change_track("/mnt/sd/Music/Amnesiac/01 Packt Like Sardines.flac", "Packt Like Sardines");
	player_lands_art(sleeve, sleeve, 5);
	tick();
	assert(frame_job.pending && frame_job.requests == 3);
	int releases = frame_job.releases;
	player_change_track("/mnt/sd/Music/Amnesiac/02 Pyramid Song.flac", "Pyramid Song");
	assert(!frame_job.pending && frame_job.releases == releases + 1);

	/* A file whose picture this decode cannot read: the stand-in stays, and
	 * it is not asked again tick after tick -- until the picture changes. */
	player_lands_art(sleeve, sleeve, 6);
	tick();
	assert(frame_job.requests == 4);
	frame_decode_lands(0, 0, 0);
	tick();
	tick();
	tick();
	assert(frame_job.requests == 4 && !frame_job.pending);
	assert(lv_image_get_src(picture()) == &player_cover.dsc);
	assert(lv_image_get_scale(picture()) <= LV_SCALE_NONE);
	player_change_track("/mnt/sd/Music/Amnesiac/03 Pulk Pull Revolving Doors.flac", "Pulk/Pull Revolving Doors");
	player_lands_art(sleeve, sleeve, 7);
	tick();
	assert(frame_job.requests == 5 && frame_job.pending);

	/* A file that only carries a small picture: shown at its own size. */
	frame_decode_lands(100, 100, 8);
	tick();
	held = shown_picture();
	check_frame(100, 100);
	check_one_to_one(held);
	dump_snapshot("framed-small");

	/* Immersive lends a picture cropped to the screen's shape: framed, it
	 * would be a slice of the record, so the note stands in until the copy
	 * of the whole picture lands. */
	player_change_track("/mnt/sd/Music/Amnesiac/04 You And Whose Army.flac", "You And Whose Army?");
	player_lands_art(screen_w, screen_h, 9);
	tick();
	assert(frame_job.pending && frame_job.requests == 6);
	assert(lv_obj_is_hidden(picture()) && !lv_obj_is_hidden(placeholder()));
	frame_decode_lands(frame_side, frame_side, 10);
	tick();
	held = shown_picture();
	check_frame(frame_side, frame_side);
	check_one_to_one(held);

	/* Back to Fill while it is up, with a decode in flight: the copy and the
	 * request go, and the old arrangement returns in every theme. */
	player_change_track("/mnt/sd/Music/Amnesiac/05 I Might Be Wrong.flac", "I Might Be Wrong");
	player_lands_art(sleeve, sleeve, 11);
	tick();
	assert(frame_job.pending && frame_job.requests == 7);
	releases = frame_job.releases;
	screensaver_set_style(SCREENSAVER_STYLE_FILL);
	assert(!frame_job.pending && frame_job.releases == releases + 1);
	check_fill(&player_cover);
	check_nothing_held();
	for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
		theme_set_kind((theme_kind_t)kind);
		check_fill(&player_cover);
		char name[32];
		snprintf(name, sizeof(name), "fill-theme%d", kind);
		dump_snapshot(name);
	}
	theme_set_kind(THEME_KIND_DARK);
	tick();
	assert(frame_job.requests == 7); // Fill asks for nothing

	/* Framed again while it is up: the redraw asks at once. Then dismissed
	 * with that request in flight: nothing is kept, nothing is left pointing
	 * at anything. */
	screensaver_set_style(SCREENSAVER_STYLE_FRAMED);
	assert(frame_job.pending && frame_job.requests == 8);
	check_frame(sleeve <= frame_side ? sleeve : lv_obj_get_width(frame()),
				sleeve <= frame_side ? sleeve : lv_obj_get_height(frame()));
	releases = frame_job.releases;
	hide_now();
	assert(frame_job.releases == releases + 1);
	check_nothing_held();
	assert(lv_image_get_src(picture()) == NULL);
	assert(lv_obj_get_style_bg_image_src(saver_obj(), 0) == NULL);

	/* Pictures from the folder are drawn the one way, whatever the style. */
	go_dark();
	assert(frame_job.pending);
	int asks = folder_asks;
	screensaver_set_source(SCREENSAVER_SOURCE_IMAGES);
	assert(folder_asks == asks + 1); // the first pick, asked for at once
	assert(folder_max_w == note_max_w && folder_max_h == note_max_h);
	assert(!frame_job.pending);
	check_nothing_held();
	wake();
	lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_width(frame()) == screen_w && lv_obj_get_height(frame()) == screen_h);
	assert(lv_obj_get_style_radius(frame(), 0) == 0);
	assert(lv_obj_get_style_bg_image_src(saver_obj(), 0) == NULL);
	int requests = frame_job.requests;
	tick();
	assert(frame_job.requests == requests);
	hide_now();
	screensaver_set_source(SCREENSAVER_SOURCE_ALBUM);

	/* A podcast episode: under the episode's name the strip names the podcast's
	 * author, which only the sidecar carries, rather than the show's own name
	 * the artist field holds. */
	snprintf(playing_feed.author, sizeof(playing_feed.author), "Gimlet Media");
	playing_feed_known = true;
	player_change_track("/mnt/sd/Podcast/Reply All/12345678.flac", "Missing Hit");
	snprintf(state.metadata.artist, sizeof(state.metadata.artist), "Reply All");
	player_lands_art(sleeve, sleeve, 12);
	go_dark();
	wake();
	assert(strcmp(lv_label_get_text(strip_label(0)), "Missing Hit") == 0);
	assert(strcmp(lv_label_get_text(strip_label(1)), "Gimlet Media") == 0);
	hide_now();
	/* The same file with nothing behind it: the artist the tags give stands. */
	playing_feed_known = false;
	go_dark();
	wake();
	assert(strcmp(lv_label_get_text(strip_label(1)), "Reply All") == 0);
	hide_now();

	/* Visualizer replaces the album, not the clock, and responds to PCM. */
	screensaver_set_visualizer(true);
	assert(config_init(config) && config_get_bool("screen", "screensaver_visualizer", false));
	state.status = AUDIO_STATUS_PLAYING; // music is on while the bars are fed below
	go_dark();
	wake();
	lv_obj_t *spectrum = lv_obj_get_child(saver_obj(), 2);
	assert(!lv_obj_is_hidden(spectrum));
	assert(lv_obj_is_hidden(cover_box()));
	assert(!lv_obj_is_hidden(info_strip()));
	lv_obj_t *rail = lv_obj_get_child(spectrum, 0);
	lv_obj_t *idle_note = lv_obj_get_child(spectrum, 1 + VISUALIZER_BANDS * 24); // last before the LED grid
	assert(!lv_obj_is_hidden(rail));
	assert(lv_obj_is_hidden(idle_note));
	// All bars and the rail follow both built-in palettes and a chosen accent,
	// including changes while the screensaver is already visible.
	for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
		theme_set_kind((theme_kind_t)kind);
		assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(spectrum, 0), 0), theme()->accent));
		for (int i = 1; i <= VISUALIZER_BANDS * 24; i++)
			assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(spectrum, i), 0), theme()->accent));
		assert(lv_color_eq(lv_obj_get_style_bg_color(spectrum, 0), lv_color_black()));
	}
	theme_set_accent(1);
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(spectrum, 0), 0), theme()->accent));
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(spectrum, 1), 0), theme()->accent));
	theme_set_accent(0);
	theme_set_kind(THEME_KIND_DARK);
	int16_t pcm[4096 * 2];
	for (int i = 0; i < 4096; i++) pcm[2*i] = pcm[2*i+1] = (int16_t)(24000 * sin(2 * 3.14159265 * 850 * i / 44100));
	int16_t original[4096 * 2];
	memcpy(original, pcm, sizeof(pcm));
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	assert(memcmp(original, pcm, sizeof(pcm)) == 0);
	uint8_t levels[VISUALIZER_BANDS];
	visualizer_levels(levels);
	assert(levels[4] > levels[0]);
	pump(50);
	int first_height = spectrum_bar_height(spectrum, 4);
	assert(first_height > 0 && first_height < 24);
	pump(100);
	int rising_height = spectrum_bar_height(spectrum, 4);
	assert(rising_height > first_height);
	memset(pcm, 0, sizeof(pcm));
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	pump(100);
	int falling_height = spectrum_bar_height(spectrum, 4);
	assert(falling_height > 0 && falling_height < rising_height);

	/* Nothing playing: the rail goes and a note in the accent takes its
	 * place in the field, and the rail comes back when the music does. */
	state.status = AUDIO_STATUS_STOPPED;
	pump(100);
	dump_snapshot("idle-note"); // the accent note where the rail was
	assert(lv_obj_is_hidden(rail));
	assert(!lv_obj_is_hidden(idle_note));
	assert(lv_color_eq(lv_obj_get_style_image_recolor(idle_note, 0), theme()->accent));
	assert(lv_image_get_src(idle_note) == &icon_music_note);
	state.status = AUDIO_STATUS_PLAYING;
	pump(100);
	assert(!lv_obj_is_hidden(rail));
	assert(lv_obj_is_hidden(idle_note));
	state.status = AUDIO_STATUS_PAUSED; // paused is not playing either
	pump(100);
	assert(lv_obj_is_hidden(rail));
	assert(!lv_obj_is_hidden(idle_note));
	state.status = AUDIO_STATUS_PLAYING;
	pump(100);
	assert(!lv_obj_is_hidden(rail));
	assert(lv_obj_is_hidden(idle_note));

	/* The whole scale, not just one tone: equal energy at every band centre
	 * lights every bar -- the bass end included, which used to rest empty
	 * while the treble sat high on its noise floor. And with equal energy
	 * the bass still stands the taller of the two ends: music lives there,
	 * and the mapping is weighted so the display reads the way it sounds. */
	static const double NEON_CENTRES[VISUALIZER_BANDS] = {85, 150, 270, 480, 850, 1500, 2700, 4400};
	for (int i = 0; i < 4096; i++) {
		double t = 0;
		for (int b = 0; b < VISUALIZER_BANDS; b++)
			t += sin(2 * 3.14159265 * NEON_CENTRES[b] * i / 44100);
		pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(2000 * t); // 0.06 a band: no clipping
	}
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	visualizer_levels(levels);
	for (int b = 0; b < VISUALIZER_BANDS; b++) assert(levels[b] > 64);
	assert(levels[0] >= levels[7]);

	/* LED: the bench analyzer. Its own dark red field, sixteen bars of the
	 * lit palette over their dark-red ghosts, a glow behind every lit
	 * stack, caps over the peaks -- and every bar answers music at its own
	 * centre, bass end included. */
	assert((int)lv_obj_get_child_count(spectrum) == 2 + VISUALIZER_BANDS * 24); // rail, bars, idle note; no grid until LED is wanted
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_LED);
	assert(screensaver_visualizer_style() == SCREENSAVER_VIZ_STYLE_LED);
	assert(config_init(config) &&
		   config_get_int("screen", "screensaver_visualizer_style", -1) == SCREENSAVER_VIZ_STYLE_LED);
	assert(!lv_obj_is_hidden(spectrum)); // a drawing, not an on/off: still up
	lv_obj_update_layout(saver_obj());
	assert(lv_color_eq(lv_obj_get_style_bg_color(spectrum, 0), lv_color_make(14, 0, 0)));
	assert(lv_obj_get_style_bg_grad_dir(spectrum, 0) == LV_GRAD_DIR_VER);
	// Neon's grid is untouched underneath: the rail, then its eight bars,
	// then the one layer the analyzer's whole grid lives in.
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(spectrum, 0), 0), theme()->accent));
	assert((int)lv_obj_get_child_count(spectrum) == 2 + VISUALIZER_BANDS * 24 + 1); // rail, bars, idle note, then the LED grid
	lv_obj_t *layer = led_layer_of(spectrum);
	assert(!lv_obj_is_hidden(layer));
	assert((int)lv_obj_get_child_count(layer) ==
		   VISUALIZER_LED_BANDS + VISUALIZER_LED_BANDS * 25); // glows, then bands of segments and a cap
	// The slots are drawn whether or not they are lit: a ghost of the
	// segment that would light there, never a hidden one.
	for (int y = 0; y < 24; y++) {
		lv_obj_t *seg = led_seg(spectrum, 0, y);
		assert(!lv_obj_is_hidden(seg));
		assert(lv_color_eq(lv_obj_get_style_bg_color(seg, 0), LED_UNLIT));
	}
	// The grid fills the panel: the top slot touches the top edge of the
	// screen and the sixteenth bar its right one, with no margin the
	// reference frame has never heard of.
	assert(lv_obj_get_y(led_seg(spectrum, 0, 23)) == 0);
	assert(lv_obj_get_x(led_seg(spectrum, 15, 0)) + lv_obj_get_width(led_seg(spectrum, 15, 0)) >= 239);
	assert(lv_color_eq(lv_obj_get_style_bg_color(led_cap(spectrum, 0), 0), lv_color_make(255, 232, 165)));
	assert(lv_obj_get_style_shadow_width(led_cap(spectrum, 0), 0) == 0); // no grey fog round the caps
	assert(lv_color_eq(lv_obj_get_style_bg_color(led_glow_of(spectrum, 0), 0), lv_color_make(255, 56, 2)));
	assert(lv_obj_get_style_shadow_width(led_glow_of(spectrum, 0), 0) > 0); // the halo
	// The colors are the analyzer's own: a palette change moves none of them.
	for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
		theme_set_kind((theme_kind_t)kind);
		assert(lv_color_eq(lv_obj_get_style_bg_color(spectrum, 0), lv_color_make(14, 0, 0)));
		assert(lv_color_eq(lv_obj_get_style_bg_color(led_seg(spectrum, 0, 0), 0), LED_UNLIT));
		assert(lv_color_eq(lv_obj_get_style_bg_color(led_cap(spectrum, 0), 0), lv_color_make(255, 232, 165)));
	}
	theme_set_kind(THEME_KIND_DARK);
	static const double LED_CENTRES[VISUALIZER_LED_BANDS] = {45,   60,   82,   112,  153,  209,  286,  392,
	                                                         536,  733, 1003, 1372, 1877, 2567, 3510, 4800};
	for (int i = 0; i < 4096; i++) {
		double t = 0;
		for (int b = 0; b < VISUALIZER_LED_BANDS; b++)
			t += sin(2 * 3.14159265 * LED_CENTRES[b] * i / 44100);
		pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(1300 * t); // 0.04 a band: no clipping
	}
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	uint8_t led[VISUALIZER_LED_BANDS];
	visualizer_led_levels(led);
	for (int b = 0; b < VISUALIZER_LED_BANDS; b++) assert(led[b] > 80);
	pump(2500); // every bar settles on its band's own mark
	dump_snapshot("led"); // the analyzer as the reference frame draws it
	for (int b = 0; b < VISUALIZER_LED_BANDS; b++) {
		int height = led_bar_height(spectrum, b);
		assert(height > 8 && height < 24);
		// Lit slots are lit, the rest stay ghosts, and the glow column
		// behind the bar has taken the stack's height.
		for (int y = 0; y < 24; y++)
			assert(led_slot_lit(led_seg(spectrum, b, y)) == (y < height));
		assert(!lv_obj_is_hidden(led_glow_of(spectrum, b)));
	}
	// The lit palette sampled off the reference: white where the light
	// pools at the floor, bright orange up the body of a full bar.
	assert(lv_color_eq(lv_obj_get_style_bg_color(led_seg(spectrum, 0, 0), 0), lv_color_make(255, 255, 240)));
	assert(lv_color_eq(lv_obj_get_style_bg_color(led_seg(spectrum, 0, 10), 0), lv_color_make(255, 172, 8)));
	// At a steady note the bar's own top segment is the cap, the way the
	// reference frame draws it: the bright sliver rides above the bar only
	// while the music has moved on from the peak.
	assert(lv_obj_is_hidden(led_cap(spectrum, 0)));
	// Silence: the bars fall, the caps stay behind and sink after them,
	// and the glow shrinks with the light it was there for.
	memset(pcm, 0, sizeof(pcm));
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	pump(150);
	for (int b = 0; b < VISUALIZER_LED_BANDS; b++) {
		int height = led_bar_height(spectrum, b);
		assert(height < 24 && height > 0);
		assert(!lv_obj_is_hidden(led_glow_of(spectrum, b)));
	}
	assert(!lv_obj_is_hidden(led_cap(spectrum, 0)));
	// Back to Neon while it is up: its black field returns, and the whole
	// analyzer layer -- ghosts, glows, bars and caps -- goes with the style.
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_NEON);
	assert(screensaver_visualizer_style() == SCREENSAVER_VIZ_STYLE_NEON);
	assert(lv_color_eq(lv_obj_get_style_bg_color(spectrum, 0), lv_color_black()));
	assert(lv_obj_get_style_bg_grad_dir(spectrum, 0) == LV_GRAD_DIR_NONE);
	assert(lv_obj_is_hidden(led_layer_of(spectrum)));

	/* Full screen changes the geometry even when the screensaver is up. */
	screensaver_set_visualizer_fullscreen(true);
	lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_height(spectrum) == screen_h);
	assert(lv_obj_get_y(rail) > screen_h - strip_h);
	assert(lv_obj_is_hidden(info_strip()));
	assert(lv_obj_get_index(chevron_btn()) > lv_obj_get_index(spectrum));
	assert(!lv_obj_is_clickable(chevron_btn()));
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_LED);
	lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_height(led_layer_of(spectrum)) == screen_h);
	assert(lv_obj_get_y(led_seg(spectrum, 0, 0)) > screen_h - strip_h);

	/* iTunes shares the same capture, and draws one small RGB565 image. */
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_FILAMENTS);
	assert(lv_obj_is_hidden(rail) && lv_obj_is_hidden(led_layer_of(spectrum)));
	for (int i = 0; i < 4096; i++) {
		pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(5000 * sin(2 * 3.14159265 * 85 * i / 44100));
	}
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	float motion[3];
	visualizer_motion_levels(motion);
	assert(motion[0] > .3f && motion[0] > motion[1] && motion[1] > motion[2]);
	pump(300);
	lv_obj_t *filaments = lv_obj_get_child(spectrum, -1);
	assert(lv_obj_check_type(filaments, &lv_image_class) && !lv_obj_is_hidden(filaments));
	const lv_image_dsc_t *effect = lv_image_get_src(filaments);
	assert(effect && effect->header.cf == LV_COLOR_FORMAT_RGB565);
	assert(effect->header.w <= 120 && effect->header.h <= 160);
	lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_width(filaments) == screen_w && lv_obj_get_height(filaments) == screen_h);
	lv_draw_buf_t *shot = lv_snapshot_take(saver_obj(), LV_COLOR_FORMAT_RGB565);
	assert(shot);
	int colored = 0;
	for (int y = screen_h - strip_h; y < screen_h - 36; y++) {
		const uint16_t *row = (const uint16_t *)(shot->data + y * shot->header.stride);
		for (int x = 0; x < screen_w; x++) if (row[x]) colored++;
	}
	assert(colored > 100); // drawn in the region previously reserved for the strip
	lv_draw_buf_destroy(shot);
	dump_snapshot("itunes-full-screen");

	// The layers can run independently; Sparks alone is dark without PCM.
	screensaver_set_visualizer_layers(FILAMENTS_SPARKS);
	screensaver_set_visualizer_layers(0);
	assert(screensaver_visualizer_layers() == FILAMENTS_SPARKS);
	assert(config_init(config));
	assert(config_get_bool("screen", "screensaver_viz_fullscreen", false));
	assert(config_get_int("screen", "screensaver_visualizer_style", -1) == SCREENSAVER_VIZ_STYLE_FILAMENTS);
	assert(config_get_int("screen", "screensaver_visualizer_layers", -1) == FILAMENTS_SPARKS);

	go_dark();
	assert(lv_image_get_src(filaments) == NULL);
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	visualizer_motion_levels(motion);
	assert(motion[0] == 0 && motion[1] == 0 && motion[2] == 0);
	pump(200);
	assert(lv_image_get_src(filaments) == NULL);
	wake();
	pump(50);
	effect = lv_image_get_src(filaments);
	assert(effect);
	for (uint32_t i = 0; i < effect->data_size; i++) assert(effect->data[i] == 0);
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	pump(200);
	bool sparks_lit = false;
	for (uint32_t i = 0; i < effect->data_size; i++) sparks_lit |= effect->data[i] != 0;
	assert(sparks_lit);

	state.status = AUDIO_STATUS_PAUSED;
	pump(50);
	assert(lv_image_get_src(filaments) == NULL && !lv_obj_is_hidden(idle_note));
	state.status = AUDIO_STATUS_PLAYING;
	screensaver_set_visualizer_fullscreen(false);
	pump(50);
	lv_obj_update_layout(saver_obj());
	assert(!lv_obj_is_hidden(info_strip()) && lv_obj_get_height(filaments) == screen_h - strip_h);

	/* Pulse Lines: the same shared capture, drawn as one RGB565 image of
	 * stacked ridges, at the V1's panel size at most. */
	screensaver_set_visualizer_fullscreen(true);
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_PULSE_LINES);
	assert(lv_obj_is_hidden(rail) && lv_obj_is_hidden(led_layer_of(spectrum)));
	for (int i = 0; i < 4096; i++) {
		pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(5000 * sin(2 * 3.14159265 * 85 * i / 44100));
	}
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	uint8_t pulse_bands[VISUALIZER_PULSE_BANDS];
	visualizer_pulse_levels(pulse_bands);
	assert(pulse_bands[0] > 0);
	pump(300);
	lv_obj_t *pulse = lv_obj_get_child(spectrum, -1);
	assert(lv_obj_check_type(pulse, &lv_image_class) && !lv_obj_is_hidden(pulse));
	const lv_image_dsc_t *ridges = lv_image_get_src(pulse);
	assert(ridges && ridges->header.cf == LV_COLOR_FORMAT_RGB565);
	assert(ridges->header.w <= 240 && ridges->header.h <= 320);
	assert(ridges->header.w == screen_w && ridges->header.h == screen_h);
	lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_width(pulse) == screen_w && lv_obj_get_height(pulse) == screen_h);
	lv_draw_buf_t *ridge_shot = lv_snapshot_take(saver_obj(), LV_COLOR_FORMAT_RGB565);
	assert(ridge_shot);
	int ridge_pixels = 0;
	for (int y = screen_h - strip_h; y < screen_h - 36; y++) {
		const uint16_t *row = (const uint16_t *)(ridge_shot->data + y * ridge_shot->header.stride);
		for (int x = 0; x < screen_w; x++) if (row[x]) ridge_pixels++;
	}
	assert(ridge_pixels > 100); // drawn in the region previously reserved for the strip
	lv_draw_buf_destroy(ridge_shot);
	dump_snapshot("pulse-lines-full-screen");

	// The style switch and the idle note both drop the ridges' image.
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_NEON);
	assert(lv_image_get_src(pulse) == NULL);
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_PULSE_LINES);
	pump(50);
	assert(lv_image_get_src(pulse));
	state.status = AUDIO_STATUS_PAUSED;
	pump(50);
	assert(lv_image_get_src(pulse) == NULL && !lv_obj_is_hidden(idle_note));
	state.status = AUDIO_STATUS_PLAYING;
	screensaver_set_visualizer_fullscreen(false);
	pump(50);
	lv_obj_update_layout(saver_obj());
	assert(!lv_obj_is_hidden(info_strip()) && lv_obj_get_height(pulse) == screen_h - strip_h);
	pump(50);
	assert(lv_image_get_src(pulse));
	assert(lv_obj_get_height(pulse) == screen_h - strip_h);
	// The deck is a separate layer and follows the same lifecycle in both sizes.
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_TAPE_DECK);
	assert(screensaver_visualizer_style() == SCREENSAVER_VIZ_STYLE_TAPE_DECK);
	state.progress_total_secs = 100; state.progress_current_secs = 25;
	pump(100);
	lv_obj_t *deck = lv_obj_get_child(spectrum, -1);
	assert(deck && !lv_obj_is_hidden(deck));
	lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_width(deck) == screen_w);
	assert(lv_obj_get_height(deck) == screen_h - strip_h);
	// Both parts of the title are centered as a single group in the label.
	lv_obj_t *title_field = lv_obj_get_child(deck, 2);
	lv_obj_t *side_text = lv_obj_get_child(deck, 3);
	lv_obj_t *name_text = lv_obj_get_child(deck, 4);
	int field_mid_x = 2 * lv_obj_get_x(title_field) + lv_obj_get_width(title_field);
	int text_mid_x = lv_obj_get_x(side_text) + lv_obj_get_x(name_text) + lv_obj_get_width(name_text);
	assert(abs(field_mid_x - text_mid_x) <= 2);
	assert(abs(2 * lv_obj_get_y(side_text) + lv_obj_get_height(side_text) -
	           (2 * lv_obj_get_y(title_field) + lv_obj_get_height(title_field))) <= 2);
	assert(lv_obj_get_x(side_text) >= lv_obj_get_x(title_field));
	assert(lv_obj_get_x(name_text) + lv_obj_get_width(name_text) <=
	       lv_obj_get_x(title_field) + lv_obj_get_width(title_field));
	// Tape area follows progress, and all eight EQ bars fit below the shell.
	lv_obj_t *aperture = lv_obj_get_child(deck, 5);
	lv_obj_t *supply = lv_obj_get_child(aperture, 0);
	lv_obj_t *takeup = lv_obj_get_child(aperture, 1);
	assert(lv_obj_get_width(supply) > lv_obj_get_width(takeup));
	// The inner dark wells and rings must have the same center in both hubs;
	// an LVGL border insets child coordinates by one pixel on each axis.
	for (int i = 0; i < 2; i++) {
		lv_obj_t *hub = lv_obj_get_child(deck, i ? 13 : 6);
		lv_obj_t *well = lv_obj_get_child(hub, 0);
		lv_area_t outer, inner;
		lv_obj_get_coords(hub, &outer); lv_obj_get_coords(well, &inner);
		assert(outer.x1 + outer.x2 == inner.x1 + inner.x2);
		assert(outer.y1 + outer.y2 == inner.y1 + inner.y2);
	}
	// The reel keeps rotating; the new plate has two holes and a screw.
	lv_obj_t *spoke = lv_obj_get_child(deck, 7);
	lv_obj_t *plate = lv_obj_get_child(deck, 20);
	assert(lv_obj_get_child_count(plate) == 3);
	int spoke_x = lv_obj_get_x(spoke), spoke_y = lv_obj_get_y(spoke);
	int spoke_angle = lv_obj_get_style_transform_rotation(spoke, 0);
	assert(lv_obj_get_width(spoke) < lv_obj_get_height(spoke));
	// Each 50 ms frame advances by less than a full 32-step LUT slot,
	// rather than pausing and jumping to the next discrete angle.
	for (int frame = 0; frame < 4; frame++) {
		int before = lv_obj_get_style_transform_rotation(spoke, 0);
		pump(50);
		int delta = (lv_obj_get_style_transform_rotation(spoke, 0) - before + 3600) % 3600;
		assert(delta > 0 && delta < 112);
	}
	pump(200); lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_x(spoke) != spoke_x || lv_obj_get_y(spoke) != spoke_y);
	assert(lv_obj_get_style_transform_rotation(spoke, 0) != spoke_angle);
	state.progress_current_secs = 75;
	pump(50); lv_obj_update_layout(saver_obj());
	assert(lv_obj_get_width(supply) < lv_obj_get_width(takeup));
	assert(lv_obj_get_child_count(deck) == 34); // details, but no transport buttons
	for (int i = 0; i < 8; i++) {
		lv_obj_t *bar = lv_obj_get_child(deck, 22 + i);
		assert(lv_obj_get_width(bar) > 0 && lv_obj_get_height(bar) >= 2);
		assert(lv_obj_get_y(bar) >= 0 && lv_obj_get_y(bar) + lv_obj_get_height(bar) <= lv_obj_get_height(deck));
	}
	// The tape stays behind the label; the shell stays neutral while the
	// EQ follows accent changes without rebuilding the visualizer.
	state.progress_current_secs = 0;
	pump(50); lv_obj_update_layout(saver_obj());
	lv_obj_t *label_field = lv_obj_get_child(deck, 2);
	assert(lv_obj_get_y(aperture) >= lv_obj_get_y(label_field) + lv_obj_get_height(label_field));
	assert(lv_obj_get_parent(supply) == aperture && lv_obj_get_parent(takeup) == aperture);
	theme_set_accent(1);
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(deck, 0), 0), lv_color_hex(0x555b59)));
	for (int i = 0; i < 8; i++)
		assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(deck, 22+i), 0), theme()->accent));
	theme_set_accent(0);
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(deck, 0), 0), lv_color_hex(0x555b59)));
	dump_snapshot("tape-deck");
	state.status = AUDIO_STATUS_PAUSED;
	pump(50);
	assert(!lv_obj_is_hidden(idle_note));
	state.status = AUDIO_STATUS_PLAYING;
	pump(50);
	// Leave iTunes selected for the sections below, as the filaments block did.
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_FILAMENTS);
	assert(lv_image_get_src(pulse) == NULL);

	// Hide the whole hint, including its background, regardless of source.
	screensaver_set_show_chevron(false);
	assert(lv_obj_is_hidden(chevron_btn()));
	assert(config_init(config) && !config_get_bool("screen", "screensaver_chevron", true));

	// Pictures and album art do not inherit the fullscreen visualizer setting.
	screensaver_set_visualizer_fullscreen(true);
	screensaver_set_source(SCREENSAVER_SOURCE_IMAGES);
	assert(lv_obj_is_hidden(spectrum) && !lv_obj_is_hidden(info_strip()));
	assert(lv_image_get_src(filaments) == NULL);
	assert(lv_obj_is_hidden(chevron_btn()));
	screensaver_set_source(SCREENSAVER_SOURCE_ALBUM);
	assert(!lv_obj_is_hidden(spectrum) && lv_obj_is_hidden(info_strip()));
	pump(50);
	assert(lv_image_get_src(filaments));
	assert(lv_obj_is_hidden(chevron_btn()));
	dismiss_with_swipe();
	assert(lv_image_get_src(filaments) == NULL);
	wake();
	assert(lv_obj_is_hidden(chevron_btn()));
	screensaver_set_show_chevron(true);
	assert(!lv_obj_is_hidden(chevron_btn()));

	/* Visualizer + Picture: the visualizer while music plays, a folder
	 * picture when it does not. The swap happens on the once-a-second clock
	 * tick, playback state and nothing else -- and with full screen out of
	 * the way, the two layers trade places both ways. */
	screensaver_set_visualizer_style(SCREENSAVER_VIZ_STYLE_NEON); // the filaments section above left its own style behind
	screensaver_set_visualizer_fullscreen(false);
	screensaver_set_source(SCREENSAVER_SOURCE_AUTO);
	assert(screensaver_source() == SCREENSAVER_SOURCE_AUTO);
	assert(config_init(config) && config_get_int("screen", "screensaver_source", -1) == SCREENSAVER_SOURCE_AUTO);
	assert(!lv_obj_is_hidden(spectrum) && lv_obj_is_hidden(cover_box())); // still playing
	state.status = AUDIO_STATUS_PAUSED;
	pump(1010); // the clock tick sees the pause
	assert(lv_obj_is_hidden(spectrum) && !lv_obj_is_hidden(cover_box()));
	// No folder picture ever lands here (the stubbed folder is empty), so the
	// paused screen shows the placeholder note where the picture goes.
	assert(lv_obj_is_hidden(picture()));
	assert(!lv_obj_is_hidden(placeholder()));
	state.status = AUDIO_STATUS_PLAYING;
	pump(1010);
	assert(!lv_obj_is_hidden(spectrum) && lv_obj_is_hidden(cover_box()));
	state.status = AUDIO_STATUS_STOPPED;
	pump(1010);
	assert(lv_obj_is_hidden(spectrum) && !lv_obj_is_hidden(cover_box()));
	// Music restarted while the panel was off has to come up as the
	// visualizer, fed and animating -- not a frozen screen and not the
	// picture with the bars dead behind it.
	state.status = AUDIO_STATUS_PAUSED;
	go_dark();
	state.status = AUDIO_STATUS_PLAYING;
	wake();
	assert(!lv_obj_is_hidden(spectrum) && lv_obj_is_hidden(cover_box()));
	memset(pcm, 0, sizeof(pcm));
	for (int i = 0; i < 4096; i++) pcm[2 * i] = pcm[2 * i + 1] = (int16_t)(24000 * sin(2 * 3.14159265 * 850 * i / 44100));
	visualizer_feed(pcm, 4096, 2, 16, 44100);
	pump(100);
	assert(spectrum_bar_height(spectrum, 4) > 0);
	// Back to the album source: everything as it was.
	screensaver_set_source(SCREENSAVER_SOURCE_ALBUM);
	assert(!lv_obj_is_hidden(spectrum));

	screensaver_set_visualizer(false);
	assert(lv_obj_is_hidden(spectrum));
	assert(!lv_obj_is_hidden(cover_box()));
	hide_now();

	/* Switched off with the screensaver up: everything goes with it. */
	go_dark();
	assert(frame_job.pending);
	screensaver_set_enabled(false);
	for (int i = 0; i < 100 && screensaver_is_visible(); i++) {
		pump(10);
	}
	assert(!screensaver_is_visible());
	check_nothing_held();

	check_settings_card(argv[1]);

	cover_free(&player_cover);
	cover_free(&player_backdrop);
	assert(live_buffers == 0);
	lv_deinit();
	unlink(config);
	rmdir(dir);
	printf("PASS screensaver artwork and visualizers (%dx%d, %s)\n", screen_w, screen_h,
		   saved_framed ? "saved setting" : "default setting");
	return 0;
}
