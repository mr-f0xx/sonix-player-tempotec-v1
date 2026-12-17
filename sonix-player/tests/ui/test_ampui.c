/*
 * Headless LVGL integration test for the Apple Music page (`amppage.c`) at V1
 * dimensions (240x320).
 *
 * What is checked is the part that only exists with a screen: the home's
 * tiles, the settings page's rows in their states, the library's four
 * kinds, and the search path a signed-out visitor walks -- every control
 * pressed the way a finger presses it, every destination landed on. The
 * streaming backends under the page are stubs (the playback chain has its own
 * host harness); the page and the shell pieces it draws with are the real
 * ones, the way the radio and Qobuz suites run.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/theme.h"
#include "src/gui/streaming/amppage.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampitunes.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/ampstream.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/streamturn.h"

#include "lvgl/lvgl.h"

/* ---- fonts -------------------------------------------------------------- */

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32;
lv_font_t font_ui_36_bold, font_ui_64_bold, font_ui_72;

static void init_fonts(void) {
	font_ui_14 = lv_font_montserrat_14;
	font_ui_16 = lv_font_montserrat_16;
	font_ui_18 = lv_font_montserrat_16;
	font_ui_20 = lv_font_montserrat_20;
	font_ui_20_bold = lv_font_montserrat_20;
	font_ui_22 = lv_font_montserrat_20;
	font_ui_22_bold = lv_font_montserrat_20;
	font_ui_24 = lv_font_montserrat_20;
	font_ui_24_bold = lv_font_montserrat_20;
	font_ui_26 = lv_font_montserrat_22;
	font_ui_28 = lv_font_montserrat_22;
	font_ui_32 = lv_font_montserrat_22;
	font_ui_36_bold = lv_font_montserrat_28;
	font_ui_64_bold = lv_font_montserrat_36;
	font_ui_72 = lv_font_montserrat_36;
}

void fonts_register_change(void (*cb)(void)) { (void)cb; }
int fonts_text_size(void) { return FONTS_TEXT_NORMAL; }

/* ---- the screens the page walks to --------------------------------------- */

static lv_obj_t *screen_stack[16];
static int screen_depth;

static void stack_push(lv_obj_t *screen) {
	assert(screen_depth < 16);
	screen_stack[screen_depth++] = screen;
	lv_screen_load(screen);
	// No draw here: the DOT label mode rewrites the stored text to "..." on
	// the first refresh, and the tests read the labels as they were set. The
	// geometry comes from lv_obj_update_layout, called where it is needed.
}

lv_obj_t *player_screen;
lv_obj_t *browser_screen;
lv_obj_t *main_menu_screen;

void switch_screen(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_return_to(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_no_history(lv_obj_t *target_screen) { stack_push(target_screen); }
void switch_screen_cb(lv_event_t *e) {
	switch_screen(lv_event_get_user_data(e));
}
void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void)) {
	(void)screen; (void)handler;
}
void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*peek)(void)) {
	(void)screen; (void)peek;
}
void switcher_attach_back_gesture(lv_obj_t *screen) { (void)screen; }
void switcher_mark_fresh_start(lv_obj_t *screen) { (void)screen; }
void switcher_set_player_return(lv_obj_t *screen) { (void)screen; }
bool switcher_back_drag_active(void) { return false; }
void gestures_stock(void) {}
void gestures_swipe_up_home(lv_obj_t *screen, void (*cb)(void)) { (void)screen; (void)cb; }

/* ---- toasts and the confirm card, recorded ------------------------------- */

static int busy_toasts;
static char last_confirm_title[128];
static char last_confirm_message[256];
static void (*last_confirm_ok)(void *user);
static void *last_confirm_user;
static bool confirm_up;

void toast_busy(const char *key) { (void)key; busy_toasts++; }
void toast_busy_end(void) { busy_toasts--; }
void toast_success(const char *text) { (void)text; }
void toast_error(const char *text) { (void)text; }
void toast_plain(const char *text) { (void)text; }

