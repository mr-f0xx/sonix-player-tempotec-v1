/*
 * Headless LVGL integration test for the YouTube Music home page
 * (`ytmusicpage.c`) at V1 dimensions (240x320) across all 13 shipped
 * languages and all 5 built-in themes.
 *
 * The home page used to be a column of settings rows with a small accent
 * glyph on each. It is now the same tiled grid the Qobuz, SoundCloud, Radio
 * and Subsonic home pages draw: four cards, two by two, each with a picture
 * and its caption underneath -- Explore, Top songs, Favourites and Podcasts.
 * What this test pins down is that the grid never scrolls, that every card
 * keeps its picture and its caption inside itself in every language (the
 * captions are allowed two lines), that Dark and Light show the
 * illustrations while the flat themes show their own glyph, that the
 * arrangement page still governs which tiles show and in what order, and
 * that the states without a configured key or a network take the panel
 * instead of leaving dead cards above a sentence.
 *
 * The YouTube Music client under the page is a stub (see the recording
 * stubs below); the page, the grid and the shell around them are the real
 * ones.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <ftw.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/ytmusicpage.h"
#include "src/gui/library/browser.h"
#include "src/gui/library/medialist.h"
#include "src/gui/settings/screensaver.h"
#include "src/system/addons/addons.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/decode/growfile.h"
#include "src/system/net/wifi.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/playback/sleeptimer.h"
#include "src/system/streaming/streamkeep.h"
#include "src/system/streaming/ytmusic.h"
#include "src/system/streaming/ytlikes.h"
#include "src/system/streaming/ytpodcastplayed.h"
#include "src/gui/streaming/qobuzart.h"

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

/* ---- shell / playback stubs --------------------------------------------- */

static char card_root_buf[512];
const char *storage_sd_root(void) { return card_root_buf; }

lv_obj_t *player_screen;
lv_obj_t *browser_screen;
lv_obj_t *wifisettings_screen;

static lv_obj_t *screen_stack[16];
static int screen_depth;
static struct {
	lv_obj_t *screen;
	bool (*handler)(void);
} back_guards[4];
static int back_guard_count;

void switch_screen(lv_obj_t *target_screen) {
	if (!target_screen || target_screen == lv_screen_active()) return;
	assert(screen_depth < 16);
	screen_stack[screen_depth++] = lv_screen_active();
	lv_screen_load(target_screen);
	lv_obj_update_layout(target_screen);
}

void switch_screen_no_history(lv_obj_t *target_screen) {
	if (!target_screen) return;
	lv_screen_load(target_screen);
	lv_obj_update_layout(target_screen);
}

void switch_screen_return_to(lv_obj_t *target_screen) {
	while (screen_depth > 0 && screen_stack[screen_depth - 1] != target_screen) {
		screen_depth--;
	}
	if (screen_depth > 0 && screen_stack[screen_depth - 1] == target_screen) {
		screen_depth--;
	}
	lv_screen_load(target_screen);
	lv_obj_update_layout(target_screen);
}

void switch_screen_cb(lv_event_t *e) {
	if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
	lv_obj_t *target = lv_event_get_user_data(e);
	switch_screen(target);
}

void back_btn_cb(lv_event_t *e) {
	if (lv_event_get_code(e) != LV_EVENT_CLICKED) return;
	for (int i = 0; i < back_guard_count; i++) {
		if (back_guards[i].screen == lv_screen_active() && back_guards[i].handler()) {
			return;
		}
	}
	if (screen_depth > 0) {
		lv_screen_load(screen_stack[--screen_depth]);
	}
}

void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void)) {
	if (back_guard_count < 4) {
		back_guards[back_guard_count].screen = screen;
		back_guards[back_guard_count].handler = handler;
		back_guard_count++;
	}
}

void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*peek)(void)) {
	(void)screen;
	(void)peek;
}

void switcher_attach_back_gesture(lv_obj_t *screen) { (void)screen; }
void switcher_mark_fresh_start(lv_obj_t *screen) { (void)screen; }
bool switcher_back_drag_active(void) { return false; }

static int busy_toasts;

void toast_busy(const char *key) {
	(void)key;
	busy_toasts++;
}
void toast_busy_end(void) { busy_toasts--; }
void toast_success(const char *text) { (void)text; }
void toast_error(const char *text) { (void)text; }
void toast_plain(const char *text) { (void)text; }

static int popup_calls;
static int confirm_calls;

void gui_notify_popup(const char *text) {
	(void)text;
	popup_calls++;
}

void confirm_show(const char *title, const char *message, const char *ok_label, void (*on_ok)(void *user),
				  void *user) {
	(void)title;
	(void)message;
	(void)ok_label;
	(void)on_ok;
	(void)user;
	confirm_calls++;
}

// Work the page starts on its own threads posts its completion back here.
// The test keeps them queued and runs them on this thread (pump_gui_posts),
// which is both what the device's main loop does and what keeps LVGL objects
// touched from one thread at a time.
typedef struct {
	void (*cb)(void *);
	void *user;
} posted_work_t;
static posted_work_t posted_work[32];
static int posted_count;
static pthread_mutex_t posted_lock = PTHREAD_MUTEX_INITIALIZER;

bool gui_post(void (*cb)(void *), void *user) {
	if (!cb) return false;
	pthread_mutex_lock(&posted_lock);
	bool queued = posted_count < (int)(sizeof(posted_work) / sizeof(posted_work[0]));
	if (queued) {
		posted_work[posted_count].cb = cb;
		posted_work[posted_count].user = user;
		posted_count++;
	}
	pthread_mutex_unlock(&posted_lock);
	return queued;
}

