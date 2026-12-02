/*
 * Tidal "Add to playlist" picker & background account sync on the real renderer:
 *
 *   - tidalsync 16-entry FIFO ring (no dropped playlist refresh when album and
 *     artist refreshes run ahead of it) and 50-item API paging for >50 playlists;
 *   - playlistpage showing "loading" while playlists load and tidal's error when
 *     loading fails, rather than a blank "No playlists yet" hint;
 *   - kept Tidal tracks in Music/Tidal (where tidalcache_owns is false and
 *     tidalcache_track_id returns the sidecar id) opening the Tidal picker;
 *   - double-tap guard (sync_busy), track_count++ in the mirror on add, active
 *     screen guard when closing after an async write, and New playlist flow.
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
#include <time.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/library/geniusui.h"
#include "src/gui/library/medialist.h"
#include "src/gui/library/playlistpage.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/library/library.h"
#include "src/system/library/playlists.h"
#include "src/system/streaming/jellyfincache.h"
#include "src/system/streaming/listcache.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/qobuzcache.h"
#include "src/system/streaming/qobuzsync.h"
#include "src/system/streaming/soundcloudcache.h"
#include "src/system/streaming/tidal.h"
#include "src/system/streaming/tidalcache.h"
#include "src/system/streaming/tidalsync.h"

/* ---- fonts ---------------------------------------------------------------- */

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32;
lv_font_t font_ui_36_bold, font_ui_64_bold, font_ui_72;

static void init_fonts(void) {
	lv_font_t *all[] = {
		&font_ui_14, &font_ui_16, &font_ui_18, &font_ui_20, &font_ui_20_bold, &font_ui_22, &font_ui_22_bold,
		&font_ui_24, &font_ui_24_bold, &font_ui_26, &font_ui_28, &font_ui_32, &font_ui_36_bold,
		&font_ui_64_bold, &font_ui_72,
	};
	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		*all[i] = lv_font_montserrat_14;
	}
}

/* ---- GUI inbox & navigation ---------------------------------------------- */

typedef struct {
	void (*cb)(void *);
	void *user;
} posted_t;

#define POSTED_MAX 32
static posted_t posted[POSTED_MAX];
static int posted_head;
static int posted_count;
static pthread_mutex_t posted_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t posted_arrived = PTHREAD_COND_INITIALIZER;

bool gui_post(void (*cb)(void *), void *user) {
	pthread_mutex_lock(&posted_lock);
	assert(posted_count < POSTED_MAX);
	posted[(posted_head + posted_count) % POSTED_MAX] = (posted_t){cb, user};
	posted_count++;
	pthread_cond_signal(&posted_arrived);
	pthread_mutex_unlock(&posted_lock);
	return true;
}

static void run_posted(int wanted, const char *what) {
	for (int i = 0; i < wanted; i++) {
		struct timespec until;
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += 10;
		pthread_mutex_lock(&posted_lock);
		while (posted_count == 0) {
			if (pthread_cond_timedwait(&posted_arrived, &posted_lock, &until) == ETIMEDOUT) {
				fprintf(stderr, "%s: answer %d of %d never arrived\n", what, i + 1, wanted);
				assert(!"tidalsync never answered");
			}
		}
		posted_t next = posted[posted_head];
		posted_head = (posted_head + 1) % POSTED_MAX;
		posted_count--;
		pthread_mutex_unlock(&posted_lock);
		next.cb(next.user);
	}
	lv_obj_update_layout(lv_screen_active());
}

static int posted_waiting(void) {
	pthread_mutex_lock(&posted_lock);
	int n = posted_count;
	pthread_mutex_unlock(&posted_lock);
	return n;
}

static lv_obj_t *screen_stack[8];
static int screen_depth;

void switch_screen(lv_obj_t *target_screen) {
	if (target_screen == lv_screen_active()) {
		return;
	}
	assert(screen_depth < 8);
	screen_stack[screen_depth++] = lv_screen_active();
	lv_screen_load(target_screen);
}

