// Real coverflow.c + theme.c LVGL RGB565 framebuffer test for Liquid Glass.
//
// Opens the Cover Flow sheet with a 5-track album in Liquid Glass mode, taps
// the middle record through a real pointer indev so back_veil and back_card
// open and animate to full size, and verifies on the rendered RGB565 pixels
// that neither the sheet ground nor the opened tracklist card produces the
// vertical RGB565 colour banding (or loses its borderless dark styling when
// leaving Liquid Glass).

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lvgl/lvgl.h"
#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverflow.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/glass.h"
#include "src/gui/shell/glassbg.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/quickpanel.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/topbar.h"
#include "src/system/addons/addons.h"
#include "src/system/audio/usbdac.h"
#include "src/system/bluetooth/btreceiver.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/library/library.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"

#define W 240
#define H 320

static uint16_t framebuffer[W * H];

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
	(void)area;
	(void)px_map;
	lv_display_flush_ready(disp);
}

static bool touch_down = false;
static lv_point_t touch_pt = {0, 0};

static void indev_read_cb(lv_indev_t *indev, lv_indev_data_t *data) {
	(void)indev;
	data->state = touch_down ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
	data->point = touch_pt;
}

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32, font_ui_64_bold;

static void init_fonts(void) {
	lv_font_t *all[] = {&font_ui_14, &font_ui_16, &font_ui_18, &font_ui_20, &font_ui_20_bold,
						&font_ui_22, &font_ui_22_bold, &font_ui_24, &font_ui_24_bold, &font_ui_26,
						&font_ui_28, &font_ui_32, &font_ui_64_bold};
	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		*all[i] = lv_font_montserrat_14;
	}
	font_ui_18 = lv_font_montserrat_16;
	font_ui_20 = font_ui_24 = font_ui_24_bold = lv_font_montserrat_16;
}

// ---- Stubs ----------------------------------------------------------------

const char *tr(const char *key) { return key; }
void fonts_register_change(void (*cb)(void)) { (void)cb; }
void bootlogo_set(int choice, bool dark) { (void)choice; (void)dark; }
bool bootpic_present(void) { return false; }

uint8_t *jpeg_scaled_decode(const uint8_t *d, size_t s, int m, int *w, int *h, int *sw, int *sh) {
	(void)d; (void)s; (void)m; (void)w; (void)h; (void)sw; (void)sh;
	return NULL;
}
uint8_t *jpeg_planes_decode(const uint8_t *d, size_t s, int b, size_t bg, int *w, int *h, size_t *pk) {
	(void)d; (void)s; (void)b; (void)bg; (void)w; (void)h; (void)pk;
	return NULL;
}
uint8_t *png_scaled_decode(const uint8_t *d, size_t s, int m, int *w, int *h) {
	(void)d; (void)s; (void)m; (void)w; (void)h;
	return NULL;
}

bool gui_post(void (*cb)(void *), void *user) { (void)cb; (void)user; return true; }
void gui_notify_no_card(void) {}
bool addons_enabled(const char *id) { (void)id; return true; }
bool gestures_stock(void) { return false; }

bool quickpanel_is_open(void) { return false; }
bool quickpanel_blocked(void) { return false; }
bool usbdac_is_active(void) { return false; }
bool btreceiver_is_active(void) { return false; }
bool topbar_is_hidden(void) { return false; }
void topbar_set_hidden(bool hidden) { (void)hidden; }
void topbar_bring_to_front(void) {}

lv_obj_t *player_screen = NULL;
void player_refresh_now_playing(void) {}
bool player_sheet_is_open(void) { return false; }
bool player_sheet_drag_active(void) { return false; }
const lv_image_dsc_t *player_cover_image(void) { return NULL; }
void player_register_cover_observer(void (*cb)(void)) { (void)cb; }

bool switcher_back_drag_active(void) { return false; }
void switch_screen(lv_obj_t *target) { (void)target; }

uint32_t cover_dominant_tone(const cover_image_t *cover) { (void)cover; return 0; }
bool cover_thumb_cached(const char *path, int size, cover_image_t *out) {
	(void)path; (void)size; (void)out;
	return false;
}
bool cover_blur_fill(const cover_image_t *src, int out_w, int out_h, cover_image_t *out) {
	(void)src; (void)out_w; (void)out_h; (void)out;
	return false;
}
void cover_free(cover_image_t *img) { (void)img; }

void coverloader_start(void) {}
void coverloader_request(int slot, const char *path, int size) { (void)slot; (void)path; (void)size; }
void coverloader_release(int slot) { (void)slot; }
bool coverloader_take(int slot, cover_image_t *out, bool *finished) {
	(void)slot; (void)out;
	if (finished) *finished = false;
	return false;
}