static void pump_gui_posts(void) {
	for (;;) {
		pthread_mutex_lock(&posted_lock);
		if (posted_count == 0) {
			pthread_mutex_unlock(&posted_lock);
			return;
		}
		posted_work_t work = posted_work[0];
		memmove(&posted_work[0], &posted_work[1], sizeof(posted_work[0]) * (size_t)(posted_count - 1));
		posted_count--;
		pthread_mutex_unlock(&posted_lock);
		work.cb(work.user);
	}
}

void fonts_register_change(void (*cb)(void)) { (void)cb; }
void bootlogo_set(int choice, bool dark) {
	(void)choice;
	(void)dark;
}
bool bootpic_present(void) { return false; }

bool coverflow_drag_active(void) { return false; }
const lv_image_dsc_t icon_pet = {0};
void player_sheet_attach_drag(lv_obj_t *obj, bool opening) {
	(void)obj;
	(void)opening;
}
bool player_sheet_drag_active(void) { return false; }
bool player_sheet_is_open(void) { return false; }
void player_sheet_open(bool animate) { (void)animate; }
void player_refresh_now_playing(void) {}
void player_pause_for_loading(void) {}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
void device_state_stop(void) {}
void device_state_get(device_state_t *out) { memset(out, 0, sizeof(*out)); }
void device_state_add_prepare_cb(device_state_prepare_cb cb) { (void)cb; }
bool device_state_play_queue_index(int index) { return false; }
void device_state_play_list(const char *const *list, int count, int start_index) {}
void device_state_play_list_ordered(const char *const *list, int count, int start_index) {}
void audio_get_current_file(char *out, size_t size) { out[0] = '\0'; }
void audio_get_progress(double *pos, double *dur) {
	*pos = 0;
	*dur = 0;
}
void audio_stop(void) {}
bool screensaver_is_visible(void) { return false; }
#pragma GCC diagnostic pop

static int queued_count;
static int queued_start_idx = -1;

void playlist_load_paths(const char *const *list, int count, int start_index) {
	queued_count = count;
	queued_start_idx = start_index;
	(void)list;
}
int playlist_count(void) { return queued_count; }
int playlist_current_index(void) { return queued_start_idx; }
bool playlist_path_at(int index, char *out, size_t out_size) {
	(void)index;
	(void)out;
	(void)out_size;
	return false;
}
bool playlist_is_library_backed(void) { return false; }
bool playlist_is_playable_file(const char *path) {
	if (!path) return false;
	size_t len = strlen(path);
	return (len > 4 && strcmp(path + len - 4, ".m4a") == 0) ||
		   (len > 4 && strcmp(path + len - 4, ".mp3") == 0) ||
		   (len > 5 && strcmp(path + len - 5, ".flac") == 0);
}

/* ---- cover loader and art stubs ----------------------------------------- */

void cover_free(cover_image_t *img) {
	if (img) memset(img, 0, sizeof(*img));
}
void coverloader_start(void) {}
void coverloader_request(int slot, const char *path, int size) {
	(void)slot;
	(void)path;
	(void)size;
}
void coverloader_release(int slot) { (void)slot; }
bool coverloader_take(int slot, cover_image_t *out, bool *finished) {
	(void)slot;
	(void)out;
	if (finished) *finished = false;
	return false;
}
void qobuzart_set_root(const char *sd_root) { (void)sd_root; }
void qobuzart_request(const void *owner, const char *folder, int slot, const char *url, int size) {
	(void)owner;
	(void)folder;
	(void)slot;
	(void)url;
	(void)size;
}
void qobuzart_release(const void *owner, int slot) {
	(void)owner;
	(void)slot;
}
bool qobuzart_take(const void *owner, int slot, cover_image_t *out, bool *finished) {
	(void)owner;
	(void)slot;
	(void)out;
	if (finished) *finished = false;
	return false;
}
void qobuzart_clear(void) {}

/* ---- files and wifi ----------------------------------------------------- */

bool growfile_is_growing(const char *path) {
	(void)path;
	return false;
}
bool growfile_prefix_is_growing(const char *prefix) {
	(void)prefix;
	return false;
}
void browser_open_dir_public(const char *path) { (void)path; }

// The page asks the network itself, so the test answers for it.
static bool stub_connected = true;
bool wifi_get_enabled(void) { return stub_connected; }
void wifi_get_status(wifi_status_t *out) {
	memset(out, 0, sizeof(*out));
	if (stub_connected) {
		out->state = WIFI_STATE_CONNECTED;
		snprintf(out->ip, sizeof(out->ip), "192.168.1.24");
		snprintf(out->ssid, sizeof(out->ssid), "studio");
	} else {
		out->state = WIFI_STATE_OFF;
	}
}

/* ---- the YouTube Music client, recorded rather than reached ------------- */

static bool stub_configured = true;
static bool stub_quality_high = true;
static int stub_browse_calls;
static char stub_last_browse_id[128];
static int stub_explore_calls;