static int back_calls;
void back_btn_cb(lv_event_t *e) {
	(void)e;
	back_calls++;
	assert(screen_depth > 0);
	lv_screen_load(screen_stack[--screen_depth]);
	lv_obj_update_layout(lv_screen_active());
}

/* ---- toast, storage & unused service stubs ------------------------------- */

static const char *card_root;
const char *storage_sd_root(void) { return card_root; }

static int success_toasts;
static char last_success[128];
static int error_toasts;
static char last_error[256];

void toast_success(const char *text) {
	success_toasts++;
	snprintf(last_success, sizeof(last_success), "%s", text ? text : "");
}

void toast_error(const char *text) {
	error_toasts++;
	snprintf(last_error, sizeof(last_error), "%s", text ? text : "");
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
lv_obj_t *player_screen;
void fonts_register_change(void (*cb)(void)) {}
void bootlogo_set(int choice, bool dark) {}
bool bootpic_present(void) { return false; }
void switcher_attach_back_gesture(lv_obj_t *screen) {}
void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void)) {}
void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*peek)(void)) {}
bool switcher_back_drag_active(void) { return false; }
void back_btn_hide_on_screen(lv_obj_t *screen, bool hidden) {}
bool gui_obj_alive(const lv_obj_t *obj) { return obj != NULL; }
void player_sheet_attach_drag(lv_obj_t *obj, bool opening) {}
bool player_sheet_drag_active(void) { return false; }
void confirm_show(const char *title, const char *message, const char *ok_label, void (*on_ok)(void *), void *user) {}
void confirm_show_with_cancel(const char *title, const char *message, const char *ok_label,
							  void (*on_ok)(void *), void *user, const char *cancel_label,
							  void (*on_cancel)(void *), void *cancel_user) {}
void toast_plain(const char *text) {}
void toast_busy(const char *text) {}
void toast_busy_end(void) {}
void gui_notify_popup(const char *text) {}
void medialist_open(const char *title, library_list_t kind, library_filter_t filter, const char *filter_value) {}
void medialist_open_seed(const char *title, medialist_seed_cb_t cb, void *user) {}
void medialist_playlist_renamed(const char *old_name, const char *new_name) {}
void geniusui_create_playlist(const char *seed_path) {}
unsigned library_revision(library_list_t kind) { return 1; }
int library_fav_add_many(const library_fav_row_t *rows, int count) { return 0; }
void thread_be_background(const char *name) {}
void thread_be_low_priority(const char *name) {}

int playlists_for_each(playlists_name_cb_t cb, void *user) { return 0; }
bool playlists_exists(const char *name) { return false; }
bool playlists_create(const char *name) { return false; }
bool playlists_delete(const char *name) { return false; }
bool playlists_rename(const char *old_name, const char *new_name) { return false; }
bool playlists_add_track(const char *name, const char *track_path) { return false; }
playlists_duplicate_mode_t playlists_duplicate_mode(void) { return PLAYLISTS_DUPLICATE_ALLOW; }
playlists_add_result_t playlists_add_track_checked(const char *name, const char *track_path,
												   bool check_duplicate, bool allow_duplicate) {
	return PLAYLISTS_ADD_ERROR;
}
int playlists_add_tracks(const char *name, const char *const *paths, int count, bool allow_duplicates,
						 int *skipped_duplicates, int *failed) {
	return 0;
}
bool playlists_has_track(const char *name, const char *track_path) { return false; }
int playlists_count_tracks(const char *name) { return 0; }
void playlists_track_names(const char *track_path, char *title, size_t title_size, char *artist, size_t artist_size) {}
bool playlists_backup(const char *name, char *path_out, size_t path_size) { return false; }
int playlists_importable(playlists_candidate_t *out, int max) { return 0; }
bool playlists_import(const char *source_path, bool overwrite, playlists_import_result_t *out) { return false; }