void playlist_set_album(const char *album) { (void)album; }
bool device_state_play_index(library_index_t *ix, int start_index) { (void)ix; (void)start_index; return true; }
void device_state_refresh_normalization(void) {}

// Fake 1-album library with 5 tracks (matching the reported opened card).
struct library_index {
	library_list_t kind;
};

static const char *const fake_tracks[5] = {
	"North London Pace",
	"Blow You Away (Delilah)",
	"Wait For A Minute",
	"Keep Moving",
	"Blue Lab Intro",
};

bool library_is_open(void) { return true; }
void library_album_title(const char *value, char *out, size_t size) {
	snprintf(out, size, "%s", value ? value : "");
}
bool library_album_explicit(const char *album_value) { (void)album_value; return false; }
bool library_track_explicit(const char *path) { (void)path; return false; }
bool library_album_artist(const char *album, char *out, size_t size) {
	(void)album;
	snprintf(out, size, "Blue Lab Beats");
	return true;
}

library_index_t *library_index_open(library_list_t kind, library_filter_t filter, const char *value,
									library_order_t order, bool allow_partial) {
	(void)filter; (void)value; (void)order; (void)allow_partial;
	library_index_t *ix = calloc(1, sizeof(*ix));
	assert(ix);
	ix->kind = kind;
	return ix;
}
void library_index_close(library_index_t *ix) { free(ix); }
library_index_t *library_index_clone(const library_index_t *ix) {
	library_index_t *copy = calloc(1, sizeof(*copy));
	assert(copy);
	if (ix) *copy = *ix;
	return copy;
}
int library_index_count(const library_index_t *ix) {
	if (!ix) return 0;
	return ix->kind == LIBRARY_LIST_ALBUMS ? 1 : 5;
}
int library_index_find_name(const library_index_t *ix, const char *name) {
	(void)ix; (void)name;
	return -1;
}
int library_index_window(const library_index_t *ix, int offset, int count, library_row_cb cb, void *user) {
	if (!ix || !cb || offset < 0) return 0;
	int total = library_index_count(ix);
	int written = 0;
	for (int i = offset; i < total && written < count; i++) {
		if (ix->kind == LIBRARY_LIST_ALBUMS) {
			if (!cb("The Blue Lab Beats Show", "/sd/blb/01.flac", "Blue Lab Beats", user)) break;
		} else {
			char path[64];
			snprintf(path, sizeof(path), "/sd/blb/%02d.flac", i + 1);
			if (!cb(fake_tracks[i], path, "Blue Lab Beats", user)) break;
		}
		written++;
	}
	return written;
}

// ---- Helpers --------------------------------------------------------------

static void pump(lv_display_t *disp, int total_ms) {
	for (int t = 0; t < total_ms; t += 20) {
		lv_tick_inc(20);
		lv_timer_handler();
	}
	lv_refr_now(disp);
}

static lv_obj_t *find_child_at(lv_obj_t *parent, int min_w, int min_h) {
	uint32_t n = lv_obj_get_child_count(parent);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *c = lv_obj_get_child(parent, (int32_t)i);
		if (lv_obj_get_width(c) >= min_w && lv_obj_get_height(c) >= min_h) {
			return c;
		}
	}
	return NULL;
}

static void assert_col_uniform(const char *label, int x, int y0, int y1, uint16_t expected, bool check_exact) {
	uint16_t first = framebuffer[y0 * W + x];
	if (check_exact && first != expected) {
		fprintf(stderr, "%s at (%d,%d): got 0x%04x expected 0x%04x\n", label, x, y0, first, expected);
		assert(first == expected);
	}
	for (int y = y0; y <= y1; y++) {
		uint16_t v = framebuffer[y * W + x];
		if (v != first) {
			fprintf(stderr, "%s band/step at x=%d y=%d: got 0x%04x vs first 0x%04x\n", label, x, y, v, first);
			assert(v == first);
		}
	}
}