void ytmusic_init(void) {}
bool ytmusic_configured(void) { return stub_configured; }
bool ytmusic_set_session_cookie(const char *cookie, char *error, size_t error_size) {
	(void)cookie;
	if (error && error_size) error[0] = '\0';
	return true;
}
bool ytmusic_import_session_file(const char *card_root, char *error, size_t error_size) {
	(void)card_root;
	if (error && error_size) error[0] = '\0';
	return false;
}
void ytmusic_session_cookie(char *out, size_t size) {
	if (out && size) out[0] = '\0';
}
static bool stub_session_attached;
bool ytmusic_session_cookie_attached(void) { return stub_session_attached; }
bool ytmusic_logout(void) { return true; }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
int ytmusic_search_items(const char *query, ytmusic_filter_t filter, ytmusic_item_t *items, int limit,
						 char *error, size_t error_size) {
	(void)query;
	(void)filter;
	(void)items;
	(void)limit;
	if (error && error_size) error[0] = '\0';
	return 0;
}
int ytmusic_browse_items(const char *browse_id, ytmusic_item_t *items, int limit, char *error,
						 size_t error_size) {
	(void)items;
	(void)limit;
	stub_browse_calls++;
	snprintf(stub_last_browse_id, sizeof(stub_last_browse_id), "%s", browse_id ? browse_id : "");
	if (error && error_size) error[0] = '\0';
	return 0;
}
int ytmusic_explore_sections(ytmusic_section_t *sections, int limit, char *error, size_t error_size) {
	(void)sections;
	(void)limit;
	stub_explore_calls++;
	if (error && error_size) error[0] = '\0';
	return 0;
}
bool ytmusic_audio_url(const char *video_id, char *url, size_t url_size, int *duration, char *title,
					   size_t title_size, char *artist, size_t artist_size, bool *relay_proxied,
					   char *error, size_t error_size) {
	(void)video_id;
	(void)url;
	(void)url_size;
	(void)duration;
	(void)title;
	(void)title_size;
	(void)artist;
	(void)artist_size;
	(void)relay_proxied;
	if (error && error_size) error[0] = '\0';
	return false;
}
bool ytmusic_relay_stream_url(const char *base, const char *video_id, long itag, const char *reported,
							  char *out, size_t out_size, bool *proxied) {
	(void)base;
	(void)video_id;
	(void)itag;
	(void)reported;
	(void)out;
	(void)out_size;
	(void)proxied;
	return false;
}
int ytmusic_sources(ytmusic_source_t *out, int limit) {
	if (out && limit > 0) {
		snprintf(out[0].value, sizeof(out[0].value), "auto");
		snprintf(out[0].label, sizeof(out[0].label), "ytmusic_source_auto");
	}
	return 1;
}
void ytmusic_source_active(char *out, size_t size) {
	if (out && size) snprintf(out, size, "auto");
}
bool ytmusic_source_select(const char *value) {
	(void)value;
	return true;
}
int ytmusic_instance_bases(char out[][YTMUSIC_SOURCE_MAX], int limit) {
	(void)limit;
	if (out) out[0][0] = '\0';
	return 0;
}
bool ytmusic_download_for_playback(const ytmusic_track_t *track, char *path, size_t path_size,
								   char *error, size_t error_size) {
	(void)track;
	(void)path;
	(void)path_size;
	if (error && error_size) error[0] = '\0';
	return false;
}
bool ytmusic_cached_track(const char *id, char *out, size_t out_size) {
	(void)id;
	(void)out;
	(void)out_size;
	return false;
}
bool ytmusic_stream_for_playback(const ytmusic_track_t *track, char *path, size_t path_size,
								 ytmusic_ready_cb ready, void *user, char *error, size_t error_size) {
	(void)track;
	(void)path;
	(void)path_size;
	(void)ready;
	(void)user;
	if (error && error_size) error[0] = '\0';
	return false;
}
bool ytmusic_cache_path_for(const char *id, char *out, size_t out_size) {
	if (!id || !out || out_size == 0) return false;
	snprintf(out, out_size, "/tmp/yt-%s.m4a", id);
	return true;
}
bool ytmusic_cache_whole(const char *path) {
	(void)path;
	return false;
}
bool ytmusic_cache_is_podcast_episode(const char *path) {
	(void)path;
	return false;
}
bool ytmusic_cache_write_sidecars(const ytmusic_track_t *track, const char *path) {
	(void)track;
	(void)path;
	return false;
}
bool ytmusic_cache_owns(const char *path) {
	(void)path;
	return false;
}
bool ytmusic_cache_track_id(const char *path, char *out, size_t out_size) {
	if (!path || !out || out_size == 0) return false;
	const char *slash = strrchr(path, '/');
	const char *base = slash ? slash + 1 : path;
	size_t len = strlen(base);
	if (len <= 4) return false;
	if (strcmp(base + len - 4, ".m4a") != 0) return false;
	size_t idlen = len - 4;
	if (idlen >= out_size) idlen = out_size - 1;
	memcpy(out, base, idlen);
	out[idlen] = '\0';
	return true;
}
void ytmusic_set_cache_root(const char *sd_root) { (void)sd_root; }
const char *ytmusic_cache_dir(void) { return "/tmp"; }
void ytmusic_cache_clear(void) {}
void ytmusic_download_progress(int *percent, bool *running) {
	if (percent) *percent = -1;
	if (running) *running = false;
}
int ytmusic_last_bitrate_kbps(void) { return 0; }
int ytmusic_regions(ytmusic_region_t *out, int limit) {
	if (out && limit > 0) {
		snprintf(out[0].region, sizeof(out[0].region), "US");
		snprintf(out[0].language, sizeof(out[0].language), "en");
		snprintf(out[0].label, sizeof(out[0].label), "United States, English rows");
	}
	return 1;
}
void ytmusic_region_active(char *region, size_t region_size, char *language, size_t language_size) {
	if (region && region_size) snprintf(region, region_size, "US");
	if (language && language_size) snprintf(language, language_size, "en");
}
bool ytmusic_region_select(const char *region, const char *language) {
	(void)region;
	(void)language;
	return true;
}
bool ytmusic_quality_high(void) { return stub_quality_high; }
void ytmusic_quality_set(bool high) { stub_quality_high = high; }
#pragma GCC diagnostic pop