long qobuzcache_track_id(const char *path) { return 0; }
bool qobuzsync_playlists_known(void) { return false; }
int qobuzsync_playlists(qobuz_playlist_t *out, int max) { return 0; }
void qobuzsync_playlists_refresh(void (*done)(void)) {}
void qobuzsync_playlist_add(long playlist_id, long track_id, qobuzsync_done_cb done, void *user) {}
void qobuzsync_playlist_create_with(const char *name, long track_id, qobuzsync_done_cb done, void *user) {}

bool jellyfincache_owns(const char *path) { return false; }
bool soundcloudcache_is_soundcloud_path(const char *path) { return false; }
bool podcastcache_is_episode(const char *path) { return false; }
#pragma GCC diagnostic pop

/* ---- Tidal cache + API stub ---------------------------------------------- */

long tidalcache_track_id(const char *path) {
	if (!path) {
		return 0;
	}
	if (strstr(path, "9001") != NULL) {
		return 9001;
	}
	if (strstr(path, "So What.flac") != NULL) {
		return 9002;
	}
	if (strstr(path, "9003") != NULL) {
		return 9003;
	}
	return 0;
}

static pthread_mutex_t stub_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t stub_wait_cond = PTHREAD_COND_INITIALIZER;
static pthread_cond_t stub_go_cond = PTHREAD_COND_INITIALIZER;

static bool pause_albums;
static bool albums_paused;
static bool albums_go;
static bool pause_playlists;
static bool playlists_paused;
static bool playlists_go;
static bool pause_add;
static bool add_paused;
static bool add_go;

static int stub_user_playlist_calls;
static int stub_total_playlists = 60;
static const char *stub_playlist_err;
static char stub_last_err[256];

static int stub_add_calls;
static char stub_added_playlist[64];
static long stub_added_track;
static int stub_create_calls;
static char stub_created_name[128];

bool tidal_logged_in(void) { return true; }
const char *tidal_last_error(void) {
	pthread_mutex_lock(&stub_lock);
	const char *e = stub_last_err;
	pthread_mutex_unlock(&stub_lock);
	return e;
}

int tidal_favorite_albums(int offset, tidal_album_t *out, int max) {
	(void)offset;
	(void)out;
	(void)max;
	pthread_mutex_lock(&stub_lock);
	if (pause_albums) {
		albums_paused = true;
		pthread_cond_broadcast(&stub_wait_cond);
		while (!albums_go) {
			pthread_cond_wait(&stub_go_cond, &stub_lock);
		}
		albums_paused = false;
	}
	pthread_mutex_unlock(&stub_lock);
	return 0;
}

int tidal_favorite_artists(int offset, tidal_artist_t *out, int max) {
	(void)offset;
	(void)out;
	(void)max;
	return 0;
}

int tidal_user_playlists(int offset, tidal_playlist_t *out, int max) {
	pthread_mutex_lock(&stub_lock);
	stub_user_playlist_calls++;
	if (pause_playlists) {
		playlists_paused = true;
		pthread_cond_broadcast(&stub_wait_cond);
		while (!playlists_go) {
			pthread_cond_wait(&stub_go_cond, &stub_lock);
		}
		playlists_paused = false;
	}
	if (stub_playlist_err) {
		snprintf(stub_last_err, sizeof(stub_last_err), "%s", stub_playlist_err);
		pthread_mutex_unlock(&stub_lock);
		return -1;
	}
	assert(max <= 50); /* Tidal v1 limit rule */
	int total = stub_total_playlists;
	pthread_mutex_unlock(&stub_lock);

	int n = 0;
	for (int i = offset; i >= 0 && i < total && n < max; i++, n++) {
		memset(&out[n], 0, sizeof(out[n]));
		snprintf(out[n].id, sizeof(out[n].id), "pl-%d", i + 1);
		snprintf(out[n].name, sizeof(out[n].name), "Own %d", i + 1);
		out[n].track_count = i + 1;
	}
	return n;
}

