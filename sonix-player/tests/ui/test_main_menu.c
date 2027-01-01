/* Real LVGL, menus, appearance controls, themes, translations and persistence.
 * Only fonts and unrelated playback/navigation/board services are substituted. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/ebook/ebookpage.h"
#include "src/gui/library/audiobooks.h"
#include "src/gui/library/libraryscan.h"
#include "src/gui/library/medialist.h"
#include "src/gui/library/music.h"
#include "src/gui/library/playlistpage.h"
#include "src/gui/library/search.h"
#include "src/gui/nowplaying/coverflow.h"
#include "src/gui/shell/gestures.h"
#include "src/gui/nowplaying/player.h"
#include "src/system/streaming/podcast.h"
#include "src/gui/settings/appearance.h"
#include "src/gui/settings/volumesteprow.h"
#include "src/system/device/volumestep.h"
#include "src/gui/settings/bootpicpage.h"
#include "src/gui/settings/glassbgpage.h"
#include "src/gui/shell/glassbg.h"
#include "src/gui/settings/iconsetpage.h"
#include "src/gui/settings/themefilepage.h"
#include "src/gui/settings/musicsettings.h"
#include "src/gui/settings/settings.h"
#include "src/gui/shell/corners.h"
#include "src/gui/shell/glassicons.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/iconset.h"
#include "src/gui/shell/icons.h"
#include "lvgl/src/core/lv_obj_draw_private.h"
#include "src/gui/shell/main_menu.h"
#include "src/gui/shell/main_menu_icons.h"
#include "src/gui/shell/morepage.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/system/addons/addons.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/shell/topbar.h"
#include "src/gui/streaming/streaming.h"
#include "src/gui/wireless/wireless.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/device/bootlogo.h"
#include "src/system/device/bootpic.h"
#include "src/system/library/audiobookdb.h"
#include "src/system/library/library.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"

// music.c's compact header opens Stats from the Music page. The page itself
// is exercised by test_stats; here it only has to exist for the link.
lv_obj_t *stats_screen;
void stats_refresh(void) {}

static void check_custom_theme(void) {
	char root[] = "/tmp/sonix-theme-XXXXXX";
	assert(mkdtemp(root));
	char dir[256], path[512];
	snprintf(dir, sizeof(dir), "%s/Themes", root);
	snprintf(path, sizeof(path), "%s/custom.ini", dir);
	assert(mkdir(dir, 0700) == 0);
	theme_set_card_root(root);
	assert(!theme_reload_custom());
	theme_set_kind(THEME_KIND_CUSTOM);
	assert(theme_get_kind() != THEME_KIND_CUSTOM);
	FILE *f = fopen(path, "w");
	assert(f);
	fputs("[theme]\nscreen_bg = #010203\nsurface = #101112\nsurface_pressed = #202122\n"
		"panel = #303132\ncover_bg = #404142\ntext_primary = #f0f1f2\n"
		"text_secondary = #a0a1a2\naccent = #123456\n", f);
	assert(fclose(f) == 0);
	theme_set_kind(THEME_KIND_CUSTOM);
	assert(theme_get_kind() == THEME_KIND_CUSTOM);
	assert(strcmp(config_get("ui", "theme", ""), "custom") == 0);
	assert(theme()->screen_bg.red == 1 && theme()->screen_bg.green == 2);
	assert(theme()->accent.blue == 0x56);
	// A changed file is picked up without restarting the player.
	f = fopen(path, "w");
	assert(f);
	fputs("[theme]\nscreen_bg = #040506\nsurface = #101112\nsurface_pressed = #202122\n"
		"panel = #303132\ncover_bg = #404142\ntext_primary = #f0f1f2\n"
		"text_secondary = #a0a1a2\naccent = #123456\n", f);
	assert(fclose(f) == 0);
	assert(theme_reload_custom());
	assert(theme()->screen_bg.red == 4);
	// Multiple named palettes can coexist; selection remembers the basename.
	char other[512];
	snprintf(other, sizeof(other), "%s/rose-pine.ini", dir);
	f = fopen(other, "w");
	assert(f);
	fputs("[theme]\nscreen_bg = #070809\nsurface = #101112\nsurface_pressed = #202122\n"
		"panel = #303132\ncover_bg = #404142\ntext_primary = #f0f1f2\n"
		"text_secondary = #a0a1a2\naccent = #123456\n", f);
	assert(fclose(f) == 0);
	char names[4][256];
	assert(theme_custom_files(names, 4) == 2);
	assert(strcmp(names[0], "custom.ini") == 0);
	assert(strcmp(names[1], "rose-pine.ini") == 0);
	assert(!theme_select_custom_file("../rose-pine.ini"));
	assert(theme_select_custom_file("rose-pine.ini"));
	assert(strcmp(theme_custom_file(), "rose-pine.ini") == 0);
	assert(strcmp(config_get("ui", "theme_file", ""), "rose-pine.ini") == 0);
	assert(theme()->screen_bg.red == 7);
	assert(theme_select_custom_file("custom.ini"));
	assert(theme()->screen_bg.red == 4);
	// The Appearance switch dresses a selected custom palette with the
	// Tokyo-style function-matched layout; off keeps the classic artwork.
	theme_set_kind(THEME_KIND_CUSTOM);
	assert(theme_get_kind() == THEME_KIND_CUSTOM);
	assert(!theme_uses_function_glyphs());
	theme_set_custom_tokyo_layout(true);
	assert(theme_uses_function_glyphs());
	theme_set_custom_tokyo_layout(false);
	assert(!theme_uses_function_glyphs());
	// Invalid edits must not partially repaint or change the saved choice.
	f = fopen(path, "w");
	assert(f);
	fputs("[theme]\nscreen_bg = #zzzzzz\n", f);
	assert(fclose(f) == 0);
	assert(!theme_reload_custom());
	assert(theme()->screen_bg.red == 4);
	theme_set_kind(THEME_KIND_DARK);
	theme_set_kind(THEME_KIND_CUSTOM);
	assert(theme_get_kind() == THEME_KIND_DARK);
	assert(unlink(other) == 0);
	assert(unlink(path) == 0);
	assert(rmdir(dir) == 0);
	assert(rmdir(root) == 0);
	theme_set_card_root(NULL);
}

const char *storage_sd_root(void) { return NULL; }

lv_obj_t *streaming_screen, *wireless_screen;
lv_obj_t *audiobooks_screen, *morepage_screen, *settings_screen, *player_screen;
lv_obj_t *ebookpage_screen, *browser_screen, *musicsettings_screen;

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32;
void thread_be_background(const char *name) { (void)name; }
void thread_be_low_priority(const char *name) { (void)name; }

static void (*font_callbacks[16])(void);
static int font_callback_count;
static int text_size = FONTS_TEXT_NORMAL;

static void init_fonts(void) {
	lv_font_t *fonts[] = {
		&font_ui_14, &font_ui_16, &font_ui_18, &font_ui_20, &font_ui_20_bold,
		&font_ui_22, &font_ui_22_bold, &font_ui_24, &font_ui_24_bold,
		&font_ui_26, &font_ui_28, &font_ui_32,
	};
	for (size_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++) {
		*fonts[i] = lv_font_montserrat_14;
	}
}

void fonts_register_change(void (*cb)(void)) {
	assert(font_callback_count < 16);
	font_callbacks[font_callback_count++] = cb;
}
int fonts_text_size(void) { return text_size; }
bool fonts_set_text_size(int size) {
	text_size = size;
	/* Deliberately enlarge the footer enough to force the grid to reflow. */
	font_ui_14.line_height = size == FONTS_TEXT_LARGE ? 24 : 14;
	for (int i = 0; i < font_callback_count; i++) {
		font_callbacks[i]();
	}
	return true;
}
const char *fonts_choice(void) { return "default"; }
bool fonts_set_face(const char *id) { return strcmp(id, "default") == 0; }
bool fonts_reload(void) { return true; }
bool fontdownload_present(const char *sd_root) { (void)sd_root; return false; }
bool fontdownload_install(const char *sd_root) { (void)sd_root; return false; }
int fonts_choices(const char **ids, const char **labels, int max) {
	assert(max > 0);
	ids[0] = "default";
	labels[0] = "Test font";
	return 1;
}

/* Last choice handed to the flash marker, so the test can see one was made. */
static int boot_choice = -1;
/* The bridge from a worker thread to the interface thread, as one entry: the
 * test runs the callback itself, when it says to, instead of on a timer. */
static void (*posted_cb)(void *);
static void *posted_user;
bool gui_post(void (*cb)(void *), void *user) {
	posted_cb = cb;
	posted_user = user;
	return true;
}
static void drain_post(void) {
	void (*cb)(void *) = posted_cb;
	void *user = posted_user;
	posted_cb = NULL;
	posted_user = NULL;
	if (cb) {
		cb(user);
	}
}

void bootlogo_set(int choice, bool dark) {
	(void)dark;
	boot_choice = choice;
}

/* ---- the Bootlogo folder, substituted -------------------------------------
 * The card is a list of names here: the page lists them, the copy is never
 * really made, and what is checked is the page and the choice around it.
 */
static const char *bootpic_names[4];
static int bootpic_count;
static int bootpic_installed = -1; /* index of the picture last installed */