/* ---- likes, played flags, sleep timer, addons, stream keeping ----------- */

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
void ytlikes_init(void) {}
int ytlikes_count(void) { return 0; }
const ytlike_t *ytlikes_at(int index) {
	(void)index;
	return NULL;
}
int ytlikes_snapshot(ytlike_t *out, int limit) {
	(void)out;
	(void)limit;
	return 0;
}
const ytlike_t *ytlikes_find(const char *id) {
	(void)id;
	return NULL;
}
bool ytlikes_contains(const char *id) {
	(void)id;
	return false;
}
bool ytlikes_add(const ytlike_t *like) {
	(void)like;
	return false;
}
bool ytlikes_remove(const char *id) {
	(void)id;
	return false;
}
bool ytlikes_toggle(const ytlike_t *like) {
	(void)like;
	return false;
}

void ytpodcastplayed_init(void) {}
bool ytpodcastplayed_get(const char *video_id) {
	(void)video_id;
	return false;
}
bool ytpodcastplayed_set(const char *video_id, bool played) {
	(void)video_id;
	(void)played;
	return true;
}

bool sleeptimer_enabled(sleeptimer_kind_t kind) {
	(void)kind;
	return false;
}
void sleeptimer_set_enabled(sleeptimer_kind_t kind, bool on) {
	(void)kind;
	(void)on;
}
int sleeptimer_minutes(sleeptimer_kind_t kind) {
	(void)kind;
	return 0;
}
void sleeptimer_set_minutes(sleeptimer_kind_t kind, int minutes) {
	(void)kind;
	(void)minutes;
}
void sleeptimer_note_playing(sleeptimer_kind_t kind) { (void)kind; }
bool sleeptimer_running(sleeptimer_kind_t kind) {
	(void)kind;
	return false;
}
bool sleeptimer_any_running(void) { return false; }

bool addons_enabled(const char *id) {
	(void)id;
	return false;
}

bool streamkeep_is_stream_track(const char *path) {
	(void)path;
	return false;
}
bool streamkeep_keep(const char *path, bool notify_result) {
	(void)path;
	(void)notify_result;
	return false;
}
bool streamkeep_busy(void) { return false; }
bool streamkeep_last_error(char *out, size_t out_size) {
	if (out && out_size) out[0] = '\0';
	return false;
}
#pragma GCC diagnostic pop

/* ---- the downloads list the corner button opens -------------------------- */

static char stub_dl_title[128];
void medialist_open_downloads(const char *title, const char *const *paths, const char *const *names,
							  const char *const *artists, int count) {
	(void)paths;
	(void)names;
	(void)artists;
	(void)count;
	snprintf(stub_dl_title, sizeof(stub_dl_title), "%s", title ? title : "");
}

// A tap starts its fetch on a worker thread and posts the landing back through
// gui_post: wait for the recorded call, then run what it posted here.
static void wait_for_browse_calls(int target) {
	for (int i = 0; i < 400 && stub_browse_calls < target; i++) {
		usleep(5000);
		pump_gui_posts();
		lv_timer_handler();
	}
	pump_gui_posts();
}

static void wait_for_explore_calls(int target) {
	for (int i = 0; i < 400 && stub_explore_calls < target; i++) {
		usleep(5000);
		pump_gui_posts();
		lv_timer_handler();
	}
	pump_gui_posts();
}

/* ---- widget-tree inspection helpers ------------------------------------- */

// No tag may reach the page as text: every caption is a key the language files
// answer for. The YouTube Music keys all begin with "ytmusic_", so the test
// checks the keys it knows.
static void assert_no_raw_ytmusic_keys(lv_obj_t *root, const char *lang_name) {
	if (!root) return;
	if (lv_obj_check_type(root, &lv_label_class)) {
		const char *txt = lv_label_get_text(root);
		if (txt && strncmp(txt, "ytmusic_", 8) == 0) {
			fprintf(stderr, "Untranslated key '%s' on screen in language '%s'\n", txt, lang_name);
			assert(!"raw translation key leaked to UI");
		}
	}
	uint32_t cnt = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < cnt; i++) {
		assert_no_raw_ytmusic_keys(lv_obj_get_child(root, (int32_t)i), lang_name);
	}
}

typedef struct {
	lv_obj_t *obj;
	lv_area_t area;
	const char *desc;
} leaf_box_t;

static bool areas_overlap(const lv_area_t *a, const lv_area_t *b) {
	return (a->x1 + 1 < b->x2) && (b->x1 + 1 < a->x2) && (a->y1 + 1 < b->y2) && (b->y1 + 1 < a->y2);
}

static void collect_card_leaves(lv_obj_t *node, leaf_box_t *out, int *count, int max) {
	if (!node || lv_obj_is_hidden(node) || *count >= max) return;
	if (lv_obj_check_type(node, &lv_label_class)) {
		const char *txt = lv_label_get_text(node);
		if (txt && txt[0]) {
			lv_area_t a;
			lv_obj_get_coords(node, &a);
			a.x1 += lv_obj_get_style_pad_left(node, LV_PART_MAIN);
			a.x2 -= lv_obj_get_style_pad_right(node, LV_PART_MAIN);
			a.y1 += lv_obj_get_style_pad_top(node, LV_PART_MAIN);
			a.y2 -= lv_obj_get_style_pad_bottom(node, LV_PART_MAIN);
			out[*count].area = a;
			out[*count].obj = node;
			out[*count].desc = txt;
			(*count)++;
		}
		return;
	}
	if (lv_obj_check_type(node, &lv_image_class)) {
		lv_obj_get_coords(node, &out[*count].area);
		out[*count].obj = node;
		out[*count].desc = "<icon>";
		(*count)++;
		return;
	}
	uint32_t n = lv_obj_get_child_count(node);
	for (uint32_t i = 0; i < n; i++) {
		collect_card_leaves(lv_obj_get_child(node, (int32_t)i), out, count, max);
	}
}

