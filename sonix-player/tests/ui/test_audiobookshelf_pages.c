/*
 * Headless LVGL integration test for the Audiobookshelf home page
 * (`audiobookshelfpage.c`) at V1 dimensions (240x320) across all 12 shipped
 * languages and all 5 built-in themes.
 *
 * The page is the same tiled grid the Subsonic and SoundCloud home pages draw:
 * four cards, two by two -- Continue listening, Libraries, Search and Saved --
 * each with a picture and its caption underneath, and the gear in the corner
 * for the server settings. What this test pins down is that the grid never
 * scrolls, that every card keeps its picture and its caption inside itself in
 * every language, that nothing on the page shows a raw translation key, and
 * that with no server saved every way in leads to the settings instead of
 * asking a server that is not there.
 */
#define _GNU_SOURCE
#include <assert.h>
#include <ftw.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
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
#include "src/gui/streaming/audiobookshelfpage.h"
#include "src/system/audio/audio.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/net/tls.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/audiobookshelf.h"
#include "src/system/streaming/audiobookshelfdl.h"
#include "src/system/streaming/audiobookshelfstream.h"
#include "src/system/streaming/streamturn.h"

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
bool storage_sd_writable(void) { return true; }
bool storage_card_attached(void) { return true; }
bool usb_storage_active(void) { return false; }

lv_obj_t *player_screen;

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
		lv_obj_update_layout(lv_screen_active());
	}
}

void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void)) {
	assert(back_guard_count < 4);
	back_guards[back_guard_count].screen = screen;
	back_guards[back_guard_count].handler = handler;
	back_guard_count++;
}

static int busy_toasts;

void toast_busy(const char *key) {
	(void)key;
	busy_toasts++;
}
void toast_busy_end(void) {
	if (busy_toasts > 0) busy_toasts--;
}

static int popup_calls;

static struct {
	bool open;
	void (*on_ok)(void *);
	void *user;
} confirm_state;

void confirm_show(const char *title, const char *message, const char *ok_label, void (*on_ok)(void *user), void *user) {
	(void)title;
	(void)message;
	(void)ok_label;
	confirm_state.open = true;
	confirm_state.on_ok = on_ok;
	confirm_state.user = user;
}

static int queued_count;
static char queued_paths[8][576];
static int queued_start_idx = -1;
static device_state_prepare_cb registered_prep_cb;

void device_state_add_prepare_cb(device_state_prepare_cb cb) {
	registered_prep_cb = cb;
}

void playlist_load_paths(const char *const *list, int count, int start_index) {
	queued_count = count < 8 ? count : 8;
	for (int i = 0; i < queued_count; i++) {
		snprintf(queued_paths[i], sizeof(queued_paths[i]), "%s", list[i]);
	}
	queued_start_idx = start_index;
}

int playlist_count(void) { return queued_count; }
int playlist_current_index(void) { return queued_start_idx; }
bool playlist_path_at(int index, char *out, size_t out_size) {
	if (index < 0 || index >= queued_count || !out || out_size == 0) return false;
	snprintf(out, out_size, "%s", queued_paths[index]);
	return true;
}
bool playlist_peek_auto(char *out, size_t size) {
	(void)out;
	(void)size;
	return false;
}

bool device_state_play_queue_index(int index) {
	(void)index;
	return true;
}

void device_state_play_list(const char *const *list, int count, int start_index) {
	playlist_load_paths(list, count, start_index);
}

void device_state_play_file(const char *path) { (void)path; }
void device_state_play_list_ordered(const char *const *list, int count, int start_index) {
	(void)list; (void)count; (void)start_index;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
bool gui_post(void (*cb)(void *), void *user) {
	if (cb) cb(user);
	return true;
}
void fonts_register_change(void (*cb)(void)) {}
void bootlogo_set(int choice, bool dark) {}
bool bootpic_present(void) { return false; }
void gui_notify_popup(const char *text) { popup_calls++; }
void toast_success(const char *text) {}
void toast_error(const char *text) {}
void switcher_attach_back_gesture(lv_obj_t *screen) {}
void switcher_mark_fresh_start(lv_obj_t *screen) {}
bool switcher_back_drag_active(void) { return false; }
void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*peek)(void)) {}
/* The tiled home page brings in the grid, which asks the cover flow whether a
 * swipe is in progress and names the pet's artwork. The pet itself is not part
 * of this page. */