void bootpic_set_root(const char *card_root) { (void)card_root; }
const char *bootpic_dir(void) { return "<card>/Bootlogo"; }
bool bootpic_present(void) { return bootpic_installed >= 0; }
int bootpic_list(char names[][BOOTPIC_NAME_MAX + 1], int max) {
	int n = bootpic_count < max ? bootpic_count : max;
	for (int i = 0; i < n; i++) {
		snprintf(names[i], BOOTPIC_NAME_MAX + 1, "%s", bootpic_names[i]);
	}
	return n;
}
bool bootpic_size(const char *name, int *width, int *height) {
	(void)name;
	*width = 640;
	*height = 480;
	return true;
}
bootpic_result_t bootpic_install(const char *name, int panel_w, int panel_h) {
	(void)panel_w;
	(void)panel_h;
	for (int i = 0; i < bootpic_count; i++) {
		if (strcmp(bootpic_names[i], name) == 0) {
			bootpic_installed = i;
			return BOOTPIC_OK;
		}
	}
	return BOOTPIC_NO_FILE;
}
/* What the home footer reads. Empty is "no track loaded"; the footer check
 * below fills it in to exercise the playing arrangement. */
static device_state_t strip_state;
void device_state_get(device_state_t *out) { *out = strip_state; }
bool gui_card_available(void) { return true; }
void gui_notify_no_card(void) { assert(!"unexpected missing card"); }
void audiobooks_open(void) { switch_screen(audiobooks_screen); }
void gui_notify_popup(const char *text) { (void)text; assert(!"unexpected popup"); }
void toast_error(const char *text) { (void)text; assert(!"unexpected error"); }
/* The busy card a pick puts up, and the success card that replaces it: this
 * test never asks for the failure one. */
static const char *toast_busy_text;
void toast_busy(const char *text) { toast_busy_text = text; }
void toast_busy_end(void) { toast_busy_text = NULL; }
void toast_success(const char *text) { toast_busy_text = NULL; (void)text; }
const char *bootpic_result_key(bootpic_result_t result) {
	(void)result;
	return "bootpic_unreadable";
}

/* ---- the wallpaper codecs, substituted ------------------------------------
 * The background picker's rows, threads and choice are what this test checks;
 * the JPEG/PNG decoders have their own tests and are not linked here. A decode
 * that finds nothing leaves the supplied art in place, the same as a picture
 * that has left the card. */
uint8_t *jpeg_scaled_decode(const uint8_t *data, size_t size, int min_box, int *out_w, int *out_h,
							int *src_w, int *src_h) {
	(void)data; (void)size; (void)min_box; (void)out_w; (void)out_h; (void)src_w; (void)src_h;
	return NULL;
}
uint8_t *png_scaled_decode(const uint8_t *data, size_t size, int min_box, int *out_w, int *out_h) {
	(void)data; (void)size; (void)min_box; (void)out_w; (void)out_h;
	return NULL;
}
/* jpeg_planes_decode is the real one from stb_image_impl.c, linked here. */
void topbar_set_battery_percent(bool shown) { (void)shown; }
void topbar_set_clock_position(int pos) { (void)pos; }
void switch_screen(lv_obj_t *screen) { lv_screen_load(screen); }
void switch_screen_cb(lv_event_t *e) { switch_screen(lv_event_get_user_data(e)); }
void ebookpage_open(void) { switch_screen(ebookpage_screen); }
void switcher_attach_back_gesture(lv_obj_t *obj) { (void)obj; }
void switcher_mark_fresh_start(lv_obj_t *obj) { (void)obj; }
bool switcher_back_drag_active(void) { return false; }
void player_sheet_attach_drag(lv_obj_t *obj, bool opening) { (void)obj; (void)opening; }
bool player_sheet_drag_active(void) { return false; }

/* The carousel's own hooks. The pages here never open it: what they are checked
 * for is that they leave the pull alone (see the tap guards in gridpage.c). */
void coverflow_attach_edge(lv_obj_t *obj, gui_config_t *cfg) { (void)obj; (void)cfg; }
bool coverflow_drag_active(void) { return false; }
bool coverflow_is_open(void) { return false; }

void player_refresh_now_playing(void) {}
// The podcast behind the playing file: nothing on this menu is a podcast
// episode, so the mini-player's line falls back to the artist tag as it does
// for a track, and the two lookups behind that answer nothing.
bool player_current_podcast_feed(long long *id_out, podcast_feed_t *feed_out) {
	(void)id_out; (void)feed_out;
	return false;
}
bool podcastcache_is_episode(const char *path) { (void)path; return false; }
bool podcastcache_tag(const char *path, const char *key, char *out, size_t size) {
	(void)path; (void)key;
	if (out && size) {
		out[0] = '\0';
	}
	return false;
}
void player_sheet_open(bool animated) { (void)animated; }
void medialist_open(const char *title, library_list_t kind, library_filter_t filter, const char *value) {
	(void)title; (void)kind; (void)filter; (void)value;
}
void medialist_open_years(void) {}
void medialist_open_most_played(void) {}
void playlistpage_open(void) {}
void search_open(void) {}
void libraryscan_choose_folders(void) {}
bool library_scan_running(void) { return false; }
int library_track_count(void) { return 42; }
bool library_track_names(const char *path, char *title, size_t title_len, char *artist, size_t artist_len) {
	(void)path; (void)title; (void)title_len; (void)artist; (void)artist_len;
	return false;
}
int playlist_count(void) { return 0; }
int playlist_current_index(void) { return -1; }
unsigned playlist_revision(void) { return 0; }
bool playlist_path_at(int index, char *out, size_t size) { (void)index; (void)out; (void)size; return false; }
bool audiobookdb_book_for_file(const char *path, char *book_out, size_t size) {
	(void)path; (void)book_out; (void)size;
	return false;
}
bool device_state_play_queue_index(int index) { (void)index; return false; }
void device_state_play_file(const char *path) { (void)path; }
bool musicsettings_playlists_first(void) { return false; }

// The page's own arrangement, as the real one now reads it: "Most played" is
// no longer among them (issue #494 -- it is Music > Stats' Top tracks card),
// and Favourites is now part of the same orderable list.
static music_tile_id_t test_active_tiles[MUSIC_TILE_COUNT] = {
	MUSIC_TILE_ALL_TRACKS, MUSIC_TILE_ALBUMS, MUSIC_TILE_ARTISTS,
	MUSIC_TILE_ALBUM_ARTISTS, MUSIC_TILE_GENRES, MUSIC_TILE_YEARS,
	MUSIC_TILE_PLAYLISTS, MUSIC_TILE_BROWSE, MUSIC_TILE_FAVOURITES,
};
static int test_active_tile_count = MUSIC_TILE_COUNT - 1;

int musicsettings_main_tiles(music_tile_id_t *out, int max) {
	int n = test_active_tile_count < max ? test_active_tile_count : max;
	if (out && n > 0) {
		memcpy(out, test_active_tiles, (size_t)n * sizeof(music_tile_id_t));
	}
	return n;
}

static lv_obj_t *child_of_type(lv_obj_t *obj, const lv_obj_class_t *type) {
	for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
		lv_obj_t *child = lv_obj_get_child(obj, i);
		if (lv_obj_check_type(child, type) && !lv_obj_is_floating(child)) {
			return child;
		}
	}
	assert(!"missing child");
	return NULL;
}

static bool test_icon_glyphs(void) { return true; }

static bool test_icon_palette(theme_semantic_t role, lv_color_t *out) {
	if (role != THEME_SEMANTIC_MUTED) return false;
	*out = lv_color_make(9, 8, 7);
	return true;
}

static void check_custom_home_settings(lv_obj_t *grid) {
	char root[] = "/tmp/sonix-home-theme-XXXXXX";
	assert(mkdtemp(root));
	char dir[256], path[512];
	snprintf(dir, sizeof(dir), "%s/Themes", root);
	snprintf(path, sizeof(path), "%s/custom.ini", dir);
	assert(mkdir(dir, 0700) == 0);
	FILE *f = fopen(path, "w");
	assert(f);
	fputs("[theme]\nscreen_bg = #010203\nsurface = #101112\nsurface_pressed = #202122\n"
		"panel = #303132\ncover_bg = #404142\ntext_primary = #f0f1f2\n"
		"text_secondary = #a0a1a2\naccent = #123456\n", f);
	assert(fclose(f) == 0);
	theme_set_card_root(root);
	theme_set_custom_tokyo_layout(true);
	theme_set_kind(THEME_KIND_CUSTOM);
	assert(theme_uses_function_glyphs());
	theme_set_original_layout(true);
	assert(theme_uses_function_glyphs());
	assert(!theme_uses_compact_layout());
	assert(theme_custom_tokyo_layout());
	theme_set_original_layout(false);
	assert(theme_uses_function_glyphs());
	assert(!lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	main_menu_set_hide_heading(true);
	assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 2)));
	main_menu_set_hide_heading(false);
	assert(!lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	for (int icons_only = 0; icons_only <= 1; icons_only++) {
		main_menu_set_icons_only(icons_only);
		lv_obj_t *icon = child_of_type(lv_obj_get_child(grid, 5), &lv_image_class);
		lv_color_t color = lv_obj_get_style_image_recolor(icon, 0);
		assert(color.red == 0x12 && color.green == 0x34 && color.blue == 0x56);
		assert(lv_obj_get_style_image_recolor_opa(icon, 0) == LV_OPA_COVER);
	}
	theme_set_custom_accent(lv_color_make(0x65, 0x43, 0x21));
	lv_obj_t *icon = child_of_type(lv_obj_get_child(grid, 5), &lv_image_class);
	lv_color_t color = lv_obj_get_style_image_recolor(icon, 0);
	assert(color.red == 0x65 && color.green == 0x43 && color.blue == 0x21);
	// An icon set's explicit palette retains precedence over the theme.
	theme_set_icon_sources(NULL, test_icon_palette);
	theme_repaint();
	color = lv_obj_get_style_image_recolor(icon, 0);
	assert(color.red == 9 && color.green == 8 && color.blue == 7);
	theme_set_icon_sources(NULL, NULL);
	theme_set_accent(0);
	theme_set_kind(THEME_KIND_TOKYO_NIGHT);
	color = lv_obj_get_style_image_recolor(icon, 0);
	assert(color.red == theme()->text_secondary.red && color.green == theme()->text_secondary.green &&
		color.blue == theme()->text_secondary.blue);
	theme_set_kind(THEME_KIND_DARK);
	theme_set_custom_tokyo_layout(false);
	theme_set_card_root(NULL);
	assert(unlink(path) == 0);
	assert(rmdir(dir) == 0);
	assert(rmdir(root) == 0);
}