// The card container: the one child of the screen that is neither the heading
// nor a corner button, and that carries children of its own. The page keeps a
// second, empty one for the states without tiles, so an empty container is
// never mistaken for the page's body.
static lv_obj_t *screen_container(lv_obj_t *screen) {
	lv_obj_t *title = settingsrow_page_title(screen);
	uint32_t top_cnt = lv_obj_get_child_count(screen);
	for (uint32_t i = 0; i < top_cnt; i++) {
		lv_obj_t *ch = lv_obj_get_child(screen, (int32_t)i);
		if (ch != title && !lv_obj_check_type(ch, &lv_button_class) && lv_obj_get_child_count(ch) > 0) {
			return ch;
		}
	}
	return NULL;
}

static void assert_screen_no_overlaps(lv_obj_t *screen, const char *screen_name, const char *lang_name,
									  int theme_kind) {
	assert(screen != NULL);
	lv_obj_update_layout(screen);

	// 1. Page heading must stay within horizontal screen bounds and never collide with corner buttons.
	lv_obj_t *title = settingsrow_page_title(screen);
	if (title && !lv_obj_is_hidden(title)) {
		lv_area_t ta;
		lv_obj_get_coords(title, &ta);
		if (ta.x1 < 0 || ta.x2 > bp_screen_w() + 1) {
			fprintf(stderr, "[%s / %s / theme %d] page title '%s' overflows screen [%d..%d]\n", screen_name,
					lang_name, theme_kind, lv_label_get_text(title), (int)ta.x1, (int)ta.x2);
			assert(!"page title horizontal overflow");
		}
		uint32_t sc_cnt = lv_obj_get_child_count(screen);
		for (uint32_t i = 0; i < sc_cnt; i++) {
			lv_obj_t *ch = lv_obj_get_child(screen, (int32_t)i);
			if (ch == title || lv_obj_is_hidden(ch) || !lv_obj_check_type(ch, &lv_button_class)) continue;
			lv_area_t ba;
			lv_obj_get_coords(ch, &ba);
			if (areas_overlap(&ta, &ba)) {
				fprintf(stderr,
						"[%s / %s / theme %d] page title '%s' [%d,%d..%d,%d] overlaps corner button "
						"[%d,%d..%d,%d]\n",
						screen_name, lang_name, theme_kind, lv_label_get_text(title), (int)ta.x1, (int)ta.y1,
						(int)ta.x2, (int)ta.y2, (int)ba.x1, (int)ba.y1, (int)ba.x2, (int)ba.y2);
				assert(!"page title overlaps corner button");
			}
		}
	}

	// 2. Every card must keep its picture and its caption inside itself, and the
	// two must never overlap each other or a neighbour.
	lv_obj_t *container = screen_container(screen);
	if (!container) return;

	uint32_t card_cnt = lv_obj_get_child_count(container);
	for (uint32_t r = 0; r < card_cnt; r++) {
		lv_obj_t *card = lv_obj_get_child(container, (int32_t)r);
		// A settings row's explanatory note is a loose label in the container
		// rather than a card, so it is not one of these.
		if (!card || lv_obj_is_hidden(card) || lv_obj_check_type(card, &lv_label_class)) continue;
		lv_area_t ca;
		lv_obj_get_coords(card, &ca);
		if (ca.x1 < 0 || ca.x2 > bp_screen_w() + 1) {
			fprintf(stderr, "[%s / %s / theme %d] card %u overflows 240px screen [%d..%d]\n", screen_name,
					lang_name, theme_kind, (unsigned)r, (int)ca.x1, (int)ca.x2);
			assert(!"card horizontal overflow");
		}

		leaf_box_t leaves[32];
		int lcount = 0;
		collect_card_leaves(card, leaves, &lcount, 32);
		for (int i = 0; i < lcount; i++) {
			if (leaves[i].area.x1 < ca.x1 - 1 || leaves[i].area.x2 > ca.x2 + 1 ||
				leaves[i].area.y1 < ca.y1 - 1 || leaves[i].area.y2 > ca.y2 + 1) {
				fprintf(stderr,
						"[%s / %s / theme %d] card %u child '%s' [%d,%d..%d,%d] overflows card "
						"[%d,%d..%d,%d]\n",
						screen_name, lang_name, theme_kind, (unsigned)r, leaves[i].desc, (int)leaves[i].area.x1,
						(int)leaves[i].area.y1, (int)leaves[i].area.x2, (int)leaves[i].area.y2, (int)ca.x1,
						(int)ca.y1, (int)ca.x2, (int)ca.y2);
				assert(!"child overflows card bounds");
			}
			for (int j = i + 1; j < lcount; j++) {
				if (areas_overlap(&leaves[i].area, &leaves[j].area)) {
					fprintf(stderr,
							"[%s / %s / theme %d] card %u OVERLAP: '%s' [%d,%d..%d,%d] vs '%s' "
							"[%d,%d..%d,%d]\n",
							screen_name, lang_name, theme_kind, (unsigned)r, leaves[i].desc,
							(int)leaves[i].area.x1, (int)leaves[i].area.y1, (int)leaves[i].area.x2,
						(int)leaves[i].area.y2, leaves[j].desc, (int)leaves[j].area.x1,
						(int)leaves[j].area.y1, (int)leaves[j].area.x2,
						(int)leaves[j].area.y2);
					assert(!"overlapping widgets inside card");
				}
			}
		}
	}
}