void confirm_show(const char *title, const char *message, const char *ok_label,
				  void (*on_ok)(void *user), void *user) {
	(void)ok_label;
	snprintf(last_confirm_title, sizeof(last_confirm_title), "%s", title ? tr(title) : "");
	snprintf(last_confirm_message, sizeof(last_confirm_message), "%s", message ? message : "");
	last_confirm_ok = on_ok;
	last_confirm_user = user;
	confirm_up = true;
}
void confirm_close(void) { confirm_up = false; }
bool confirm_visible(void) { return confirm_up; }
void gui_notify_popup(const char *text) { (void)text; }
bool gui_post(void (*cb)(void *), void *user) {
	cb(user);
	return true;
}

/* ---- the card and the system bits ---------------------------------------- */

static char card_root_buf[512];
const char *storage_sd_root(void) { return card_root_buf; }
void bootlogo_set(int choice, bool dark) { (void)choice; (void)dark; }
bool bootpic_present(void) { return false; }
void topbar_set_hidden(bool hidden) { (void)hidden; }

void player_sheet_attach_drag(lv_obj_t *obj, bool opening) { (void)obj; (void)opening; }
bool player_sheet_drag_active(void) { return false; }
void player_sheet_open(bool animate) { (void)animate; }
void player_sheet_close(bool animate) { (void)animate; }
bool player_sheet_is_open(void) { return false; }
void player_refresh_now_playing(void) {}
bool player_lyrics_back(void) { return false; }
audio_status_t audio_get_status(void) { return AUDIO_STATUS_STOPPED; }
void audio_get_progress(double *current_secs, double *total_secs) {
	if (current_secs) { *current_secs = 0; }
	if (total_secs) { *total_secs = 0; }
}
void audio_get_current_file(char *out, size_t out_size) {
	if (out && out_size) { out[0] = '\0'; }
}
bool playlist_peek_auto(char *out, size_t size) {
	if (out && size) { out[0] = '\0'; }
	return false;
}
void streamturn_register_abandon(void (*abandon)(void)) { (void)abandon; }
void streamturn_abandon_all(void) {}
void device_state_add_prepare_cb(bool (*prepare)(char *path, size_t path_size)) { (void)prepare; }
void device_state_play_list(const char *const *list, int count, int start_index) {
	(void)list; (void)count; (void)start_index;
}

/* ---- the streaming backends under the page -------------------------------- */

bool ampstream_owns(const char *path) { return path && strncmp(path, "amp://", 6) == 0; }
bool ampstream_queue(const ampapi_song_t *tracks, int count, int start, char paths[][AMP_PATH_MAX],
					 const char **pointers, int *queued, int *selected, char *error, size_t size) {
	(void)tracks; (void)count; (void)start; (void)paths; (void)pointers; (void)queued;
	(void)selected;
	if (error && size) { snprintf(error, size, "%s", "amp_ui_test"); }
	return false;
}
bool ampstream_prepare(char *path, size_t path_size) {
	(void)path; (void)path_size;
	return false;
}
void ampstream_prefetch(const char *path) { (void)path; }
void ampstream_cancel(void) {}
bool ampstream_take_error(char *out, size_t size) {
	if (out && size) { out[0] = '\0'; }
	return false;
}

void ampnative_set_root(const char *sd_root) { (void)sd_root; }
void anisette_set_root(const char *sd_root) { (void)sd_root; }
void anisette_set_server(const char *url) { (void)url; }
ampnative_result_t ampnative_signin(const char *username, const char *password, char *error,
									size_t error_size) {
	(void)username; (void)password;
	if (error && error_size) { snprintf(error, error_size, "%s", "ampnative_login_failed"); }
	return AMPNATIVE_FAILED;
}
ampnative_result_t ampnative_2fa(const char *apple_id, const char *password, const char *code,
								 char *error, size_t error_size) {
	(void)apple_id; (void)password; (void)code;
	if (error && error_size) { snprintf(error, error_size, "%s", "ampnative_login_failed"); }
	return AMPNATIVE_FAILED;
}
static bool test_signed_in;
bool ampnative_signed_in(void) { return test_signed_in; }
void ampnative_logout(void) { test_signed_in = false; }
bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	if (out) {
		memset(out, 0, sizeof(*out));
	}
	if (!test_signed_in) {
		if (error && error_size) { snprintf(error, error_size, "%s", "ampnative_no_session"); }
		return false;
	}
	if (out) {
		snprintf(out->dev_token, sizeof(out->dev_token), "%s", "dev");
		snprintf(out->music_user_token, sizeof(out->music_user_token), "%s", "mus");
		snprintf(out->dsid, sizeof(out->dsid), "%s", "123");
		out->authenticated = true;
	}
	return true;
}