bool tidal_playlist_add_track(const char *playlist_id, long track_id) {
	pthread_mutex_lock(&stub_lock);
	if (pause_add) {
		add_paused = true;
		pthread_cond_broadcast(&stub_wait_cond);
		while (!add_go) {
			pthread_cond_wait(&stub_go_cond, &stub_lock);
		}
		add_paused = false;
	}
	stub_add_calls++;
	snprintf(stub_added_playlist, sizeof(stub_added_playlist), "%s", playlist_id ? playlist_id : "");
	stub_added_track = track_id;
	pthread_mutex_unlock(&stub_lock);
	return true;
}

bool tidal_playlist_create(const char *name, char *out_id, size_t out_size) {
	pthread_mutex_lock(&stub_lock);
	stub_create_calls++;
	snprintf(stub_created_name, sizeof(stub_created_name), "%s", name ? name : "");
	pthread_mutex_unlock(&stub_lock);
	if (out_id && out_size) {
		snprintf(out_id, out_size, "pl-created");
	}
	return true;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
int tidal_favorite_track_ids(long *out, int max) { return 0; }
bool tidal_favorite_add_track(long track_id) { return true; }
bool tidal_favorite_remove_track(long track_id) { return true; }
bool tidal_favorite_add_album(const char *album_id) { return true; }
bool tidal_favorite_remove_album(const char *album_id) { return true; }
bool tidal_favorite_add_artist(long artist_id) { return true; }
bool tidal_favorite_remove_artist(long artist_id) { return true; }
bool tidal_playlist_delete(const char *playlist_id) { return true; }
bool tidal_playlist_remove_track(const char *playlist_id, int index) { return true; }
bool tidal_favorite_remove_playlist(const char *playlist_id) { return true; }
#pragma GCC diagnostic pop

/* ---- widget inspection helpers ------------------------------------------- */

static void collect_labels(lv_obj_t *root, const char *needle, bool *found) {
	if (!root || lv_obj_is_hidden(root)) {
		return;
	}
	if (lv_obj_check_type(root, &lv_label_class)) {
		const char *txt = lv_label_get_text(root);
		if (txt && strcmp(txt, needle) == 0) {
			*found = true;
			return;
		}
	}
	for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
		collect_labels(lv_obj_get_child(root, (int32_t)i), needle, found);
		if (*found) {
			return;
		}
	}
}

static bool screen_shows_text(lv_obj_t *screen, const char *text) {
	bool found = false;
	collect_labels(screen, text, &found);
	return found;
}

static lv_obj_t *find_clickable_with_label(lv_obj_t *root, const char *needle) {
	if (!root || lv_obj_is_hidden(root)) {
		return NULL;
	}
	if (lv_obj_check_type(root, &lv_label_class)) {
		const char *txt = lv_label_get_text(root);
		if (txt && strcmp(txt, needle) == 0) {
			lv_obj_t *cur = root;
			while (cur && lv_obj_get_parent(cur) != NULL && !lv_obj_is_clickable(cur)) {
				cur = lv_obj_get_parent(cur);
			}
			if (cur && lv_obj_get_parent(cur) != NULL && lv_obj_is_clickable(cur)) {
				return cur;
			}
		}
	}
	for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
		lv_obj_t *hit = find_clickable_with_label(lv_obj_get_child(root, (int32_t)i), needle);
		if (hit) {
			return hit;
		}
	}
	return NULL;
}

static lv_obj_t *find_textarea(lv_obj_t *root) {
	if (!root || lv_obj_is_hidden(root)) {
		return NULL;
	}
	if (lv_obj_check_type(root, &lv_textarea_class)) {
		return root;
	}
	for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
		lv_obj_t *ta = find_textarea(lv_obj_get_child(root, (int32_t)i));
		if (ta) {
			return ta;
		}
	}
	return NULL;
}

static void tap(lv_obj_t *obj) { lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL); }

static int remove_entry(const char *path, const struct stat *st, int type, struct FTW *ftw) {
	(void)st;
	(void)type;
	(void)ftw;
	return remove(path);
}

static int done_cb_hits;
static void gui_sync_hit(void *user) {
	(void)user;
	done_cb_hits++;
}
static void sync_cb(void) { gui_post(gui_sync_hit, NULL); }