static bool tree_has_visible_image(lv_obj_t *root, const lv_image_dsc_t *glyph) {
	if (!root || lv_obj_is_hidden(root)) return false;
	if (lv_obj_check_type(root, &lv_image_class) && lv_image_get_src(root) == glyph) {
		return true;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		if (tree_has_visible_image(lv_obj_get_child(root, (int32_t)i), glyph)) return true;
	}
	return false;
}

static lv_obj_t *find_clickable_with_label(lv_obj_t *root, const char *needle) {
	if (!root || lv_obj_is_hidden(root) || lv_obj_has_state(root, LV_STATE_DISABLED)) return NULL;
	if (lv_obj_check_type(root, &lv_label_class)) {
		const char *txt = lv_label_get_text(root);
		if (txt && strcmp(txt, needle) == 0) {
			lv_obj_t *cur = root;
			while (cur && lv_obj_get_parent(cur) != NULL && !lv_obj_is_clickable(cur)) {
				cur = lv_obj_get_parent(cur);
			}
			if (cur && lv_obj_get_parent(cur) != NULL && lv_obj_is_clickable(cur)) return cur;
		}
	}
	uint32_t cnt = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < cnt; i++) {
		lv_obj_t *hit = find_clickable_with_label(lv_obj_get_child(root, (int32_t)i), needle);
		if (hit) return hit;
	}
	return NULL;
}