int ampapi_search_songs(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *term, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)term; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_search_kind(const char *dev_token, const char *music_user_token,
					   const char *storefront, const char *kind, const char *term,
					   ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)kind; (void)term;
	(void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_library_kind(const char *dev_token, const char *music_user_token, const char *kind,
						ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)kind; (void)error; (void)error_size;
	if (out && max > 0 && test_signed_in) {
		memset(out, 0, sizeof(*out));
		snprintf(out[0].id, sizeof(out[0].id), "%s", "i.lib1");
		snprintf(out[0].play_id, sizeof(out[0].play_id), "%s", "12345");
		snprintf(out[0].title, sizeof(out[0].title), "%s", "Library Song");
		return 1;
	}
	return -1;
}
int ampapi_album_tracks(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *album_id, ampapi_song_t *out, int max,
						char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)album_id; (void)out;
	(void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampapi_collection(const char *dev_token, const char *music_user_token, const char *storefront,
					  bool library, ampapi_collection_t what, const char *collection_id,
					  ampapi_song_t *out, int max, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)library; (void)what;
	(void)collection_id; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
static int push_test_shelf(ampapi_shelf_t *out, int max_shelves, int max_items, const char *title,
						   const char *kind, const char *type, const char *id,
						   const char *name, const char *sub) {
	if (!out || max_shelves <= 0 || max_items <= 0) {
		return -1;
	}
	memset(&out[0], 0, sizeof(out[0]));
	snprintf(out[0].title, sizeof(out[0].title), "%s", title);
	snprintf(out[0].kind, sizeof(out[0].kind), "%s", kind);
	snprintf(out[0].items[0].id, sizeof(out[0].items[0].id), "%s", id);
	snprintf(out[0].items[0].play_id, sizeof(out[0].items[0].play_id), "%s", id);
	snprintf(out[0].items[0].type, sizeof(out[0].items[0].type), "%s", type);
	snprintf(out[0].items[0].title, sizeof(out[0].items[0].title), "%s", name);
	snprintf(out[0].items[0].subtitle, sizeof(out[0].items[0].subtitle), "%s", sub);
	out[0].count = 1;
	return 1;
}
int ampapi_home(const char *dev_token, const char *music_user_token, ampapi_shelf_t *out,
				int max_shelves, int max_items, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)error; (void)error_size;
	return push_test_shelf(out, max_shelves, max_items, "Test Shelf", "recommended",
						   "songs", "12345", "Test Song", "Test Artist");
}
int ampapi_new_releases(const char *dev_token, const char *music_user_token,
						const char *storefront, ampapi_shelf_t *out, int max_shelves,
						int max_items, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)storefront; (void)error; (void)error_size;
	return push_test_shelf(out, max_shelves, max_items, "amp_top_songs", "songs",
						   "albums", "12345", "Test New Album", "Test Artist");
}
int ampapi_radio(const char *dev_token, const char *music_user_token, ampapi_shelf_t *out,
				 int max_shelves, int max_items, char *error, size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)error; (void)error_size;
	return push_test_shelf(out, max_shelves, max_items, "amp_recent_stations",
						   "recent-stations", "stations", "ra.test", "Test Station", "");
}
int ampapi_station_tracks(const char *dev_token, const char *music_user_token,
						  const char *station_id, ampapi_song_t *out, int max, char *error,
						  size_t error_size) {
	(void)dev_token; (void)music_user_token; (void)station_id; (void)error; (void)error_size;
	if (out && max > 0) {
		memset(out, 0, sizeof(*out));
		snprintf(out[0].id, sizeof(out[0].id), "%s", "12345");
		snprintf(out[0].play_id, sizeof(out[0].play_id), "%s", "12345");
		snprintf(out[0].title, sizeof(out[0].title), "%s", "Station Track");
		return 1;
	}
	return 0;
}
void ampapi_artwork_url(const char *template_url, int side, char *out, size_t size) {
	if (!template_url || !template_url[0]) {
		if (out && size) { out[0] = '\0'; }
		return;
	}
	snprintf(out, size, "https://art.example/%d", side);
}
const char *ampapi_default_storefront(void) { return "us"; }