int main(int argc, char **argv) {
	assert(argc == 2);
	char card[] = "/tmp/sonix-tidal-pladd-XXXXXX";
	assert(mkdtemp(card));
	card_root = card;
	char config[512];
	snprintf(config, sizeof(config), "%s/device_config.ini", card);
	config_init(config);
	config_set("ui", "language", "English");
	lang_init(argv[1]);

	init_fonts();
	lv_init();
	gui_config_t cfg = {bp_screen_w(), bp_screen_h(), bp_padding(), bp_status_bar_h(), card};
	lv_display_create(cfg.screen_width, cfg.screen_height);
	theme_init();
	popover_init();
	player_screen = lv_obj_create(NULL);
	lv_obj_t *caller_screen = lv_obj_create(NULL);
	lv_screen_load(caller_screen);

	playlistpage_init(&cfg);

	/* 1. FIFO queue coalescing: albums + artists + playlists + duplicate playlists.
	 * None of the refreshes may drop the playlists request. */
	pthread_mutex_lock(&stub_lock);
	pause_albums = true;
	albums_paused = false;
	albums_go = false;
	stub_user_playlist_calls = 0;
	pthread_mutex_unlock(&stub_lock);

	tidalsync_albums_refresh(sync_cb);
	pthread_mutex_lock(&stub_lock);
	while (!albums_paused) {
		pthread_cond_wait(&stub_wait_cond, &stub_lock);
	}
	pthread_mutex_unlock(&stub_lock);

	tidalsync_artists_refresh(sync_cb);
	tidalsync_playlists_refresh(sync_cb);
	tidalsync_playlists_refresh(sync_cb); /* duplicate coalesces */

	pthread_mutex_lock(&stub_lock);
	albums_go = true;
	pthread_cond_broadcast(&stub_go_cond);
	pthread_mutex_unlock(&stub_lock);

	/* 3 distinct jobs finish (albums, artists, coalesced playlists -> 1 cb). */
	run_posted(3, "coalesced sync");
	assert(done_cb_hits == 3);
	assert(stub_user_playlist_calls == 2); /* 2 pages (50 + 10) for 60 playlists */
	assert(tidalsync_playlists_known());
	tidal_playlist_t got[64];
	assert(tidalsync_playlists(got, 64) == 60);
	assert(strcmp(got[59].name, "Own 60") == 0);

	/* 2. Error reporting when playlist loading fails. */
	tidalsync_forget();
	pthread_mutex_lock(&stub_lock);
	stub_playlist_err = "Network unreachable";
	pthread_mutex_unlock(&stub_lock);
	playlistpage_add_track("/sd/.local/tidal-cache/9001.flac");
	assert(lv_screen_active() == playlistpage_screen);
	run_posted(1, "failed playlist refresh");
	assert(!tidalsync_playlists_known());
	assert(tidalsync_playlists_failed());
	char errbuf[192] = "";
	tidalsync_playlists_error(errbuf, sizeof(errbuf));
	assert(strcmp(errbuf, "Network unreachable") == 0);
	assert(screen_shows_text(playlistpage_screen, "Network unreachable"));
	back_btn_cb(NULL);
	assert(lv_screen_active() == caller_screen);

	/* 3. Loading state -> live list rebuild with 60 playlists, and Music/Tidal
	 * kept file opening Tidal picker. */
	pthread_mutex_lock(&stub_lock);
	stub_playlist_err = NULL;
	pause_playlists = true;
	playlists_paused = false;
	playlists_go = false;
	pthread_mutex_unlock(&stub_lock);

	playlistpage_add_track("/sd/Music/Tidal/So What.flac");
	assert(lv_screen_active() == playlistpage_screen);
	assert(screen_shows_text(playlistpage_screen, tr("loading")));

	pthread_mutex_lock(&stub_lock);
	while (!playlists_paused) {
		pthread_cond_wait(&stub_wait_cond, &stub_lock);
	}
	playlists_go = true;
	pthread_cond_broadcast(&stub_go_cond);
	pthread_mutex_unlock(&stub_lock);

	run_posted(1, "recovered playlist refresh");
	assert(tidalsync_playlists_known());
	assert(!tidalsync_playlists_failed());
	assert(screen_shows_text(playlistpage_screen, "Own 1"));
	assert(screen_shows_text(playlistpage_screen, "Own 60"));
	assert(screen_shows_text(playlistpage_screen, "1 track"));

	/* 4. Picking a playlist: double-tap guard (sync_busy), backing out before
	 * completion leaves the caller on their new screen, and active completion
	 * increments track_count and closes the picker cleanly. */
	pthread_mutex_lock(&stub_lock);
	pause_add = true;
	add_paused = false;
	add_go = false;
	stub_add_calls = 0;
	pthread_mutex_unlock(&stub_lock);

	lv_obj_t *row1 = find_clickable_with_label(playlistpage_screen, "Own 1");
	lv_obj_t *row2 = find_clickable_with_label(playlistpage_screen, "Own 2");
	assert(row1 && row2);
	tap(row1);
	tap(row2); /* must be ignored by sync_busy */

	pthread_mutex_lock(&stub_lock);
	while (!add_paused) {
		pthread_cond_wait(&stub_wait_cond, &stub_lock);
	}
	pthread_mutex_unlock(&stub_lock);

	/* User leaves the picker before the async write completes. */
	lv_obj_t *other_screen = lv_obj_create(NULL);
	switch_screen(other_screen);
	int back_before = back_calls;
	pthread_mutex_lock(&stub_lock);
	add_go = true;
	pthread_cond_broadcast(&stub_go_cond);
	pthread_mutex_unlock(&stub_lock);
	run_posted(1, "add while away");
	assert(stub_add_calls == 1);
	assert(stub_added_track == 9002);
	assert(strcmp(stub_added_playlist, "pl-1") == 0);
	assert(back_calls == back_before); /* did NOT pop other_screen */
	assert(lv_screen_active() == other_screen);
	assert(success_toasts == 1 && strcmp(last_success, "playlist_track_added") == 0);

	/* Re-enter picker: cached track_count for Own 1 is now 2 ("2 tracks"). */
	assert(tidalsync_playlists(got, 64) == 60);
	assert(got[0].track_count == 2);
	pause_add = false;
	playlistpage_add_track("/sd/.local/tidal-cache/9001.flac");
	/* Opening triggers background refresh; wait for it first. */
	run_posted(1, "refresh on reopen");
	row1 = find_clickable_with_label(playlistpage_screen, "Own 1");
	assert(row1);
	tap(row1);
	run_posted(1, "add while active");
	assert(lv_screen_active() == other_screen);
	assert(success_toasts == 2);

	/* 5. "New playlist" creates the playlist and adds the track. */
	playlistpage_add_track("/sd/.local/tidal-cache/9003.flac");
	run_posted(1, "refresh for create");
	lv_obj_t *new_btn = find_clickable_with_label(playlistpage_screen, tr("playlist_new_playlist"));
	assert(new_btn);
	tap(new_btn);
	lv_obj_update_layout(playlistpage_screen);
	lv_obj_t *ta = find_textarea(playlistpage_screen);
	assert(ta);
	lv_textarea_set_text(ta, "Road Mix");
	lv_obj_t *ok = find_clickable_with_label(playlistpage_screen, tr("ok"));
	assert(ok);
	tap(ok);
	run_posted(1, "create and add");
	assert(stub_create_calls == 1 && strcmp(stub_created_name, "Road Mix") == 0);
	assert(stub_added_track == 9003 && strcmp(stub_added_playlist, "pl-created") == 0);
	assert(lv_screen_active() == other_screen);
	assert(success_toasts == 3 && error_toasts == 0);
	assert(posted_waiting() == 0);

	assert(nftw(card, remove_entry, 8, FTW_DEPTH | FTW_PHYS) == 0);
	printf("PASS tidal playlist add (FIFO sync, >50 paging, loading/error states, busy guard, create+add)\n");
	return 0;
}