static lv_obj_t *find_label_by_text(lv_obj_t *root, const char *text) {
	if (lv_obj_check_type(root, &lv_label_class) && strcmp(lv_label_get_text(root), text) == 0) {
		return root;
	}
	uint32_t cnt = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < cnt; i++) {
		lv_obj_t *hit = find_label_by_text(lv_obj_get_child(root, (int32_t)i), text);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static int unlink_cb(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
	(void)sb;
	(void)typeflag;
	(void)ftwbuf;
	return remove(fpath);
}

static void dummy_flush_cb(lv_display_t *d, const lv_area_t *area, uint8_t *px_map) {
	(void)area;
	(void)px_map;
	lv_display_flush_ready(d);
}

static const char *const HOME_KEYS[] = {
	"ytmusic_explore",
	"ytmusic_charts",
	"ytmusic_favourites",
	"ytmusic_podcasts",
};

int main(int argc, char **argv) {
	assert(argc >= 2 && "usage: test_ytmusic_pages <lang_dir>");
	const char *lang_dir = argv[1];

	char tmp[] = "/tmp/sonix-ytmusic-ui-XXXXXX";
	assert(mkdtemp(tmp) != NULL);
	snprintf(card_root_buf, sizeof(card_root_buf), "%s/card", tmp);
	assert(mkdir(card_root_buf, 0700) == 0);
	char cfg_file[512];
	snprintf(cfg_file, sizeof(cfg_file), "%s/device_config.ini", tmp);
	(void)config_init(cfg_file);
	config_set("ui", "language", "English");
	lang_init(lang_dir);

	init_fonts();
	lv_init();
	gui_config_t cfg = {bp_screen_w(), bp_screen_h(), bp_padding(), bp_status_bar_h(), card_root_buf};
	lv_display_t *disp = lv_display_create(cfg.screen_width, cfg.screen_height);
	static uint8_t draw_buf[240 * 32 * 4];
	lv_display_set_flush_cb(disp, dummy_flush_cb);
	lv_display_set_buffers(disp, draw_buf, NULL, sizeof(draw_buf), LV_DISPLAY_RENDER_MODE_PARTIAL);
	theme_init();
	popover_init();
	player_screen = lv_obj_create(NULL);
	// gui.c creates these screens before it inits the page; the test stands in
	// for it. The page creates its own home screen in its init.
	wifisettings_screen = lv_obj_create(NULL);

	// The pictures are rendered at exactly the size the cards draw them, so the
	// page never asks LVGL to resample one.
	assert(icon_menu_yt_explore.header.w == 48 && icon_menu_yt_explore.header.h == 48);
	assert(icon_menu_yt_charts.header.w == 48 && icon_menu_yt_charts.header.h == 48);
	assert(icon_menu_yt_favourites.header.w == 48 && icon_menu_yt_favourites.header.h == 48);
	assert(icon_menu_yt_podcasts.header.w == 48 && icon_menu_yt_podcasts.header.h == 48);
	assert(icon_yt_explore_glyph.header.w == 40 && icon_yt_explore_glyph.header.h == 40);
	assert(icon_yt_charts_glyph.header.w == 40 && icon_yt_charts_glyph.header.h == 40);
	assert(icon_yt_favourites_glyph.header.w == 40 && icon_yt_favourites_glyph.header.h == 40);
	assert(icon_yt_podcasts_glyph.header.w == 40 && icon_yt_podcasts_glyph.header.h == 40);

	ytmusicpage_init(&cfg);
	extern lv_obj_t *ytmusic_screen;
	assert(ytmusic_screen != NULL);
	switch_screen(ytmusic_screen);
	lv_timer_handler();
	lv_obj_update_layout(ytmusic_screen);

	// 1. Four tiles, two by two, each carrying its own destination.
	lv_obj_t *grid = screen_container(ytmusic_screen);
	assert(grid != NULL);
	assert(lv_obj_get_child_count(grid) == 4);
	for (int i = 0; i < 4; i++) {
		assert(find_clickable_with_label(ytmusic_screen, tr(HOME_KEYS[i])) != NULL);
	}

	// Nothing to scroll to: the grid is sized from the space under the heading,
	// and the page body the other states use takes no space at all.
	assert(lv_obj_get_scroll_top(grid) == 0);
	assert(lv_obj_get_scroll_bottom(grid) == 0);
	assert(lv_obj_get_scroll_left(grid) == 0);
	assert(lv_obj_get_scroll_right(grid) == 0);

	// Every caption is given two lines, which is what keeps "Top songs" whole
	// instead of an ellipsis after the first line.
	for (int i = 0; i < 4; i++) {
		lv_obj_t *tile = lv_obj_get_child(grid, i);
		lv_obj_t *label = lv_obj_get_child(tile, 1);
		assert(label != NULL);
		assert(lv_obj_get_height(label) >= 2 * lv_font_get_line_height(bp_tile_label_font()));
	}

	// 2. Dark and Light show the illustrations; the flat themes show the glyph
	// in their own accent instead.
	static const lv_image_dsc_t *const ART[4] = {&icon_menu_yt_explore, &icon_menu_yt_charts,
												 &icon_menu_yt_favourites, &icon_menu_yt_podcasts};
	static const lv_image_dsc_t *const GLYPHS[4] = {&icon_yt_explore_glyph, &icon_yt_charts_glyph,
													&icon_yt_favourites_glyph, &icon_yt_podcasts_glyph};
	theme_set_kind(THEME_KIND_DARK);
	lv_obj_update_layout(ytmusic_screen);
	for (int i = 0; i < 4; i++) {
		assert(tree_has_visible_image(ytmusic_screen, ART[i]));
		assert(!tree_has_visible_image(ytmusic_screen, GLYPHS[i]));
	}
	theme_set_kind(THEME_KIND_AMBER_ON_BLACK);
	lv_obj_update_layout(ytmusic_screen);
	for (int i = 0; i < 4; i++) {
		assert(tree_has_visible_image(ytmusic_screen, GLYPHS[i]));
		assert(!tree_has_visible_image(ytmusic_screen, ART[i]));
	}
	theme_set_kind(THEME_KIND_DARK);
	lv_obj_update_layout(ytmusic_screen);

	// 3. Tapping a tile still goes where the row used to: Top songs asks the
	// charts page for, Explore asks the client for its carousels, and the
	// Favourites tile -- with an account session attached, as a signed-in
	// player has one -- asks the liked-songs page for.
	stub_browse_calls = 0;
	stub_explore_calls = 0;
	stub_last_browse_id[0] = '\0';
	lv_obj_send_event(find_clickable_with_label(ytmusic_screen, tr("ytmusic_charts")),
					  LV_EVENT_CLICKED, NULL);
	wait_for_browse_calls(1);
	assert(strcmp(stub_last_browse_id, "FEmusic_charts") == 0);
	lv_obj_send_event(find_clickable_with_label(ytmusic_screen, tr("ytmusic_explore")),
					  LV_EVENT_CLICKED, NULL);
	wait_for_explore_calls(1);
	stub_session_attached = true;
	lv_obj_send_event(find_clickable_with_label(ytmusic_screen, tr("ytmusic_favourites")),
					  LV_EVENT_CLICKED, NULL);
	wait_for_browse_calls(2);
	assert(strcmp(stub_last_browse_id, "VLLM") == 0);
	stub_session_attached = false;
	lv_screen_load(ytmusic_screen);
	lv_obj_update_layout(ytmusic_screen);

	// 4. Not configured, the cards give way to the notice: a grid of
	// destinations nothing can open is worse than the one sentence that
	// says what is missing.
	stub_configured = false;
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(ytmusic_screen);
	assert(lv_obj_is_hidden(grid));
	assert(find_label_by_text(ytmusic_screen, tr("api_keys_unavailable")) != NULL);
	assert(find_clickable_with_label(ytmusic_screen, tr(HOME_KEYS[0])) == NULL);
	stub_configured = true;

	// 5. With no network the tiles would lead nowhere, so the notice and the
	// Wi-Fi row take their place.
	stub_connected = false;
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(ytmusic_screen);
	assert(lv_obj_is_hidden(grid));
	assert(find_clickable_with_label(ytmusic_screen, tr("wi_fi_settings")) != NULL);
	assert(find_clickable_with_label(ytmusic_screen, tr(HOME_KEYS[0])) == NULL);
	// The notice leads the page from the top of the panel, where the tiles
	// would start -- not floating in the middle of an empty page.
	lv_obj_t *notice = find_label_by_text(ytmusic_screen, tr("enable_wi_fi_first"));
	assert(notice != NULL);
	lv_area_t notice_area;
	lv_obj_get_coords(notice, &notice_area);
	assert(notice_area.y1 < (int32_t)cfg.screen_height / 3);
	stub_connected = true;

	// 6. Ready again: the tiles come back and the row goes away.
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(ytmusic_screen);
	assert(!lv_obj_is_hidden(grid));
	assert(find_clickable_with_label(ytmusic_screen, tr("wi_fi_settings")) == NULL);
	assert(find_clickable_with_label(ytmusic_screen, tr(HOME_KEYS[0])) != NULL);

	// 7. The arrangement still governs the tiles: hidden ones leave the grid
	// and the rest follow the saved order, as they followed it as rows.
	config_set("ytmusic", "home_hidden", "1");
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(ytmusic_screen);
	assert(lv_obj_get_child_count(grid) == 3);
	assert(find_clickable_with_label(ytmusic_screen, tr("ytmusic_charts")) == NULL);
	assert(find_clickable_with_label(ytmusic_screen, tr("ytmusic_explore")) != NULL);
	assert(find_clickable_with_label(ytmusic_screen, tr("ytmusic_favourites")) != NULL);
	assert(find_clickable_with_label(ytmusic_screen, tr("ytmusic_podcasts")) != NULL);
	// The three tiles still fill the panel: no scrolling either.
	assert(lv_obj_get_scroll_bottom(grid) == 0);
	config_set("ytmusic", "home_hidden", "");
	config_set("ytmusic", "home_order", "2,0,1,3");
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(ytmusic_screen);
	assert(lv_obj_get_child_count(grid) == 4);
	{
		lv_obj_t *first = lv_obj_get_child(grid, 0);
		lv_obj_t *caption = first ? lv_obj_get_child(first, 1) : NULL;
		assert(caption != NULL);
		assert(strcmp(lv_label_get_text(caption), tr("ytmusic_favourites")) == 0);
	}
	config_set("ytmusic", "home_order", "");
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(ytmusic_screen);
	assert(lv_obj_get_child_count(grid) == 4);

	// 8. Sweep all 13 shipped languages and all 5 built-in themes across the
	// home page, asserting BOTH zero raw translation keys AND zero overlaps.
	static const char *const LANGS[] = {
		"Deutsch",  "English",   "Español", "Français", "Italiano", "Japanese",
		"Nederlands", "Polski", "Português BR", "Russian", "Ukrainian", "Korean", "Vietnamese",
	};
	for (size_t li = 0; li < sizeof(LANGS) / sizeof(LANGS[0]); li++) {
		assert(lang_set(LANGS[li]));
		for (int tk = 0; tk < THEME_KIND_COUNT; tk++) {
			theme_set_kind((theme_kind_t)tk);
			lv_screen_load(ytmusic_screen);
			lv_obj_update_layout(ytmusic_screen);
			assert_no_raw_ytmusic_keys(ytmusic_screen, LANGS[li]);
			assert_screen_no_overlaps(ytmusic_screen, "ytmusic_home", LANGS[li], tk);
			assert(lv_obj_get_scroll_bottom(grid) == 0);
			assert(lv_obj_get_child_count(grid) == 4);
			for (int i = 0; i < 4; i++) {
				// Every card is still a destination, and its caption is still
				// a translation rather than a tag. How much of a long word
				// the two lines can hold is the grid's business (see
				// gridpage.c): a caption that does not fit ends in an
				// ellipsis, as it does on the pages this one follows.
				lv_obj_t *tile = lv_obj_get_child(grid, i);
				assert(tile != NULL && lv_obj_is_clickable(tile));
				lv_obj_t *caption = lv_obj_get_child(tile, 1);
				assert(caption != NULL);
				assert(lv_label_get_text(caption) != NULL && lv_label_get_text(caption)[0] != '\0');
			}
		}
	}
	// The notice has to fit the panel too, in its longest translation.
	assert(lang_set("Deutsch"));
	theme_set_kind(THEME_KIND_DARK);
	stub_connected = false;
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(ytmusic_screen);
	assert_screen_no_overlaps(ytmusic_screen, "ytmusic_home_offline", "Deutsch", THEME_KIND_DARK);
	stub_connected = true;
	lv_obj_send_event(ytmusic_screen, LV_EVENT_SCREEN_LOADED, NULL);

	assert(lang_set("English"));
	theme_set_kind(THEME_KIND_DARK);

	// 9. The corner buttons: settings, downloads and search (only while the
	// page is configured and connected), as on the other streaming pages.
	{
		lv_obj_t *settings_btn = NULL;
		lv_obj_t *downloads_btn = NULL;
		lv_obj_t *search_btn = NULL;
		uint32_t top_cnt = lv_obj_get_child_count(ytmusic_screen);
		for (uint32_t i = 0; i < top_cnt; i++) {
			lv_obj_t *ch = lv_obj_get_child(ytmusic_screen, (int32_t)i);
			if (!lv_obj_check_type(ch, &lv_button_class) || lv_obj_is_hidden(ch)) continue;
			if (tree_has_visible_image(ch, &icon_music_settings)) settings_btn = ch;
			if (tree_has_visible_image(ch, &icon_import)) downloads_btn = ch;
			if (tree_has_visible_image(ch, &icon_search)) search_btn = ch;
		}
		assert(settings_btn != NULL);
		assert(downloads_btn != NULL);
		assert(search_btn != NULL);
		// Tapping downloads opens the downloaded-tracks list, over whatever
		// the card's YouTube Music folder holds: one song, so the tap has
		// something to list.
		{
			char dl_music[640];
			char dl_dir[680];
			char dl_file[720];
			snprintf(dl_music, sizeof(dl_music), "%s/Music", card_root_buf);
			snprintf(dl_dir, sizeof(dl_dir), "%s/YouTube Music", dl_music);
			snprintf(dl_file, sizeof(dl_file), "%s/Test Song.m4a", dl_dir);
			assert(mkdir(dl_music, 0700) == 0 || errno == EEXIST);
			assert(mkdir(dl_dir, 0700) == 0 || errno == EEXIST);
			FILE *song = fopen(dl_file, "w");
			assert(song != NULL);
			fputs("not really audio", song);
			assert(fclose(song) == 0);
		}
		lv_obj_send_event(downloads_btn, LV_EVENT_CLICKED, NULL);
		assert(strcmp(stub_dl_title, tr("downloaded")) == 0);
	}

	(void)busy_toasts;
	(void)popup_calls;
	(void)confirm_calls;

	// The temporary directory goes away with the test.
	{
		char cleanup_cmd[640];
		snprintf(cleanup_cmd, sizeof(cleanup_cmd), "rm -rf %s", tmp);
		(void)system(cleanup_cmd);
	}
	(void)unlink_cb;
	return 0;
}