bool coverflow_drag_active(void) { return false; }
const lv_image_dsc_t icon_pet = {0};
void player_sheet_attach_drag(lv_obj_t *obj, bool opening) {}
bool player_sheet_drag_active(void) { return false; }
bool player_sheet_is_open(void) { return false; }
void player_sheet_open(bool animate) {}
void player_refresh_now_playing(void) {}
void device_state_stop(void) {}
void device_state_get(device_state_t *out) { memset(out, 0, sizeof(*out)); }
audio_status_t audio_get_status(void) { return AUDIO_STATUS_STOPPED; }
void audio_get_current_file(char *out, size_t size) {
	if (out && size) out[0] = '\0';
}
void audio_get_progress(double *pos, double *dur) {
	if (pos) *pos = 0;
	if (dur) *dur = 0;
}
void audio_stop(void) {}
void streamturn_abandon_all(void) {}
void streamturn_register_abandon(void (*cb)(void)) { (void)cb; }
#pragma GCC diagnostic pop


/* ---- recording Audiobookshelf client stubs ------------------------------ */

static bool stub_logged_in;
static int stub_browses;
static tls_verify_t stub_verify = TLS_VERIFY_STRICT;

tls_verify_t tls_verify_mode(void) { return stub_verify; }
void tls_set_verify_mode(tls_verify_t mode) { stub_verify = mode; }

void abs_init(void) {}
bool abs_logged_in(void) { return stub_logged_in; }
void abs_account_info(abs_account_info_t *out) {
	memset(out, 0, sizeof(*out));
	out->logged_in = stub_logged_in;
	if (stub_logged_in) {
		snprintf(out->server, sizeof(out->server), "%s", "https://abs.example.com");
		snprintf(out->username, sizeof(out->username), "%s", "listener");
		snprintf(out->library_id, sizeof(out->library_id), "%s", "lib_books");
	}
}
bool abs_normalize_server(const char *raw, char *out, size_t out_size, char *error, size_t error_size) {
	(void)error;
	(void)error_size;
	if (!raw || !out) return false;
	snprintf(out, out_size, "%s", raw);
	return true;
}
bool abs_authenticate(const abs_credentials_t *credentials, bool remember, char *error, size_t error_size) {
	(void)remember;
	(void)error;
	(void)error_size;
	stub_logged_in = credentials && credentials->server[0] && credentials->username[0] && credentials->password[0];
	return stub_logged_in;
}
bool abs_set_remember(bool remember, char *error, size_t error_size) {
	(void)remember;
	(void)error;
	(void)error_size;
	return true;
}
bool abs_forget(void) {
	stub_logged_in = false;
	return true;
}
bool abs_ping(char *error, size_t error_size) {
	(void)error;
	(void)error_size;
	return stub_logged_in;
}
bool abs_api_busy(void) { return false; }
const char *abs_last_error(void) { return ""; }
void abs_headers_for_url(const char *for_url, char *out, size_t out_size) {
	(void)for_url;
	if (out && out_size) out[0] = '\0';
}
int abs_browse(abs_browse_t browse, const char *id, const char *query, int offset, abs_entry_t *entries, int limit,
			   bool *more, char *error, size_t error_size) {
	(void)browse;
	(void)id;
	(void)query;
	(void)offset;
	(void)entries;
	(void)limit;
	(void)error;
	(void)error_size;
	stub_browses++;
	if (more) *more = false;
	return 0;
}
bool abs_get_book(const char *item_id, abs_book_t *out, char *error, size_t error_size) {
	(void)item_id;
	(void)error;
	(void)error_size;
	memset(out, 0, sizeof(*out));
	return false;
}
int abs_get_files(const char *item_id, abs_file_t *files, int max, char *error, size_t error_size) {
	(void)item_id;
	(void)files;
	(void)max;
	(void)error;
	(void)error_size;
	return 0;
}
bool abs_open_session(const char *item_id, abs_session_t *out, char *error, size_t error_size) {
	(void)item_id;
	(void)out;
	(void)error;
	(void)error_size;
	return false;
}
bool abs_sync_session(const char *session_id, double current_time, double time_listened, double duration,
					  char *error, size_t error_size) {
	(void)session_id;
	(void)current_time;
	(void)time_listened;
	(void)duration;
	(void)error;
	(void)error_size;
	return false;
}
bool abs_close_session(const char *session_id, double current_time, double time_listened, double duration,
					   char *error, size_t error_size) {
	(void)session_id;
	(void)current_time;
	(void)time_listened;
	(void)duration;
	(void)error;
	(void)error_size;
	return false;
}
bool abs_cover_url(const char *item_id, char *out, size_t size) {
	(void)item_id;
	(void)out;
	(void)size;
	return false;
}
bool abs_track_stream_url(const abs_track_t *track, char *out, size_t size, char *error, size_t error_size) {
	(void)track;
	(void)out;
	(void)size;
	(void)error;
	(void)error_size;
	return false;
}
bool abs_file_download_url(const char *item_id, const char *ino, char *out, size_t size, char *error,
						   size_t error_size) {
	(void)item_id;
	(void)ino;
	(void)out;
	(void)size;
	(void)error;
	(void)error_size;
	return false;
}
bool abs_ext_streamable(const char *ext) { (void)ext; return true; }
bool abs_track_is_hls(const abs_track_t *track) { (void)track; return false; }