void ampitunes_set_root(const char *sd_root) { (void)sd_root; }
int ampitunes_search(const char *term, ampapi_song_t *out, int max, char *error,
					   size_t error_size) {
	(void)term; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
int ampitunes_album_tracks(const char *album_id, ampapi_song_t *out, int max, char *error,
							 size_t error_size) {
	(void)album_id; (void)out; (void)max;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return -1;
}
bool ampitunes_ready(const ampapi_song_t *song, char *out, size_t size) {
	(void)song;
	if (out && size) { out[0] = '\0'; }
	return false;
}
bool ampitunes_fetch(const ampapi_song_t *song, char *error, size_t error_size) {
	(void)song;
	if (error && error_size) { snprintf(error, error_size, "%s", "amp_ui_test"); }
	return false;
}

void qobuzart_set_root(const char *sd_root) { (void)sd_root; }
void qobuzart_request(const void *owner, const char *folder, int slot, const char *url, int size) {
	(void)owner; (void)folder; (void)slot; (void)url; (void)size;
}
void qobuzart_release(const void *owner, int slot) { (void)owner; (void)slot; }
bool qobuzart_take(const void *owner, int slot, cover_image_t *out, bool *finished) {
	(void)owner; (void)slot;
	if (out) { memset(out, 0, sizeof(*out)); }
	if (finished) { *finished = true; }
	return false;
}
void cover_free(cover_image_t *image) {
	if (!image) { return; }
	free(image->pixels);
	memset(image, 0, sizeof(*image));
}

/* ---- the widgets ---------------------------------------------------------- */

static lv_obj_t *find_label_with_text(lv_obj_t *root, const char *text) {
	if (lv_obj_check_type(root, &lv_label_class) &&
		strcmp(lv_label_get_text(root), text) == 0) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_label_with_text(lv_obj_get_child(root, i), text);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *child_of_type(lv_obj_t *obj, const lv_obj_class_t *type) {
	uint32_t n = lv_obj_get_child_count(obj);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(obj, i);
		if (lv_obj_check_type(child, type)) {
			return child;
		}
	}
	return NULL;
}

static void collect_labels(lv_obj_t *root, char out[][128], int max, int *count) {
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n && *count < max; i++) {
		lv_obj_t *child = lv_obj_get_child(root, i);
		if (lv_obj_is_hidden(child)) {
			continue; // hidden: the whole subtree is off the page
		}
		if (lv_obj_check_type(child, &lv_label_class)) {
			snprintf(out[*count], 128, "%s", lv_label_get_text(child));
			(*count)++;
		}
		collect_labels(child, out, max, count);
	}
}

static bool has_text(char labels[][128], int count, const char *text) {
	for (int i = 0; i < count; i++) {
		if (strcmp(labels[i], text) == 0) {
			return true;
		}
	}
	return false;
}

static void press(lv_obj_t *btn) {
	// The home cards listen for SHORT_CLICKED, the settingsrow rows for
	// CLICKED; each widget listens to exactly one, so both events fire the
	// intended handler once and nothing else.
	lv_obj_send_event(btn, LV_EVENT_SHORT_CLICKED, NULL);
	lv_obj_send_event(btn, LV_EVENT_CLICKED, NULL);
	lv_timer_handler();
	lv_timer_handler();
}