static lv_obj_t *find_label(lv_obj_t *obj, const char *text) {
	if (lv_obj_check_type(obj, &lv_label_class) && strcmp(lv_label_get_text(obj), text) == 0) {
		return obj;
	}
	for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
		lv_obj_t *found = find_label(lv_obj_get_child(obj, i), text);
		if (found) {
			return found;
		}
	}
	return NULL;
}

/* The last label in the tree that says this, for a word a page uses twice:
 * "Custom" is both a theme on the Appearance page and, further down it, a boot
 * screen, and find_label() answers with the first. */
static lv_obj_t *find_label_last(lv_obj_t *obj, const char *text) {
	lv_obj_t *found = NULL;
	if (lv_obj_check_type(obj, &lv_label_class) && strcmp(lv_label_get_text(obj), text) == 0) {
		found = obj;
	}
	for (uint32_t i = 0; i < lv_obj_get_child_count(obj); i++) {
		lv_obj_t *deeper = find_label_last(lv_obj_get_child(obj, i), text);
		if (deeper) {
			found = deeper;
		}
	}
	return found;
}

/* Optional real-renderer diagnostics, kept out of Git. No display driver or
 * image library is needed; PPM can be opened by ordinary image tools. */
static void dump_menu_snapshot(int kind) {
	const char *prefix = getenv("SONIX_MENU_SNAPSHOTS");
	if (!prefix || !prefix[0]) {
		return;
	}
	lv_draw_buf_t *shot = lv_snapshot_take(main_menu_screen, LV_COLOR_FORMAT_RGB888);
	assert(shot);
	char path[512];
	snprintf(path, sizeof(path), "%s-%d-theme%d.ppm", prefix, bp_screen_w(), kind);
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

static lv_obj_t *menu_toggle;
static void set_icons_only(bool enabled) {
	lv_obj_set_state(menu_toggle, LV_STATE_CHECKED, enabled);
	lv_obj_send_event(menu_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(main_menu_icons_only() == enabled);
}

/* Layout-only tests missed the previous blur: the box was the right size,
 * but LVGL still enlarged a tiny antialiased toolbar bitmap inside it. Verify
 * the real software renderer preserves the new source's pixels one-for-one,
 * including its alpha edges and theme tint, in ARGB8888 and the panel's RGB565. */
/* Liquid Glass replaces the tinted mask with a pre-composited iOS app badge.
 * Verify the widget draws exactly that badge: one ARGB8888 picture at the
 * requested size, unscaled, with its squircle alpha edges and baked colours
 * preserved in both ARGB8888 and the panel's RGB565. */
static void check_glass_badge(lv_obj_t *icon, int tile, int size) {
	const lv_image_dsc_t *source = lv_image_get_src(icon);
	const lv_image_dsc_t *glyph = main_menu_icon_native(tile, true, size);
	assert(glyph);
	const lv_image_dsc_t *expected = NULL;
	for (int tone = THEME_SEMANTIC_BLUE; tone <= THEME_SEMANTIC_MUTED; tone++) {
		const lv_image_dsc_t *badge = glass_icon_badge_find(glyph, size, theme_semantic_color((theme_semantic_t)tone));
		if (badge && badge == source) {
			expected = badge;
			break;
		}
	}
	assert(expected && expected != glyph);
	assert(source->header.cf == LV_COLOR_FORMAT_ARGB8888);
	assert(source->header.w == size && source->header.h == size);
	assert(lv_image_get_scale_x(icon) == LV_SCALE_NONE);
	assert(lv_image_get_scale_y(icon) == LV_SCALE_NONE);
	assert(lv_image_get_rotation(icon) == 0);
	assert(lv_obj_get_style_image_recolor_opa(icon, 0) == LV_OPA_TRANSP);
	lv_draw_buf_t *rgba = lv_snapshot_take(icon, LV_COLOR_FORMAT_ARGB8888);
	lv_draw_buf_t *rgb565 = lv_snapshot_take(icon, LV_COLOR_FORMAT_RGB565);
	assert(rgba && rgb565);
	assert(rgba->header.w == size && rgba->header.h == size);
	int opaque_pixels = 0;
	for (int y = 0; y < size; y++) {
		const uint8_t *src = source->data + y * source->header.stride;
		const uint8_t *out = rgba->data + y * rgba->header.stride;
		const uint8_t *panel = rgb565->data + y * rgb565->header.stride;
		for (int x = 0; x < size; x++) {
			int alpha = src[x * 4 + 3];
			assert(abs(out[x * 4 + 3] - alpha) <= 3);
			if (alpha != 255) {
				continue;
			}
			opaque_pixels++;
			uint8_t b = src[x * 4], g = src[x * 4 + 1], r = src[x * 4 + 2];
			assert(out[x * 4] == b && out[x * 4 + 1] == g && out[x * 4 + 2] == r);
			uint16_t actual;
			memcpy(&actual, panel + x * 2, sizeof(actual));
			uint16_t expected565 = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
			assert(actual == expected565);
		}
	}
	assert(opaque_pixels > 0);
	lv_draw_buf_destroy(rgba);
	lv_draw_buf_destroy(rgb565);
}

static void check_native_icon(lv_obj_t *icon, int tile, int size) {
	// A missing exact size resolves to the nearest larger bucket, which LVGL
	// downscales; the widget never sees an upscaled source.
	const lv_image_dsc_t *expected = main_menu_icon_native(tile, theme_uses_function_glyphs(), size);
	assert(expected);
	if (theme_is_liquid_glass() && theme_uses_function_glyphs()) {
		check_glass_badge(icon, tile, size);
		return;
	}
	const lv_image_dsc_t *source = lv_image_get_src(icon);
	assert(source == expected);
	int max_side = source->header.w > source->header.h ? (int)source->header.w : (int)source->header.h;
	assert(max_side >= size); // never upscaled
	int32_t want_scale = max_side == size ? LV_SCALE_NONE
		: (int32_t)((int64_t)LV_SCALE_NONE * size / max_side);
	assert(lv_image_get_scale_x(icon) == want_scale);
	assert(lv_image_get_scale_y(icon) == want_scale);
	assert(lv_image_get_rotation(icon) == 0);
	bool mask = source->header.cf == LV_COLOR_FORMAT_A8;
	assert(mask == theme_uses_function_glyphs());
	bool native_size = max_side == size;
	// Snapshot pads a scaled image by LVGL's sampling border on every side;
	// the widget box stays exactly `size`.
	int ext = lv_obj_get_ext_draw_size(icon);
	lv_color_t tint = lv_obj_get_style_image_recolor(icon, 0);
	lv_draw_buf_t *rgba = lv_snapshot_take(icon, LV_COLOR_FORMAT_ARGB8888);
	lv_draw_buf_t *rgb565 = lv_snapshot_take(icon, LV_COLOR_FORMAT_RGB565);
	assert(rgba && rgb565);
	assert(rgba->header.w == size + 2 * ext && rgba->header.h == size + 2 * ext);
	assert(rgb565->header.w == size + 2 * ext && rgb565->header.h == size + 2 * ext);
	int opaque_pixels = 0;
	for (int y = 0; y < size; y++) {
		const uint8_t *src = native_size ? source->data + (size_t)y * source->header.stride : NULL;
		const uint8_t *out = rgba->data + (size_t)(y + ext) * rgba->header.stride + (size_t)ext * 4;
		const uint8_t *panel = rgb565->data + (size_t)(y + ext) * rgb565->header.stride + (size_t)ext * 2;
		for (int x = 0; x < size; x++) {
			if (native_size) {
				int alpha = mask ? src[x] : src[x * 4 + 3];
				/* LVGL treats near-transparent/opaque values as 0/255. Any
				 * interpolation, half-pixel shift or lost A8 mask fails this. */
				assert(abs(out[x * 4 + 3] - alpha) <= 3);
				if (alpha == 255) {
					uint8_t r = mask ? tint.red : src[x * 4 + 2];
					uint8_t g = mask ? tint.green : src[x * 4 + 1];
					uint8_t b = mask ? tint.blue : src[x * 4];
					assert(out[x * 4] == b && out[x * 4 + 1] == g && out[x * 4 + 2] == r);
					uint16_t actual;
					memcpy(&actual, panel + x * 2, sizeof(actual));
					uint16_t expected565 = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
					assert(actual == expected565);
				}
			}
			if (out[x * 4 + 3] == 255) {
				opaque_pixels++;
			}
		}
	}
	assert(opaque_pixels > 0);
	lv_draw_buf_destroy(rgba);
	lv_draw_buf_destroy(rgb565);
}

static void check_native_assets(void) {
	// Every valid request resolves to exact-size art when a bucket exists,
	// otherwise to the nearest larger one -- never an upscale.
	for (int tile = 0; tile < 6; tile++) {
		for (int size = 1; size <= 173; size++) {
			const lv_image_dsc_t *glyph = main_menu_icon_native(tile, true, size);
			const lv_image_dsc_t *color = main_menu_icon_native(tile, false, size);
			int want_glyph = size <= 47 ? size : size <= 138 ? 138 : 173;
			int want_color = size <= 74 ? 74 : 173;
			assert(glyph != NULL && glyph->header.w == want_glyph && glyph->header.h == want_glyph);
			assert(color != NULL && color->header.w == want_color && color->header.h == want_color);
			const lv_image_dsc_t *sources[] = {glyph, color};
			for (size_t i = 0; i < 2; i++) {
				const lv_image_dsc_t *src = sources[i];
				assert(src->header.magic == LV_IMAGE_HEADER_MAGIC);
				assert(src->header.cf == (i == 0 ? LV_COLOR_FORMAT_A8 : LV_COLOR_FORMAT_ARGB8888));
				assert(src->header.stride % 4 == 0);
				assert(src->data_size == src->header.stride * src->header.h);
			}
		}
	}
	assert(!main_menu_icon_native(-1, true, 47));
	assert(!main_menu_icon_native(6, false, 74));
	assert(!main_menu_icon_native(0, true, -1));
	assert(!main_menu_icon_native(0, true, 0));
	// Past the largest art the lookup serves the largest bucket (a negligible
	// upscale), never the tiny toolbar glyphs.
	assert(main_menu_icon_native(0, false, 174) != NULL);
	assert(main_menu_icon_native(0, true, 174) != NULL);
}

static void check_grid(lv_obj_t *grid, bool icons_only) {
	lv_obj_update_layout(grid);
	for (uint32_t i = 0; i < lv_obj_get_child_count(grid); i++) {
		lv_obj_t *tile = lv_obj_get_child(grid, i);
		lv_obj_t *label = child_of_type(tile, &lv_label_class);
		assert(lv_obj_is_hidden(label) == icons_only);
		assert(lv_label_get_text(label)[0]);
		if (lv_obj_get_parent(grid) == main_menu_screen) {
			/* Icon-only tiles must stay sharp: no visible halo, even if it
			 * already exists from the labeled layout or a previous theme. */
			int visible_halos = 0;
			for (uint32_t j = 0; j < lv_obj_get_child_count(tile); j++) {
				lv_obj_t *child = lv_obj_get_child(tile, j);
				if (lv_obj_is_floating(child) && !lv_obj_is_hidden(child)) {
					visible_halos++;
				}
			}
			bool glow_expected = !icons_only && bp_is_tempotec_v1() && theme_uses_compact_layout() &&
								 !theme_is_liquid_glass() && (i % 2 == 0);
			assert(visible_halos == (glow_expected ? 1 : 0));
		}
		if (!icons_only) {
			continue;
		}
		lv_obj_t *icon = child_of_type(tile, &lv_image_class);
		int long_side = LV_MAX(lv_obj_get_width(icon), lv_obj_get_height(icon));
		int default_size = theme_uses_compact_layout() ? bp_pick(22, 46) : bp_pick(46, 128);
		assert(long_side > default_size);
		/* Preserve OLED's earlier reduction, then shrink every theme's
		 * current icon-only size by 5%, rounded to the nearest pixel. */
		int available = LV_MAX(1, LV_MIN(lv_obj_get_width(tile), lv_obj_get_height(tile)) - bp_pick(12, 24));
		int previous_size = theme_is_oled() && theme_uses_compact_layout() ? LV_MAX(1, available * 80 / 100) : available;
		int expected_size = LV_MAX(1, (previous_size * 95 + 50) / 100);
		assert(long_side == expected_size);
		check_native_icon(icon, (int)i, expected_size);
		lv_area_t t, image;
		lv_obj_get_coords(tile, &t);
		lv_obj_get_coords(icon, &image);
		assert(abs((t.x1 + t.x2) - (image.x1 + image.x2)) <= 2);
		assert(abs((t.y1 + t.y2) - (image.y1 + image.y2)) <= 2);
		assert(image.x1 >= t.x1 && image.x2 <= t.x2);
		assert(image.y1 >= t.y1 && image.y2 <= t.y2);
	}
}

typedef struct {
	int tile_w, tile_h, icon_w, icon_h, icon_x, icon_y;
	uint32_t scale;
	const void *source;
} tile_metrics_t;
static tile_metrics_t tile_metrics(lv_obj_t *tile) {
	lv_obj_update_layout(tile);
	lv_obj_t *icon = child_of_type(tile, &lv_image_class);
	return (tile_metrics_t){lv_obj_get_width(tile), lv_obj_get_height(tile),
		lv_obj_get_width(icon), lv_obj_get_height(icon), lv_obj_get_x(icon), lv_obj_get_y(icon),
		lv_image_get_scale(icon), lv_image_get_src(icon)};
}
static void check_metrics(lv_obj_t *tile, tile_metrics_t expected) {
	tile_metrics_t now = tile_metrics(tile);
	assert(now.tile_w == expected.tile_w && now.tile_h == expected.tile_h);
	assert(now.icon_w == expected.icon_w && now.icon_h == expected.icon_h);
	assert(now.icon_x == expected.icon_x && now.icon_y == expected.icon_y);
	assert(now.scale == expected.scale && now.source == expected.source);
}

/* The home footer draws the note/play glyph, then one line or two. With no
 * track loaded there is only the placeholder line, and it must sit level with
 * the glyph beside it, not half a line above it because the empty artist line
 * still reserved its space. A loaded track keeps title over artist. */
static void check_strip_text_lines(lv_obj_t *strip, int expected_lines, const char *first_line) {
	lv_obj_t *icon = NULL, *copy = NULL;
	for (uint32_t i = 0; i < lv_obj_get_child_count(strip); i++) {
		lv_obj_t *child = lv_obj_get_child(strip, i);
		if (lv_obj_is_hidden(child)) {
			continue; // the halo
		}
		if (lv_obj_check_type(child, &lv_image_class)) {
			icon = child;
		} else if (lv_obj_get_child_count(child) == 2 &&
				   lv_obj_check_type(lv_obj_get_child(child, 0), &lv_label_class)) {
			copy = child;
		}
	}
	assert(icon && copy);
	lv_label_t *title = (lv_label_t *)lv_obj_get_child(copy, 0);
	lv_obj_t *subtitle = lv_obj_get_child(copy, 1);
	assert(strcmp(lv_label_get_text((lv_obj_t *)title), first_line) == 0);
	lv_obj_update_layout(strip);

	int line_height = (int)lv_font_get_line_height(lv_obj_get_style_text_font((lv_obj_t *)title, 0));
	assert(lv_obj_get_height(copy) == line_height * expected_lines);
	if (expected_lines == 1) {
		/* The second line is out of the layout, and the surviving line is
		 * centred on the glyph rather than stacked from the top. */
		assert(lv_obj_is_hidden(subtitle));
		lv_area_t icon_area, title_area, copy_area;
		lv_obj_get_coords(icon, &icon_area);
		lv_obj_get_coords((lv_obj_t *)title, &title_area);
		lv_obj_get_coords(copy, &copy_area);
		assert(abs((title_area.y1 + title_area.y2) - (icon_area.y1 + icon_area.y2)) <= line_height / 2);
		assert(abs((copy_area.y1 + copy_area.y2) - (icon_area.y1 + icon_area.y2)) <= line_height / 2);
	} else {
		assert(!lv_obj_is_hidden(subtitle));
		lv_area_t title_area, subtitle_area;
		lv_obj_get_coords((lv_obj_t *)title, &title_area);
		lv_obj_get_coords(subtitle, &subtitle_area);
		assert(subtitle_area.y1 >= title_area.y2); // stacked, artist under title
	}
}

int main(int argc, char **argv) {
	assert(argc == 2 || argc == 3);
	bool saved_icons_only = argc == 3;
	char dir[] = "/tmp/sonix-menu-test-XXXXXX";
	assert(mkdtemp(dir));
	char config[256];
	snprintf(config, sizeof(config), "%s/device_config.ini", dir);
	config_init(config);
	volumestep_init();
	assert(volumestep_get() == 1);
	assert(!main_menu_icons_only()); // no key: preserve the existing menu
	assert(!main_menu_hide_heading());
	if (saved_icons_only) {
		config_set_bool("ui", "main_menu_icons_only", true);
		assert(config_save());
		assert(config_init(config));
	}
	config_set("ui", "language", "English");
	lang_init(argv[1]);
	assert(strcmp(tr("appearance_main_menu_icons_only"), "Main menu icons only") == 0);
	init_fonts();
	lv_init();
	check_native_assets();
	gui_config_t cfg = {bp_screen_w(), bp_screen_h(), bp_padding(), bp_status_bar_h(), "/tmp"};
	lv_display_create(cfg.screen_width, cfg.screen_height);
	theme_init();
	check_custom_theme();
	// As gui_init does on a device that is already set up: every module on.
	addons_seed(false);
	music_screen = lv_obj_create(NULL);
	streaming_screen = lv_obj_create(NULL);
	wireless_screen = lv_obj_create(NULL);
	audiobooks_screen = lv_obj_create(NULL);
	ebookpage_screen = lv_obj_create(NULL);
	browser_screen = lv_obj_create(NULL);
	morepage_screen = lv_obj_create(NULL);
	settings_screen = lv_obj_create(NULL);
	volumesteprow_build(settings_screen);
	lv_obj_t *step_label = find_label(settings_screen, tr("settings_volume_button_step"));
	assert(step_label);
	lv_obj_t *step_row = lv_obj_get_sibling(step_label, 1);
	assert(step_row && lv_obj_get_child_count(step_row) == 3);
	for (int i = 0; i < 3; i++) {
		int steps[] = {1, 5, 10};
		lv_obj_send_event(lv_obj_get_child(step_row, i), LV_EVENT_CLICKED, NULL);
		assert(volumestep_get() == steps[i]);
		assert(volumestep_delta(true) == steps[i] && volumestep_delta(false) == -steps[i]);
		assert(config_get_int("other", "volume_button_step", 0) == steps[i]);
	}
	assert(config_init(config));
	volumestep_init();
	assert(volumestep_get() == 10);
	lv_obj_send_event(lv_obj_get_child(step_row, 0), LV_EVENT_CLICKED, NULL);
	player_screen = lv_obj_create(NULL);
	main_menu_screen = lv_obj_create(NULL);
	main_menu_init(&cfg);
	lv_screen_load(main_menu_screen);
	lv_obj_t *grid = lv_obj_get_child(main_menu_screen, 0);
	check_grid(grid, saved_icons_only);
	check_custom_home_settings(grid);
	main_menu_set_icons_only(saved_icons_only);

	/* The compact home footer (Tokyo Night / Amber / OLED only): the placeholder
	 * line must be centred on the glyph beside it, and a playing track must keep
	 * its title-over-artist pair. */
	lv_obj_t *strip = lv_obj_get_child(main_menu_screen, 3);
	for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
		theme_set_kind((theme_kind_t)kind);
		lv_obj_update_layout(main_menu_screen);
		if (lv_obj_is_hidden(strip)) {
			continue; // Dark and Light have no footer
		}
		memset(&strip_state, 0, sizeof(strip_state));
		lv_obj_send_event(main_menu_screen, LV_EVENT_SCREEN_LOADED, NULL);
		check_strip_text_lines(strip, 1, tr("player_no_track_loaded"));

		snprintf(strip_state.current_file, sizeof(strip_state.current_file), "/music/a.flac");
		snprintf(strip_state.metadata.title, sizeof(strip_state.metadata.title), "Good Light");
		snprintf(strip_state.metadata.artist, sizeof(strip_state.metadata.artist), "Children of Zeus");
		strip_state.status = AUDIO_STATUS_PLAYING;
		lv_obj_send_event(main_menu_screen, LV_EVENT_SCREEN_LOADED, NULL);
		check_strip_text_lines(strip, 2, "Good Light");
		assert(strcmp(lv_label_get_text(lv_obj_get_child(lv_obj_get_child(strip, 2), 1)),
					  "Children of Zeus") == 0);

		/* Dropping back to nothing must restore the centred placeholder, and a
		 * later text-size change must not leave it stacked again. */
		memset(&strip_state, 0, sizeof(strip_state));
		lv_obj_send_event(main_menu_screen, LV_EVENT_SCREEN_LOADED, NULL);
		check_strip_text_lines(strip, 1, tr("player_no_track_loaded"));
		fonts_set_text_size(FONTS_TEXT_LARGE);
		check_strip_text_lines(strip, 1, tr("player_no_track_loaded"));
		fonts_set_text_size(FONTS_TEXT_NORMAL);
		check_strip_text_lines(strip, 1, tr("player_no_track_loaded"));
	}
	theme_set_kind(THEME_KIND_DARK);

	bootpicpage_screen = lv_obj_create(NULL); // the page the boot screen's Custom pill opens
	bootpicpage_init(&cfg);
	glassbg_init();
	glassbgpage_screen = lv_obj_create(NULL); // the page the glass Background row opens
	glassbgpage_init(&cfg);
	iconsetpage_screen = lv_obj_create(NULL);
	themefilepage_screen = lv_obj_create(NULL);
	iconsetpage_init(&cfg);
	themefilepage_init(&cfg);
	appearance_screen = lv_obj_create(NULL); // after the page: its row points at it
	appearance_init(&cfg);
	assert(find_label(appearance_screen, tr("appearance_font_download")));
	assert(find_label(appearance_screen, tr("appearance_font_download_note")));
	lv_obj_t *toggle_label = find_label(appearance_screen, tr("appearance_main_menu_icons_only"));
	assert(toggle_label);
	menu_toggle = child_of_type(lv_obj_get_parent(toggle_label), &lv_switch_class);
	assert(lv_obj_has_state(menu_toggle, LV_STATE_CHECKED) == saved_icons_only);

	/* The background picture and its dim belong to Liquid Glass alone: the
	 * rows are there under glass and hidden on every other theme, and the
	 * picker page lists the Default choice even with no card folder. */
	lv_obj_t *glass_bg_label = find_label(appearance_screen, tr("appearance_glass_background"));
	assert(glass_bg_label);
	lv_obj_t *glass_bg_row = lv_obj_get_parent(glass_bg_label);
	lv_obj_t *glass_dim_label = find_label(appearance_screen, tr("appearance_glass_dim"));
	assert(glass_dim_label);
	lv_obj_t *glass_dim_row = lv_obj_get_parent(glass_dim_label);
	theme_set_kind(THEME_KIND_LIQUID_GLASS);
	assert(!lv_obj_is_hidden(glass_bg_row) && !lv_obj_is_hidden(glass_dim_row));
	assert(glassbg_dim_percent() == GLASSBG_DIM_DEFAULT);
	theme_set_kind(THEME_KIND_DARK);
	assert(lv_obj_is_hidden(glass_bg_row) && lv_obj_is_hidden(glass_dim_row));
	assert(find_label(glassbgpage_screen, tr("glassbg_default")));

	assert(!main_menu_books());
	assert(find_label(lv_obj_get_child(grid, 3), tr("audiobooks")));
	// Which edge each sheet is pulled from is a choice, and the old arrangement is
	// the default: nothing moves under anyone's thumb because of an update.
	assert(!gestures_stock());
	lv_obj_t *gesture_label = find_label(appearance_screen, tr("appearance_stock_gestures"));
	assert(gesture_label);
	lv_obj_t *gesture_toggle = child_of_type(lv_obj_get_parent(gesture_label), &lv_switch_class);
	assert(gesture_toggle && !lv_obj_has_state(gesture_toggle, LV_STATE_CHECKED));

	assert(gestures_swipe_up_home());
	lv_obj_t *swipe_home_label = find_label(appearance_screen, tr("appearance_swipe_up_home"));
	assert(swipe_home_label);
	lv_obj_t *swipe_home_toggle = child_of_type(lv_obj_get_parent(swipe_home_label), &lv_switch_class);
	assert(swipe_home_toggle && lv_obj_has_state(swipe_home_toggle, LV_STATE_CHECKED));
	lv_obj_set_state(swipe_home_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(swipe_home_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(!gestures_swipe_up_home());
	assert(!config_get_bool("ui", "swipe_up_home", true));
	lv_obj_set_state(swipe_home_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(swipe_home_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(gestures_swipe_up_home());
	assert(config_get_bool("ui", "swipe_up_home", false));

	lv_obj_t *books_label = find_label(appearance_screen, tr("appearance_home_books"));
	assert(books_label);
	lv_obj_t *books_toggle = child_of_type(lv_obj_get_parent(books_label), &lv_switch_class);
	assert(!lv_obj_has_state(books_toggle, LV_STATE_CHECKED));
	lv_obj_set_state(books_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(books_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(main_menu_books());
	assert(find_label(lv_obj_get_child(grid, 3), tr("books")));
	assert(config_get_bool("ui", "home_books", false));
	lv_obj_set_state(books_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(books_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(!main_menu_books());
	assert(find_label(lv_obj_get_child(grid, 3), tr("audiobooks")));

	assert(!main_menu_browse());
	assert(find_label(lv_obj_get_child(grid, 0), tr("music")));
	lv_obj_t *browse_label = find_label(appearance_screen, tr("appearance_home_browse"));
	assert(browse_label);
	lv_obj_t *browse_toggle = child_of_type(lv_obj_get_parent(browse_label), &lv_switch_class);
	assert(!lv_obj_has_state(browse_toggle, LV_STATE_CHECKED));
	lv_obj_set_state(browse_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(browse_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(main_menu_browse());
	assert(find_label(lv_obj_get_child(grid, 0), tr("music_browse")));
	lv_obj_send_event(lv_obj_get_child(grid, 0), LV_EVENT_CLICKED, NULL);
	assert(lv_screen_active() == browser_screen);
	lv_screen_load(main_menu_screen);
	lv_obj_set_state(browse_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(browse_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(!main_menu_browse());
	assert(find_label(lv_obj_get_child(grid, 0), tr("music")));

	assert(bp_screen_corner_radius() == (bp_is_tempotec_v1() ? 16 : 28));
	assert(!corners_enabled());
	lv_obj_t *corners_label = find_label(appearance_screen, tr("appearance_rounded_corners"));
	assert(corners_label);
	lv_obj_t *corners_card = lv_obj_get_parent(corners_label);
	lv_obj_t *corners_toggle = child_of_type(corners_card, &lv_switch_class);
	lv_obj_t *corners_slider = child_of_type(corners_card, &lv_slider_class);
	assert(!lv_obj_has_state(corners_toggle, LV_STATE_CHECKED));
	/* Off, there is nothing to size: the card is an ordinary toggle row. */
	assert(lv_obj_is_hidden(corners_slider));
	lv_obj_set_state(corners_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(corners_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(corners_enabled());
	assert(config_get_int("ui", "rounded_corners", 0) == 1);

	/* On, the slider opens, standing at the arc that was always there. */
	assert(!lv_obj_is_hidden(corners_slider));
	assert(corners_radius() == bp_screen_corner_radius());
	assert(lv_slider_get_value(corners_slider) == (corners_radius() - CORNERS_RADIUS_MIN) / CORNERS_RADIUS_STEP);
	char corners_value[16];
	snprintf(corners_value, sizeof(corners_value), "%d px", bp_screen_corner_radius());
	assert(find_label(corners_card, corners_value));

	/* Every stop: the arc follows the slider, the number beside it says so,
	 * and the choice is written down -- without ever switching them off. */
	for (int radius = CORNERS_RADIUS_MIN; radius <= CORNERS_RADIUS_MAX; radius += CORNERS_RADIUS_STEP) {
		lv_slider_set_value(corners_slider, (radius - CORNERS_RADIUS_MIN) / CORNERS_RADIUS_STEP, LV_ANIM_OFF);
		lv_obj_send_event(corners_slider, LV_EVENT_VALUE_CHANGED, NULL);
		assert(corners_radius() == radius);
		assert(config_get_int("ui", "corner_radius", -1) == radius);
		snprintf(corners_value, sizeof(corners_value), "%d px", radius);
		assert(find_label(corners_card, corners_value));
		assert(corners_enabled());
	}

	/* Off puts the slider away but keeps the arc: back on, they come back as
	 * they were left rather than as 16 again. */
	lv_slider_set_value(corners_slider, 3, LV_ANIM_OFF);
	lv_obj_send_event(corners_slider, LV_EVENT_VALUE_CHANGED, NULL);
	assert(corners_radius() == CORNERS_RADIUS_MIN + 3 * CORNERS_RADIUS_STEP);
	lv_obj_set_state(corners_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(corners_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(!corners_enabled());
	assert(config_get_int("ui", "rounded_corners", 0) == 0);
	assert(lv_obj_is_hidden(corners_slider));
	assert(corners_radius() == CORNERS_RADIUS_MIN + 3 * CORNERS_RADIUS_STEP);
	lv_obj_set_state(corners_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(corners_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(corners_enabled() && !lv_obj_is_hidden(corners_slider));
	assert(corners_radius() == CORNERS_RADIUS_MIN + 3 * CORNERS_RADIUS_STEP);

	/* Leave them as the rest of the test found them: 16 px, off. */
	lv_slider_set_value(corners_slider, (bp_screen_corner_radius() - CORNERS_RADIUS_MIN) / CORNERS_RADIUS_STEP, LV_ANIM_OFF);
	lv_obj_send_event(corners_slider, LV_EVENT_VALUE_CHANGED, NULL);
	assert(corners_radius() == bp_screen_corner_radius());
	lv_obj_set_state(corners_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(corners_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(!corners_enabled());
	assert(config_get_int("ui", "rounded_corners", 0) == 0);

	/* ---- the boot screen, and the page its Custom pill opens ---------------- */

	/* Custom with no picture behind it is a request to go and pick one, not a
	 * choice: the page opens instead of the marker being written. */
	lv_obj_t *custom_pill = find_label_last(appearance_screen, tr("appearance_boot_custom"));
	assert(custom_pill);
	lv_obj_send_event(lv_obj_get_parent(custom_pill), LV_EVENT_CLICKED, NULL);
	assert(lv_screen_active() == bootpicpage_screen);
	assert(boot_choice != BOOTLOGO_CUSTOM);
	lv_screen_load(main_menu_screen);

	/* An empty folder: the page says so, and lists nothing. */
	bootpic_count = 0;
	lv_obj_send_event(bootpicpage_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(bootpicpage_screen);
	assert(!find_label(bootpicpage_screen, "a.jpg"));

	/* Two pictures on the card, read again on the way in. */
	bootpic_names[0] = "a.jpg";
	bootpic_names[1] = "b.png";
	bootpic_count = 2;
	lv_obj_send_event(bootpicpage_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(bootpicpage_screen);
	lv_obj_t *a_label = find_label(bootpicpage_screen, "a.jpg");
	assert(a_label);
	assert(find_label(bootpicpage_screen, "b.png"));
	assert(find_label(bootpicpage_screen, "640 x 480")); /* its size, under the name */

	/* Picking one makes the copy on a thread of its own, and the boot screen
	 * follows it once the copy is there. */
	lv_obj_send_event(lv_obj_get_parent(a_label), LV_EVENT_CLICKED, NULL);
	assert(toast_busy_text); /* the page is not silent while the copy is made */
	for (int i = 0; i < 200 && bootpic_installed < 0; i++) {
		usleep(10 * 1000);
	}
	assert(bootpic_installed == 0);
	drain_post(); /* the result, as the interface thread would take it */
	assert(!toast_busy_text); /* and the busy card is put away when it lands */
	assert(strcmp(theme_boot_screen_custom(), "a.jpg") == 0);
	assert(theme_boot_screen() == BOOTLOGO_CUSTOM);
	assert(boot_choice == BOOTLOGO_CUSTOM);

	/* And the Appearance page says which one, on the way back in. */
	lv_obj_send_event(appearance_screen, LV_EVENT_SCREEN_LOADED, NULL);
	assert(find_label(appearance_screen, "a.jpg"));
	assert(strcmp(tr("appearance_boot_picture"), "Custom bootlogo") == 0);
	lv_obj_t *boot_light_note = find_label(appearance_screen, tr("appearance_boot_brightness_note"));
	lv_obj_t *boot_picture_label = find_label(appearance_screen, tr("appearance_boot_picture"));
	lv_obj_t *clock_label = find_label(appearance_screen, tr("appearance_clock_position"));
	assert(boot_light_note && boot_picture_label && clock_label);
	assert(lv_obj_get_sibling(boot_light_note, 1) == lv_obj_get_parent(boot_picture_label));
	assert(lv_obj_get_sibling(lv_obj_get_parent(boot_picture_label), 1) == lv_obj_get_parent(clock_label));

	/* Custom is only an answer while the copy is there. */
	assert(theme_boot_screen() == BOOTLOGO_CUSTOM);
	bootpic_installed = -1;
	assert(theme_boot_screen() == BOOTLOGO_RETROSPACE);

	assert(icon_year.header.w == 32 && icon_year.header.h == 32 && icon_year.header.stride == 128);
	assert(icon_most_played.header.w == 32 && icon_most_played.header.h == 32 && icon_most_played.header.stride == 128);
	assert(icon_menu_year.header.w == 112 && icon_menu_year.header.h == 112 && icon_menu_year.header.stride == 448);
	assert(icon_menu_most_played.header.w == 112 && icon_menu_most_played.header.h == 112 && icon_menu_most_played.header.stride == 448);

	lv_obj_t *val_label = NULL;
	lv_obj_t *test_slider = NULL;
	lv_obj_t *slider_card = settingsrow_slider(settings_screen, "settings_screen_off", 5, &val_label, &test_slider, NULL);
	lv_obj_set_width(slider_card, cfg.screen_width - cfg.padding * 2);
	lv_obj_update_layout(settings_screen);
	lv_area_t card_area, slider_area;
	lv_obj_get_coords(slider_card, &card_area);
	lv_obj_get_coords(test_slider, &slider_area);
	int32_t knob_overhang = lv_obj_get_height(test_slider) / 2 + lv_obj_get_style_pad_right(test_slider, LV_PART_KNOB) + 2;
	assert(slider_area.x1 - knob_overhang >= card_area.x1 + 1);
	assert(slider_area.x2 + knob_overhang <= card_area.x2 - 1);

	musicsettings_screen = lv_obj_create(NULL);
	music_init(&cfg);
	lv_obj_t *music_tile_grid = lv_obj_get_child(music_screen, 0);
	assert(lv_obj_get_child_count(music_tile_grid) == (uint32_t)test_active_tile_count);
	assert(find_label(music_tile_grid, tr("music_years")));
	assert(find_label(music_tile_grid, tr("favourites")));
	/* "Most played" is not a tile any more: what it showed is Music > Stats'
	   Top tracks card (issue #494), and the page has one tile the fewer. */
	assert(!find_label(music_tile_grid, tr("music_most_played")));
	if (bp_is_tempotec_v1()) {
		lv_obj_t *tokyo_panel = lv_obj_get_child(music_screen, lv_obj_get_child_count(music_screen) - 1);
		assert(find_label(tokyo_panel, tr("music_years")));
		assert(find_label(tokyo_panel, tr("favourites")));
		assert(!find_label(tokyo_panel, tr("music_most_played")));
	}

	/* Rearrange and disable Years; verify both tile_grid and tokyo_music_panel update. */
	test_active_tiles[0] = MUSIC_TILE_PLAYLISTS;
	test_active_tiles[1] = MUSIC_TILE_ALBUMS;
	test_active_tiles[2] = MUSIC_TILE_ARTISTS;
	test_active_tiles[3] = MUSIC_TILE_ALL_TRACKS;
	test_active_tiles[4] = MUSIC_TILE_GENRES;
	test_active_tile_count = 5;
	music_refresh_layout();
	assert(lv_obj_get_child_count(music_tile_grid) == 5);
	assert(find_label(lv_obj_get_child(music_tile_grid, 0), tr("playlists")));
	assert(!find_label(music_tile_grid, tr("music_years")));
	assert(!find_label(music_tile_grid, tr("music_most_played")));
	if (bp_is_tempotec_v1()) {
		lv_obj_t *tokyo_panel = lv_obj_get_child(music_screen, lv_obj_get_child_count(music_screen) - 1);
		lv_obj_t *browse_card = lv_obj_get_child(tokyo_panel, 0);
		lv_obj_t *browse_grid = lv_obj_get_child(browse_card, 1);
		assert(find_label(lv_obj_get_child(browse_grid, 0), tr("playlists")));
		assert(!find_label(tokyo_panel, tr("music_years")));
		assert(!find_label(tokyo_panel, tr("music_most_played")));
		assert(!find_label(tokyo_panel, tr("music_album_artist")));
	}

	const grid_entry_t entries[] = {
		{"music_all_tracks", &icon_menu_music, &music_screen, NULL},
		{"albums", &icon_album, &music_screen, NULL},
		{"music_years", &icon_menu_year, &music_screen, NULL},
		{"music_most_played", &icon_menu_most_played, &music_screen, NULL},
		{"playlists", &icon_menu_playlist, &music_screen, NULL},
	};
	lv_obj_t *section_grid = gridpage_build(streaming_screen, &cfg, entries, 5, 2, 3, true);
	gridpage_set_tile_label_hidden(NULL, 0, true);
	gridpage_set_tile_label_hidden(section_grid, -1, true);
	gridpage_set_tile_label_hidden(section_grid, 99, true);

	/* The global original-layout switch reflows the home and section grids
	 * immediately for every built-in palette, without changing that palette. */
	lv_obj_t *original_label = find_label(appearance_screen, tr("appearance_original_layout"));
	assert(original_label);
	lv_obj_t *original_toggle = child_of_type(lv_obj_get_parent(original_label), &lv_switch_class);
	assert(!theme_original_layout());
	set_icons_only(false);
	theme_set_kind(THEME_KIND_DARK);
	lv_obj_update_layout(main_menu_screen);
	lv_obj_update_layout(streaming_screen);
	tile_metrics_t classic_home = tile_metrics(lv_obj_get_child(grid, 0));
	tile_metrics_t classic_section = tile_metrics(lv_obj_get_child(section_grid, 2));
	lv_obj_set_state(original_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(original_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(theme_original_layout() && config_get_bool("ui", "original_layout", false));
	assert(config_init(config));
	assert(theme_original_layout());
	theme_set_icon_sources(test_icon_glyphs, NULL);
	assert(theme_uses_function_glyphs());
	assert(!theme_uses_compact_layout());
	theme_set_icon_sources(NULL, NULL);
	for (int kind = THEME_KIND_DARK; kind < THEME_KIND_CUSTOM; kind++) {
		theme_set_kind((theme_kind_t)kind);
		assert(theme_get_kind() == (theme_kind_t)kind);
		assert(!theme_uses_compact_layout());
		assert(theme_uses_function_glyphs() == (kind >= THEME_KIND_TOKYO_NIGHT));
		assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
		assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 3)));
		lv_obj_update_layout(main_menu_screen);
		lv_obj_update_layout(streaming_screen);
		tile_metrics_t home = tile_metrics(lv_obj_get_child(grid, 0));
		tile_metrics_t section = tile_metrics(lv_obj_get_child(section_grid, 2));
		assert(home.tile_w == classic_home.tile_w && home.tile_h == classic_home.tile_h);
		assert(home.icon_w == classic_home.icon_w && home.icon_h == classic_home.icon_h);
		assert(section.tile_w == classic_section.tile_w && section.tile_h == classic_section.tile_h);
		assert(section.icon_w == classic_section.icon_w && section.icon_h == classic_section.icon_h);
		if (kind == THEME_KIND_TOKYO_NIGHT || kind == THEME_KIND_AMBER_ON_BLACK || kind == THEME_KIND_OLED) {
			assert(home.source == &icon_music2);
			assert(section.source == &icon_year);
		} else if (kind == THEME_KIND_LIQUID_GLASS) {
			assert(home.source == glass_icon_badge(&icon_music2, 46, theme_semantic_color(THEME_SEMANTIC_CYAN)));
		} else {
			assert(home.source == classic_home.source && section.source == classic_section.source);
		}
		set_icons_only(true);
		check_grid(grid, true);
		set_icons_only(false);
	}
	// A real SD set must retain its own descriptor and colours in the classic
	// layout, including icons-only and Liquid Glass's otherwise baked badges.
	char iconroot[] = "/tmp/sonix-home-icons-XXXXXX";
	assert(mkdtemp(iconroot));
	char icons_dir[256], set_path[512];
	snprintf(icons_dir, sizeof(icons_dir), "%s/Icons", iconroot);
	snprintf(set_path, sizeof(set_path), "%s/gruvbox", icons_dir);
	assert(mkdir(icons_dir, 0700) == 0);
	char *example = realpath("../examples/icon-sets/gruvbox", NULL);
	assert(example && symlink(example, set_path) == 0);
	free(example);
	iconset_set_card_root(iconroot);
	iconset_init();
	const void *built_in_music = icon_music2.data;
	assert(iconset_select("gruvbox"));
	assert(icon_music2.data != built_in_music && theme_icon_has_art(&icon_music2));
	for (int kind = THEME_KIND_DARK; kind < THEME_KIND_CUSTOM; kind++) {
		theme_set_kind((theme_kind_t)kind);
		assert(theme_uses_function_glyphs() && !theme_uses_compact_layout());
		lv_obj_t *section_icon = child_of_type(lv_obj_get_child(section_grid, 2), &lv_image_class);
		assert(theme_icon_has_art(&icon_year));
		assert(lv_image_get_src(section_icon) == &icon_year);
		assert(lv_obj_get_style_image_recolor_opa(section_icon, 0) == LV_OPA_TRANSP);
		for (int only = 0; only <= 1; only++) {
			set_icons_only(only);
			lv_obj_t *icon = child_of_type(lv_obj_get_child(grid, 0), &lv_image_class);
			assert(lv_image_get_src(icon) == &icon_music2);
			assert(lv_obj_get_style_image_recolor_opa(icon, 0) == LV_OPA_TRANSP);
		}
	}
	set_icons_only(false);
	lv_obj_set_state(original_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(original_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(theme_uses_compact_layout());
	assert(lv_image_get_src(child_of_type(lv_obj_get_child(grid, 0), &lv_image_class)) == &icon_music2);
	lv_obj_set_state(original_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(original_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(!theme_uses_compact_layout());
	assert(iconset_select(""));
	theme_set_icon_sources(NULL, NULL);
	theme_set_icon_art_source(NULL);
	iconset_set_card_root(NULL);
	assert(unlink(set_path) == 0 && rmdir(icons_dir) == 0 && rmdir(iconroot) == 0);
	lv_obj_set_state(original_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(original_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(!theme_original_layout() && !config_get_bool("ui", "original_layout", true));
	assert(theme_uses_function_glyphs()); // Liquid Glass's own layout returns.

	// The fork's SimpleDark art is what the home actually ships: full-colour
	// tiles at PNG resolution. Dump the icons-only Tokyo Night home with it
	// loaded so the tiles can be eyeballed (only with SONIX_MENU_SNAPSHOTS).
	theme_kind_t before_sd = theme_get_kind();
	char sdroot[] = "/tmp/sonix-home-sd-XXXXXX";
	assert(mkdtemp(sdroot));
	char sd_icons_dir[256], sd_set_path[512];
	snprintf(sd_icons_dir, sizeof(sd_icons_dir), "%s/Icons", sdroot);
	snprintf(sd_set_path, sizeof(sd_set_path), "%s/simpledark", sd_icons_dir);
	assert(mkdir(sd_icons_dir, 0700) == 0);
	char *sd_example = realpath("../examples/icon-sets/simpledark", NULL);
	assert(sd_example && symlink(sd_example, sd_set_path) == 0);
	free(sd_example);
	iconset_set_card_root(sdroot);
	iconset_init();
	assert(iconset_select("simpledark"));
	theme_set_kind(THEME_KIND_TOKYO_NIGHT);
	set_icons_only(true);
	lv_obj_update_layout(main_menu_screen);
	dump_menu_snapshot(5000);
	set_icons_only(false);
	assert(iconset_select(""));
	theme_set_icon_sources(NULL, NULL);
	theme_set_icon_art_source(NULL);
	iconset_set_card_root(NULL);
	theme_set_kind(before_sd);
	assert(unlink(sd_set_path) == 0 && rmdir(sd_icons_dir) == 0 && rmdir(sdroot) == 0);

	/* Hide the home heading through the real Appearance toggle. The setting
	 * persists across reloads and themes; OLED and classic layouts already
	 * have no heading, while compact layouts give its space to the grid. */
	lv_obj_t *heading_label = find_label(appearance_screen, tr("appearance_hide_home_heading"));
	assert(heading_label);
	lv_obj_t *heading_toggle = child_of_type(lv_obj_get_parent(heading_label), &lv_switch_class);
	assert(!lv_obj_has_state(heading_toggle, LV_STATE_CHECKED));
	theme_set_kind(THEME_KIND_TOKYO_NIGHT);
	lv_obj_update_layout(main_menu_screen);
	int with_heading_y = lv_obj_get_y(grid);
	int with_heading_height = lv_obj_get_height(grid);
	assert(!lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	assert(!lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 2)));
	lv_obj_set_state(heading_toggle, LV_STATE_CHECKED, true);
	lv_obj_send_event(heading_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	assert(main_menu_hide_heading());
	assert(config_init(config) && main_menu_hide_heading());
	lv_obj_update_layout(main_menu_screen);
	assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 2)));
	assert(lv_obj_get_y(grid) < with_heading_y);
	assert(lv_obj_get_height(grid) > with_heading_height);
	assert(!lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 3))); // footer remains
	set_icons_only(true);
	check_grid(grid, true);
	set_icons_only(false);
	for (int kind = THEME_KIND_DARK; kind < THEME_KIND_CUSTOM; kind++) {
		theme_set_kind((theme_kind_t)kind);
		assert(main_menu_hide_heading());
		assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
		assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 2)));
	}
	theme_set_kind(THEME_KIND_TOKYO_NIGHT);
	lv_obj_set_state(heading_toggle, LV_STATE_CHECKED, false);
	lv_obj_send_event(heading_toggle, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_update_layout(main_menu_screen);
	assert(!main_menu_hide_heading());
	assert(!lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	assert(!lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 2)));
	assert(lv_obj_get_y(grid) == with_heading_y);
	assert(lv_obj_get_height(grid) == with_heading_height);
	theme_set_kind(THEME_KIND_OLED);
	assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	theme_set_original_layout(true);
	theme_repaint();
	assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)));
	theme_set_original_layout(false);
	theme_repaint();

	/* The Icon set row follows Custom theme; the preview cards still lead
	   directly to Accent colour, then the tint card. */
	lv_obj_t *glyph_label = find_label(appearance_screen, tr("appearance_function_glyphs"));
	lv_obj_t *accent_label = find_label(appearance_screen, tr("appearance_accent_colour"));
	lv_obj_t *tint_label = find_label(appearance_screen, tr("appearance_dynamic_tint"));
	lv_obj_t *iconset_label = find_label(appearance_screen, tr("appearance_icon_set"));
	lv_obj_t *custom_theme_label = find_label(appearance_screen, tr("appearance_custom_theme"));
	lv_obj_t *iconset_caption = find_label(iconsetpage_screen, tr("appearance_icon_set_note"));
	assert(glyph_label && accent_label && tint_label && iconset_label && custom_theme_label && iconset_caption);
	assert(!find_label(appearance_screen, tr("appearance_icon_set_note")));
	assert(find_label(themefilepage_screen, tr("appearance_custom_note")));
	assert(!find_label(appearance_screen, tr("appearance_custom_note")));
	lv_obj_t *glyph_card = lv_obj_get_parent(glyph_label);
	lv_obj_t *accent_card = lv_obj_get_parent(accent_label);
	lv_obj_t *custom_theme_card = lv_obj_get_parent(custom_theme_label);
	lv_obj_t *iconset_card = lv_obj_get_parent(iconset_label);
	assert(lv_obj_get_sibling(custom_theme_card, 1) == iconset_card);
	assert(lv_obj_get_sibling(glyph_card, 1) == accent_card);
	assert(lv_obj_get_sibling(accent_card, 1) == lv_obj_get_parent(tint_label));
	/* With no card mounted the row still offers Default. */
	assert(find_label(iconsetpage_screen, tr("appearance_icon_set_default")));
	assert(find_label(themefilepage_screen, tr("appearance_custom_theme_empty")));
	assert(find_label(appearance_screen, tr("appearance_custom_theme")));
	char pretty[128];
	theme_item_label("catppuccin-mocha.ini", pretty, sizeof(pretty));
	assert(strcmp(pretty, "Catppuccin") == 0);
	theme_item_label("rose-pine.ini", pretty, sizeof(pretty));
	assert(strcmp(pretty, "Rose Pine") == 0);
	lv_obj_t *accent_row = lv_obj_get_sibling(accent_label, 1);
	assert(accent_row && lv_obj_get_child_count(accent_row) == 6);

	for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
		set_icons_only(false);
		theme_set_kind((theme_kind_t)kind);
		assert(lv_obj_is_hidden(glyph_card) == !theme_uses_function_glyphs());
		assert(!lv_obj_is_hidden(accent_card));
		tile_metrics_t year_tile = tile_metrics(lv_obj_get_child(section_grid, 2));
		tile_metrics_t most_tile = tile_metrics(lv_obj_get_child(section_grid, 3));
		tile_metrics_t play_tile = tile_metrics(lv_obj_get_child(section_grid, 4));
		if (theme_is_liquid_glass()) {
			/* The same function glyphs, dressed as iOS app badges at the compact
			 * menu size with each destination's semantic hue. */
			int sz = bp_is_tempotec_v1() ? 22 : 42;
			assert(year_tile.source == glass_icon_badge(&icon_year, sz, theme_semantic_color(THEME_SEMANTIC_AMBER)));
			assert(most_tile.source == glass_icon_badge(&icon_most_played, sz, theme_semantic_color(THEME_SEMANTIC_PURPLE)));
			assert(play_tile.source == glass_icon_badge(&icon_list_music, sz, theme_semantic_color(THEME_SEMANTIC_CYAN)));
		} else if (theme_uses_function_glyphs()) {
			assert(year_tile.source == &icon_year);
			assert(most_tile.source == &icon_most_played);
			assert(play_tile.source == &icon_list_music);
		} else {
			assert(year_tile.source == &icon_menu_year);
			assert(most_tile.source == &icon_menu_most_played);
			assert(play_tile.source == &icon_menu_playlist);
		}
		tile_metrics_t baseline[6];
		for (int i = 0; i < 6; i++) {
			baseline[i] = tile_metrics(lv_obj_get_child(grid, i));
		}
		tile_metrics_t section_before = tile_metrics(lv_obj_get_child(section_grid, 0));
		bool header_hidden = lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1));
		bool footer_hidden = lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 3));

		set_icons_only(true);
		assert(config_init(config)); // a real save/reload, not just the in-memory flag
		assert(main_menu_icons_only());
		check_grid(grid, true);
		check_grid(section_grid, false);
		check_metrics(lv_obj_get_child(section_grid, 0), section_before);
		assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 1)) == header_hidden);
		assert(lv_obj_is_hidden(lv_obj_get_child(main_menu_screen, 3)) == footer_hidden);
		dump_menu_snapshot(kind);

		lv_obj_send_event(lv_obj_get_child(accent_row, 3), LV_EVENT_CLICKED, NULL);
		assert(theme_get_accent() == 6);
		assert(config_get_int("ui", "accent", -1) == 6);
		theme_set_dynamic_tint(true);
		check_grid(grid, true);
		check_grid(section_grid, false);
		fonts_set_text_size(FONTS_TEXT_LARGE);
		check_grid(grid, true);
		if (bp_is_tempotec_v1() && theme_uses_function_glyphs()) {
			/* Custom faces have different line metrics even at one text size.
			 * Exercise odd/even pixel sizes as the footer takes more space. */
			for (int line_height = 15; line_height <= 32; line_height++) {
				font_ui_14.line_height = line_height;
				for (int i = 0; i < font_callback_count; i++) {
					font_callbacks[i]();
				}
				check_grid(grid, true);
			}
		}
		fonts_set_text_size(FONTS_TEXT_NORMAL);
		check_grid(grid, true);

		set_icons_only(false);
		assert(config_init(config));
		assert(!main_menu_icons_only());
		check_grid(grid, false);
		for (int i = 0; i < 6; i++) {
			check_metrics(lv_obj_get_child(grid, i), baseline[i]);
		}
		/* Refresh callbacks must not undo the preference on a theme change. */
		set_icons_only(true);
		theme_set_kind((theme_kind_t)((kind + 1) % THEME_KIND_COUNT));
		check_grid(grid, true);
		check_grid(section_grid, false);
	}

	/* Hidden labels still translate, and all six destinations remain clickable. */
	char display_name[64];
	lang_display_name("Ukrainian", display_name, sizeof(display_name));
	assert(strcmp(display_name, "Українська") == 0);
	assert(lang_set("Ukrainian"));
	check_grid(grid, true);
	lv_obj_t *music_label = child_of_type(lv_obj_get_child(grid, 0), &lv_label_class);
	assert(strcmp(lv_label_get_text(music_label), tr("music")) == 0);
	assert(strcmp(tr("music"), "Музика") == 0);
	lang_display_name("Korean", display_name, sizeof(display_name));
	assert(strcmp(display_name, "한국어") == 0);
	assert(lang_set("Korean"));
	check_grid(grid, true);
	assert(strcmp(tr("music"), "음악") == 0);
	assert(strcmp(lv_label_get_text(music_label), tr("music")) == 0);
	lang_display_name("Vietnamese", display_name, sizeof(display_name));
	assert(strcmp(display_name, "Tiếng Việt") == 0);
	assert(lang_set("Vietnamese"));
	check_grid(grid, true);
	assert(strcmp(tr("music"), "Nhạc") == 0);
	assert(strcmp(lv_label_get_text(music_label), tr("music")) == 0);
	lang_display_name("Russian", display_name, sizeof(display_name));
	assert(strcmp(display_name, "Русский") == 0);
	assert(lang_set("Russian"));
	check_grid(grid, true);
	assert(strcmp(lv_label_get_text(music_label), tr("music")) == 0);
	assert(strcmp(tr("music"), "Музыка") == 0);
	assert(lang_set("Français"));
	check_grid(grid, true);
	assert(strcmp(lv_label_get_text(music_label), tr("music")) == 0);
	assert(lang_set("English"));
	assert(strcmp(lv_label_get_text(music_label), tr("music")) == 0);
	lv_obj_t *destinations[] = {music_screen, streaming_screen, wireless_screen,
		audiobooks_screen, morepage_screen, settings_screen};
	for (int i = 0; i < 6; i++) {
		lv_obj_send_event(lv_obj_get_child(grid, i), LV_EVENT_CLICKED, NULL);
		assert(lv_screen_active() == destinations[i]);
		lv_screen_load(main_menu_screen);
		check_grid(grid, true);
	}

	lv_deinit();
	unlink(config);
	rmdir(dir);
	printf("PASS main-menu icons-only (%s, %s)\n", bp_is_tempotec_v1() ? "240x320" : "480x720",
		saved_icons_only ? "saved setting" : "default setting");
	return 0;
}