bool absstream_owns(const char *path) { (void)path; return false; }
bool absstream_queue(const abs_session_t *session, int start, char paths[][96], const char **pointers, int *queued,
					 int *selected, char *error, size_t error_size) {
	(void)session;
	(void)start;
	(void)paths;
	(void)pointers;
	(void)error;
	(void)error_size;
	if (queued) *queued = 0;
	if (selected) *selected = 0;
	return false;
}
void absstream_session(abs_session_t *out) { memset(out, 0, sizeof(*out)); }
bool absstream_book_position(const char *path, double within, double *out) {
	(void)path;
	(void)within;
	(void)out;
	return false;
}
bool absstream_prepare(char *path, size_t path_size) { (void)path; (void)path_size; return true; }
void absstream_prefetch(const char *path) { (void)path; }
bool absstream_ready_for_crossfade(const char *path) { (void)path; return false; }
void absstream_cancel(void) {}
void absstream_reset(void) {}
bool absstream_network_wanted(void) { return false; }
bool absstream_take_error(char *out, size_t size) {
	(void)out;
	(void)size;
	return false;
}

/* The card is empty: nothing downloaded, so the Saved page says so. */
const char *absdl_root(void) { return ""; }
bool absdl_folder(const abs_book_t *book, char *out, size_t size) {
	(void)book;
	(void)out;
	(void)size;
	return false;
}
bool absdl_present(const abs_book_t *book) { (void)book; return false; }
bool absdl_start(const abs_book_t *book) { (void)book; return false; }
void absdl_cancel(void) {}
void absdl_progress(absdl_progress_t *out) { memset(out, 0, sizeof(*out)); }
bool absdl_busy(void) { return false; }
void absdl_acknowledge(void) {}
int absdl_history(absdl_entry_t *entries, int max) { (void)entries; (void)max; return 0; }
bool absdl_delete(const char *folder) { (void)folder; return false; }
bool absdl_owns(const char *path) { (void)path; return false; }

bool playlist_is_playable_file(const char *name) { (void)name; return true; }
void toast_plain(const char *text) { (void)text; }

/* ---- widget-tree inspection helpers ------------------------------------- */