/* Every visible, sized control sits inside the panel. */
static void assert_inside_panel(lv_obj_t *screen) {
	lv_area_t panel;
	lv_obj_get_coords(screen, &panel);
	uint32_t n = lv_obj_get_child_count(screen);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(screen, i);
		if (!lv_obj_is_visible(child)) {
			continue;
		}
		lv_area_t a;
		lv_obj_get_coords(child, &a);
		assert(a.x1 >= panel.x1 - 1 && a.x2 <= panel.x2 + 1);
		assert(a.y1 >= panel.y1 - 1 && a.y2 <= panel.y2 + 1);
	}
}

/* ---- the tests ------------------------------------------------------------ */

static lv_obj_t *button_with_label(lv_obj_t *root, const char *text) {
	lv_obj_t *label = find_label_with_text(root, text);
	while (label && !lv_obj_check_type(label, &lv_button_class)) {
		label = lv_obj_get_parent(label);
	}
	return label;
}

static lv_obj_t *find_image_with_src(lv_obj_t *root, const void *src) {
	if (lv_obj_check_type(root, &lv_image_class) && lv_image_get_src(root) == src) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *hit = find_image_with_src(lv_obj_get_child(root, i), src);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *button_with_icon(lv_obj_t *root, const void *src) {
	lv_obj_t *img = find_image_with_src(root, src);
	while (img && !lv_obj_check_type(img, &lv_button_class)) {
		img = lv_obj_get_parent(img);
	}
	return img;
}

static bool wait_for_text(const char *text) {
	for (int i = 0; i < 40; i++) {
		usleep(20000);
		lv_tick_inc(100);
		lv_timer_handler();
		if (find_label_with_text(lv_screen_active(), text)) {
			return true;
		}
	}
	return find_label_with_text(lv_screen_active(), text) != NULL;
}
static void load_main_again(void) {
	stack_push(amp_screen);
	lv_obj_send_event(amp_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_timer_handler();
	lv_obj_update_layout(amp_screen);
}

static void test_signed_out_welcome(void) {
	test_signed_in = false;
	load_main_again();
	char labels[96][128];
	int count = 0;
	collect_labels(lv_screen_active(), labels, 96, &count);
	assert(has_text(labels, count, tr("amp_sign_in")));
	assert(has_text(labels, count, tr("amp_signin_hero")));
	assert(!has_text(labels, count, tr("amp_tab_home")));

	lv_obj_t *sign_in = button_with_label(lv_screen_active(), tr("amp_sign_in"));
	assert(sign_in);
	lv_obj_t *before = lv_screen_active();
	press(sign_in);
	assert(lv_screen_active() != before);
	bool has_field = false;
	uint32_t n = lv_obj_get_child_count(lv_screen_active());
	for (uint32_t i = 0; i < n && !has_field; i++) {
		has_field = lv_obj_check_type(lv_obj_get_child(lv_screen_active(), i), &lv_textarea_class);
	}
	assert(has_field);

	// The top-right profile button opens Apple Music settings (no home card).
	load_main_again();
	lv_obj_t *user = button_with_icon(amp_screen, &icon_artist);
	assert(user);
	press(user);
	count = 0;
	collect_labels(lv_screen_active(), labels, 96, &count);
	assert(has_text(labels, count, tr("amp_sign_in")));
	assert(has_text(labels, count, tr("amp_quality")));
	assert(has_text(labels, count, tr("amp_atmos")));
	lv_obj_t *atmos_label = find_label_with_text(lv_screen_active(), tr("amp_atmos"));
	assert(atmos_label);
	lv_obj_t *atmos_switch = child_of_type(lv_obj_get_parent(atmos_label), &lv_switch_class);
	assert(atmos_switch);
	assert(!lv_obj_has_state(atmos_switch, LV_STATE_CHECKED));
	lv_obj_add_state(atmos_switch, LV_STATE_CHECKED);
	lv_obj_send_event(atmos_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "atmos", 0) == 1);
	lv_obj_remove_state(atmos_switch, LV_STATE_CHECKED);
	lv_obj_send_event(atmos_switch, LV_EVENT_VALUE_CHANGED, NULL);
	assert(config_get_int("applemusic", "atmos", 0) == 0);
	lv_timer_handler();
	assert_inside_panel(lv_screen_active());
	printf("PASS signed-out welcome -> login, top-right profile -> settings with quality/Atmos\n");
}

static void test_signed_in_tabs(void) {
	test_signed_in = true;
	load_main_again();
	assert(wait_for_text("Test Shelf"));
	char labels[128][128];
	int count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_tab_home")));
	assert(has_text(labels, count, tr("amp_tab_new")));
	assert(has_text(labels, count, tr("amp_tab_radio")));
	assert(has_text(labels, count, tr("amp_tab_library")));
	assert(has_text(labels, count, tr("amp_tab_search")));
	assert(has_text(labels, count, "Test Shelf"));
	assert(has_text(labels, count, "Test Song"));

	// New: live charts shelf.
	lv_obj_t *new_tab = button_with_label(lv_screen_active(), tr("amp_tab_new"));
	assert(new_tab);
	press(new_tab);
	assert(wait_for_text("Test New Album"));
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_top_songs")));

	// Radio: recent stations shelf.
	lv_obj_t *radio_tab = button_with_label(lv_screen_active(), tr("amp_tab_radio"));
	assert(radio_tab);
	press(radio_tab);
	assert(wait_for_text("Test Station"));
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_recent_stations")));

	// Library: four grouped kind rows, tapping one opens the account list.
	lv_obj_t *lib_tab = button_with_label(lv_screen_active(), tr("amp_tab_library"));
	assert(lib_tab);
	press(lib_tab);
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_kind_songs")));
	assert(has_text(labels, count, tr("amp_kind_albums")));
	assert(has_text(labels, count, tr("amp_kind_artists")));
	assert(has_text(labels, count, tr("amp_kind_playlists")));
	lv_obj_t *album_kind = button_with_label(lv_screen_active(), tr("amp_kind_albums"));
	assert(album_kind);
	press(album_kind);
	assert(wait_for_text("Library Song"));

	// Search: search field + browse categories; a category opens the keyboard.
	load_main_again();
	lv_obj_t *search_tab = button_with_label(lv_screen_active(), tr("amp_tab_search"));
	assert(search_tab);
	press(search_tab);
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_search_hint")));
	assert(has_text(labels, count, tr("amp_search_categories")));
	lv_obj_t *cat = button_with_label(lv_screen_active(), tr("amp_kind_playlists"));
	assert(cat);
	lv_obj_t *before = lv_screen_active();
	press(cat);
	assert(lv_screen_active() != before);

	// Profile icon opens settings while signed in too.
	load_main_again();
	lv_obj_t *user = button_with_icon(amp_screen, &icon_artist);
	assert(user);
	press(user);
	count = 0;
	collect_labels(lv_screen_active(), labels, 128, &count);
	assert(has_text(labels, count, tr("amp_sign_out")));
	assert(has_text(labels, count, tr("amp_quality")));
	assert(has_text(labels, count, tr("amp_atmos")));
	lv_timer_handler();
	assert_inside_panel(lv_screen_active());
	printf("PASS Home/New/Radio live shelves, Library kinds, Search categories, profile settings\n");
}

int main(int argc, char **argv) {
	assert(argc == 2);
	char card[] = "/tmp/sonix-ampui-XXXXXX";
	assert(mkdtemp(card));
	snprintf(card_root_buf, sizeof(card_root_buf), "%s", card);
	char config_path[512];
	snprintf(config_path, sizeof(config_path), "%s/device_config.ini", card);
	config_init(config_path);
	config_set("ui", "language", "English");
	lang_init(argv[1]);

	init_fonts();
	lv_init();
	gui_config_t cfg = {bp_screen_w(), bp_screen_h(), bp_padding(), bp_status_bar_h(), card};
	lv_display_create(cfg.screen_width, cfg.screen_height);
	theme_init();

	amppage_init(&cfg);
	lv_timer_handler();
	lv_timer_handler();

	test_signed_out_welcome();
	test_signed_in_tabs();

	printf("ampui tests passed\n");
	return 0;
}