int main(void) {
	char dir[] = "/tmp/sonix-coverflow-test-XXXXXX";
	assert(mkdtemp(dir));
	char config[256];
	snprintf(config, sizeof(config), "%s/device_config.ini", dir);
	config_init(config);

	lv_init();
	init_fonts();
	lv_display_t *disp = lv_display_create(W, H);
	lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
	lv_display_set_buffers(disp, framebuffer, NULL, sizeof(framebuffer), LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(disp, flush_cb);

	lv_indev_t *indev = lv_indev_create();
	lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
	lv_indev_set_read_cb(indev, indev_read_cb);

	theme_init();
	glassbg_init();
	glass_init();

	gui_config_t cfg = {
		.screen_width = W,
		.screen_height = H,
		.padding = 8,
		.top_bar_height = 22,
		.sd_root_path = dir,
	};
	coverflow_init(&cfg);
	coverflow_set_enabled(true);
	theme_set_kind(THEME_KIND_LIQUID_GLASS);
	theme_set_dynamic_tint(false);

	coverflow_open();
	assert(coverflow_is_open());
	pump(disp, 500);

	// The Cover Flow sheet ground in clear Liquid Glass must be one uniform
	// multiple-of-8 RGB565 dark colour (0x1082 = (16,16,16)), not a banded ramp.
	uint16_t expected_ground = ((16 >> 3) << 11) | ((16 >> 2) << 5) | (16 >> 3);
	assert_col_uniform("sheet ground top band", 4, 24, 52, expected_ground, true);
	assert_col_uniform("sheet ground foot band", 4, 265, 315, expected_ground, true);

	// Tap the middle record to flip open the 5-track back_card.
	touch_pt.x = W / 2;
	touch_pt.y = 143;
	touch_down = true;
	pump(disp, 60);
	touch_down = false;
	pump(disp, 600);

	// Locate sheet -> back_veil -> back_card in the layer_top widget tree.
	lv_obj_t *top = lv_layer_top();
	lv_obj_t *sheet = find_child_at(top, W, H);
	assert(sheet);
	lv_obj_t *back_veil = find_child_at(sheet, W, H);
	assert(back_veil);
	assert(!lv_obj_is_hidden(back_veil));
	lv_obj_t *back_card = find_child_at(back_veil, 200, 100);
	assert(back_card);

	lv_area_t card_coords;
	lv_obj_get_coords(back_card, &card_coords);
	int card_h = card_coords.y2 - card_coords.y1 + 1;
	assert(card_coords.x2 - card_coords.x1 + 1 >= 210);
	assert(card_h >= 240);
	assert(lv_obj_get_style_bg_grad_dir(back_card, LV_PART_MAIN) == LV_GRAD_DIR_NONE);

	// Both side padding columns inside back_card (clear of the 180 px body and
	// r=14 corners) must render as one solid RGB565 value (0x2945 = 40,40,40)
	// from header through track 5 -- zero horizontal quantization bands.
	uint16_t expected_card = ((40 >> 3) << 11) | ((40 >> 2) << 5) | (40 >> 3);
	int pad_left_x = card_coords.x1 + 8;
	int pad_right_x = card_coords.x2 - 8;
	int y_top = card_coords.y1 + 16;
	int y_bot = card_coords.y2 - 16;
	assert_col_uniform("back_card left padding (clear)", pad_left_x, y_top, y_bot, expected_card, true);
	assert_col_uniform("back_card right padding (clear)", pad_right_x, y_top, y_bot, expected_card, true);
	// And back_veil beside the card matches the uniform ground too.
	assert_col_uniform("back_veil margin (clear)", 4, 40, 280, expected_ground, true);

	// Tinted Liquid Glass keeps both back_card and back_veil band-free too.
	theme_set_accent(8);
	theme_set_dynamic_tint(true);
	pump(disp, 40);
	assert(lv_obj_get_style_bg_grad_dir(back_card, LV_PART_MAIN) == LV_GRAD_DIR_NONE);
	assert(framebuffer[y_top * W + pad_left_x] != expected_card);
	assert_col_uniform("back_card left padding (tinted)", pad_left_x, y_top, y_bot, 0, false);
	assert_col_uniform("back_card right padding (tinted)", pad_right_x, y_top, y_bot, 0, false);
	assert_col_uniform("back_veil margin (tinted)", 4, 40, 280, 0, false);

	// Leaving Liquid Glass restores back_card's zero border width (does not
	// uncover LVGL's default card border) and restores the translucent dark veil.
	theme_set_dynamic_tint(false);
	theme_set_kind(THEME_KIND_DARK);
	pump(disp, 40);
	assert(lv_obj_get_style_border_width(back_card, LV_PART_MAIN) == 0);
	assert(lv_obj_get_style_bg_opa(back_veil, LV_PART_MAIN) == LV_OPA_60);

	// Returning to Liquid Glass keeps the uniform card fill.
	theme_set_kind(THEME_KIND_LIQUID_GLASS);
	pump(disp, 40);
	assert_col_uniform("back_card after theme round-trip", pad_left_x, y_top, y_bot, expected_card, true);

	printf("PASS coverflow liquid-glass card & sheet rendering\n");
	return 0;
}