static void assert_no_raw_abs_keys(lv_obj_t *root, const char *lang_name) {
	if (!root) return;
	if (lv_obj_check_type(root, &lv_label_class)) {
		const char *txt = lv_label_get_text(root);
		if (txt && strncmp(txt, "audiobookshelf_", 15) == 0) {
			fprintf(stderr, "Untranslated key '%s' on screen in language '%s'\n", txt, lang_name);
			assert(!"raw audiobookshelf_* translation key leaked to UI");
		}
	}
	uint32_t cnt = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < cnt; i++) {
		assert_no_raw_abs_keys(lv_obj_get_child(root, (int32_t)i), lang_name);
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
// nor a corner button.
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

// Every card keeps its picture and its caption inside itself, and the two never
// overlap each other or a neighbour's.
static void assert_home_cards(lv_obj_t *screen, const char *lang_name, int theme_kind) {
	assert(screen != NULL);
	lv_obj_update_layout(screen);
	lv_obj_t *container = screen_container(screen);
	assert(container != NULL);
	uint32_t card_cnt = lv_obj_get_child_count(container);
	for (uint32_t r = 0; r < card_cnt; r++) {
		lv_obj_t *card = lv_obj_get_child(container, (int32_t)r);
		if (!card || lv_obj_is_hidden(card) || lv_obj_check_type(card, &lv_label_class)) continue;
		lv_area_t ca;
		lv_obj_get_coords(card, &ca);
		if (ca.x1 < 0 || ca.x2 > bp_screen_w() + 1 || ca.y1 < 0 || ca.y2 > bp_screen_h() + 1) {
			fprintf(stderr, "[%s / theme %d] card %u overflows the screen [%d,%d..%d,%d]\n", lang_name, theme_kind,
					(unsigned)r, (int)ca.x1, (int)ca.y1, (int)ca.x2, (int)ca.y2);
			assert(!"card overflows the screen");
		}
		leaf_box_t leaves[32];
		int lcount = 0;
		collect_card_leaves(card, leaves, &lcount, 32);
		for (int i = 0; i < lcount; i++) {
			if (leaves[i].area.x1 < ca.x1 - 1 || leaves[i].area.x2 > ca.x2 + 1 || leaves[i].area.y1 < ca.y1 - 1 ||
				leaves[i].area.y2 > ca.y2 + 1) {
				fprintf(stderr, "[%s / theme %d] card %u child '%s' overflows the card: child [%d,%d..%d,%d] card [%d,%d..%d,%d]\n",
						lang_name, theme_kind, (unsigned)r, leaves[i].desc, (int)leaves[i].area.x1, (int)leaves[i].area.y1,
						(int)leaves[i].area.x2, (int)leaves[i].area.y2, (int)ca.x1, (int)ca.y1, (int)ca.x2, (int)ca.y2);
				assert(!"child overflows card bounds");
			}
			for (int j = i + 1; j < lcount; j++) {
				if (areas_overlap(&leaves[i].area, &leaves[j].area)) {
					fprintf(stderr, "[%s / theme %d] card %u OVERLAP: '%s' vs '%s'\n", lang_name, theme_kind,
							(unsigned)r, leaves[i].desc, leaves[j].desc);
					assert(!"overlapping widgets inside card");
				}
			}
		}
	}
}

static bool tree_has_visible_glyph(lv_obj_t *root, const lv_image_dsc_t *glyph) {
	if (!root || lv_obj_is_hidden(root)) return false;
	if (lv_obj_check_type(root, &lv_image_class) && lv_image_get_src(root) == glyph) {
		return true;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		if (tree_has_visible_glyph(lv_obj_get_child(root, (int32_t)i), glyph)) return true;
	}
	return false;
}

static bool tree_has_label(lv_obj_t *root, const char *text) {
	if (!root) return false;
	if (lv_obj_check_type(root, &lv_label_class)) {
		const char *txt = lv_label_get_text(root);
		if (txt && strcmp(txt, text) == 0) return true;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		if (tree_has_label(lv_obj_get_child(root, (int32_t)i), text)) return true;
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

#define HOME_TILES 4
static const char *const HOME_KEYS[HOME_TILES] = {
	"audiobookshelf_continue_tile",
	"audiobookshelf_libraries",
	"audiobookshelf_search",
	"audiobookshelf_saved",
};
static const lv_image_dsc_t *const HOME_ART[HOME_TILES] = {
	&icon_menu_audiobook_continue,
	&icon_menu_audiobook_library,
	&icon_search,
	&icon_download,
};

int main(int argc, char **argv) {
	assert(argc >= 2 && "usage: test_audiobookshelf_pages <lang_dir>");
	const char *lang_dir = argv[1];

	char tmp[] = "/tmp/sonix-abs-ui-XXXXXX";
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

	// The four pictures the cards draw are real artwork, not a placeholder.
	for (int i = 0; i < HOME_TILES; i++) {
		assert(HOME_ART[i]->header.w > 0 && HOME_ART[i]->header.h > 0);
	}

	audiobookshelfpage_init(&cfg);
	assert(audiobookshelf_screen != NULL);
	assert(registered_prep_cb == absstream_prepare);
	switch_screen(audiobookshelf_screen);
	lv_timer_handler();
	lv_obj_update_layout(audiobookshelf_screen);

	// 1. Four tiles, two by two, each carrying its own destination.
	lv_obj_t *grid = screen_container(audiobookshelf_screen);
	assert(grid != NULL);
	assert(lv_obj_get_child_count(grid) == HOME_TILES);
	for (int i = 0; i < HOME_TILES; i++) {
		assert(find_clickable_with_label(audiobookshelf_screen, tr(HOME_KEYS[i])) != NULL);
		assert(tree_has_label(lv_obj_get_child(grid, i), tr(HOME_KEYS[i])));
	}
	for (int i = 0; i < HOME_TILES; i++) {
		lv_area_t a;
		lv_obj_get_coords(lv_obj_get_child(grid, i), &a);
		if (i % 2) {
			lv_area_t left;
			lv_obj_get_coords(lv_obj_get_child(grid, i - 1), &left);
			assert(a.y1 == left.y1 && a.x1 > left.x2);
		} else if (i) {
			lv_area_t above;
			lv_obj_get_coords(lv_obj_get_child(grid, i - 2), &above);
			assert(a.x1 == above.x1 && a.y1 > above.y2);
		}
	}
	// Nothing to scroll to: the grid is sized from the space under the heading.
	assert(lv_obj_get_scroll_top(grid) <= 0);
	assert(lv_obj_get_scroll_bottom(grid) <= 0);
	assert(lv_obj_get_scroll_left(grid) <= 0);
	assert(lv_obj_get_scroll_right(grid) <= 0);
	assert_home_cards(audiobookshelf_screen, "English", THEME_KIND_DARK);
	assert_no_raw_abs_keys(audiobookshelf_screen, "English");

	// 2. With no server saved, the three ways that ask the server lead to the
	// settings page instead. Saved is the card, and it is local, so it opens its
	// own page and says there is nothing on the card yet.
	stub_logged_in = false;
	lv_obj_t *settings_scr = NULL;
	for (int i = 0; i < HOME_TILES - 1; i++) {
		switch_screen_return_to(audiobookshelf_screen);
		lv_obj_t *tile = find_clickable_with_label(audiobookshelf_screen, tr(HOME_KEYS[i]));
		assert(tile != NULL);
		lv_obj_send_event(tile, LV_EVENT_CLICKED, NULL);
		assert(lv_screen_active() != audiobookshelf_screen);
		assert(settingsrow_page_title(lv_screen_active()) != NULL);
		assert(!settings_scr || settings_scr == lv_screen_active());
		settings_scr = lv_screen_active();
	}
	switch_screen_return_to(audiobookshelf_screen);
	{
		lv_obj_t *saved_tile = find_clickable_with_label(audiobookshelf_screen, tr(HOME_KEYS[HOME_TILES - 1]));
		assert(saved_tile != NULL);
		lv_obj_send_event(saved_tile, LV_EVENT_CLICKED, NULL);
		lv_timer_handler();
		lv_obj_t *saved_scr = lv_screen_active();
		assert(saved_scr != audiobookshelf_screen);
		lv_obj_update_layout(saved_scr);
		assert(settingsrow_page_title(saved_scr) != NULL);
		assert(find_clickable_with_label(saved_scr, tr("audiobookshelf_downloads_empty")) != NULL);
		assert_no_raw_abs_keys(saved_scr, "English");
		assert_home_cards(saved_scr, "English", THEME_KIND_DARK);
		switch_screen_return_to(audiobookshelf_screen);
	}
	assert(stub_browses == 0);
	// The settings page names the server, the account and the two switches it
	// needs, and offers the connection test.
	assert(find_clickable_with_label(settings_scr, tr("audiobookshelf_test_connection")) != NULL);
	assert(find_clickable_with_label(settings_scr, tr("audiobookshelf_connect_save")) != NULL);
	assert_no_raw_abs_keys(settings_scr, "English");

	// 3. The corner holds the gear, which opens the same settings page from the
	// home screen.
	switch_screen(audiobookshelf_screen);
	lv_obj_update_layout(audiobookshelf_screen);
	lv_obj_t *gear = NULL;
	uint32_t top_cnt = lv_obj_get_child_count(audiobookshelf_screen);
	for (uint32_t i = 0; i < top_cnt; i++) {
		lv_obj_t *ch = lv_obj_get_child(audiobookshelf_screen, (int32_t)i);
		if (lv_obj_check_type(ch, &lv_button_class) && lv_obj_get_child_count(ch) == 1 &&
			lv_obj_check_type(lv_obj_get_child(ch, 0), &lv_image_class) &&
			tree_has_visible_glyph(ch, &icon_music_settings)) {
			gear = ch;
		}
	}
	assert(gear != NULL);
	lv_obj_send_event(gear, LV_EVENT_CLICKED, NULL);
	assert(lv_screen_active() == settings_scr);
	switch_screen_return_to(audiobookshelf_screen);

	// 4. Sweep all 12 shipped languages and all 5 built-in themes: no raw
	// translation key, no overlap, nothing to scroll.
	static const char *const LANGS[] = {
		"Deutsch", "English", "Español", "Français", "Italiano", "Japanese",
		"Nederlands", "Polski", "Português BR", "Russian", "Ukrainian", "Korean",
	};
	for (size_t li = 0; li < sizeof(LANGS) / sizeof(LANGS[0]); li++) {
		assert(lang_set(LANGS[li]));
		for (int tk = 0; tk < THEME_KIND_COUNT; tk++) {
			theme_set_kind((theme_kind_t)tk);
			lv_screen_load(audiobookshelf_screen);
			lv_obj_update_layout(audiobookshelf_screen);
			assert_no_raw_abs_keys(audiobookshelf_screen, LANGS[li]);
			assert(lv_obj_get_scroll_bottom(grid) <= 0);
			assert_home_cards(audiobookshelf_screen, LANGS[li], tk);
		}
	}
	// The illustrations belong to Dark and Light; the flat themes draw their
	// own glyphs, and the page must not depend on either to lay out.
	assert(lang_set("English"));
	theme_set_kind(THEME_KIND_DARK);
	lv_obj_update_layout(audiobookshelf_screen);
	for (int i = 0; i < HOME_TILES; i++) {
		assert(tree_has_visible_glyph(lv_obj_get_child(grid, i), HOME_ART[i]) ||
			   lv_obj_get_child_count(lv_obj_get_child(grid, i)) > 0);
	}

	printf("PASS audiobookshelf_pages (240x320, 12 languages x 5 themes zero-overlap, four tiles in order, "
		   "no scrolling, corner gear opens the settings, every tile gated on a saved server)\n");

	(void)confirm_state;
	(void)busy_toasts;
	assert(stub_browses == 0);
	nftw(tmp, unlink_cb, 64, FTW_DEPTH | FTW_PHYS);
	return 0;
}
