#include "audiobookshelfpage.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/gridpage.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/audio/audio.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/net/tls.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/audiobookshelf.h"
#include "src/system/streaming/audiobookshelfdl.h"
#include "src/system/streaming/audiobookshelfstream.h"
#include "src/system/streaming/streamturn.h"

#include <dirent.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Continue Listening, Libraries, Search and Saved: a 2x3 grid that fills the
// panel under the heading, the same cards the Subsonic home page uses. Server
// settings is the gear in the corner.
#define ABS_HOME_TILES 4
#define ABS_TILE_ART_PX 48
#define ABS_TILE_GLYPH_PX 40

// A single mailbox in each direction. Results own their memory until the GUI
// takes it: a late worker can never overwrite the list the GUI is reading.
// LVGL interaction (including async calls/ticks) belongs only to the GUI.
typedef enum { JOB_BROWSE, JOB_PING, JOB_CONNECT, JOB_PLAY, JOB_DETAIL, JOB_SYNC, JOB_CLOSE } job_kind_t;
typedef struct {
	unsigned serial;
	job_kind_t kind;
	abs_browse_t browse;
	char id[ABS_ID_MAX];
	char query[200];
	char title[200];
	int offset;
	abs_credentials_t credentials;
	bool remember;
	abs_session_t session; // JOB_PLAY result, filled by the worker
	abs_book_t book; // JOB_DETAIL result, filled by the worker
	double sync_position; // JOB_SYNC / JOB_CLOSE: book position in seconds
	double sync_listened; // JOB_SYNC / JOB_CLOSE: seconds listened since last sync
	double sync_duration; // JOB_SYNC / JOB_CLOSE: book duration in seconds
} job_t;

typedef struct {
	job_t job;
	abs_entry_t *entries;
	int count;
	bool more;
	char error[192];
} result_t;

// The page the Streaming menu leads to. Built only while the add-on is on.
lv_obj_t *audiobookshelf_screen;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static bool worker_started, have_job, configuring;
static lv_obj_t *job_owner;
static unsigned serial, failed_serial;
static job_t pending;
static result_t *mail;
static abs_entry_t *shown;
static int shown_count;
static bool shown_more;
static job_t current_list;
#define HISTORY_DEPTH 12
static job_t history[HISTORY_DEPTH];
static int history_count;

// Playback-sync bookkeeping (GUI thread only).
static char sync_session_id[ABS_ID_MAX];
static char sync_item_id[ABS_ID_MAX];
static double sync_duration;
static double sync_last_position;
static double sync_last_wall;
static char sync_last_file[512];

static lv_obj_t *settings_screen, *edit_screen, *list_screen, *detail_screen, *saved_screen, *home_grid;
static lv_obj_t *list_container, *list_title, *server_value, *user_value, *remember_switch, *relaxed_switch;
static lv_obj_t *edit_field, *edit_title, *detail_container, *detail_title;
static lv_obj_t *saved_container, *saved_title, *saved_progress_label, *saved_progress_bar;
static keyboard_t *keyboard;
static gui_config_t *config;
static abs_credentials_t draft;
static bool draft_remember, busy;
static int editing; // 0 server, 1 username, 2 password, 3 search query
static char search_library[ABS_ID_MAX];
static bool picking_for_search; // the library list was opened by the Search tile

static abs_book_t detail_book;
static bool detail_have_book;
static absdl_entry_t *saved_entries;
static int saved_count;

static void run_list(job_t job, bool push_history);
static void open_edit(int which);
static void saved_play(int index);
static void saved_delete(void *user);
static void saved_play_row(void *user);
static void saved_row_cb(lv_event_t *e);
static void saved_row_long_cb(lv_event_t *e);
static void saved_repaint(void);

static double wall_now(void) {
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void free_result(result_t *result) {
	if (result) {
		free(result->entries);
		memset(&result->job.credentials, 0, sizeof(result->job.credentials));
		free(result);
	}
}

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_low_priority("audiobookshelf API");
	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_job) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending;
		memset(&pending, 0, sizeof(pending));
		have_job = false;
		if (job.serial != serial) {
			memset(&job.credentials, 0, sizeof(job.credentials));
			pthread_mutex_unlock(&job_lock);
			continue;
		}
		configuring = job.kind == JOB_CONNECT;
		pthread_mutex_unlock(&job_lock);
		result_t *result = calloc(1, sizeof(*result));
		if (!result) {
			// An allocation failure must still clear the GUI's wait. The tiny
			// fallback result gets a chance once the larger old mail is freed.
			pthread_mutex_lock(&job_lock);
			free_result(mail);
			mail = NULL;
			pthread_mutex_unlock(&job_lock);
			result = calloc(1, sizeof(*result));
		}
		if (result) {
			result->job = job;
			memset(&result->job.credentials, 0, sizeof(result->job.credentials));
			if (job.kind == JOB_BROWSE) {
				result->entries = calloc(ABS_PAGE_SIZE, sizeof(*result->entries));
				if (result->entries) {
					result->count = abs_browse(job.browse, job.id, job.query, job.offset, result->entries,
											   ABS_PAGE_SIZE, &result->more, result->error, sizeof(result->error));
				} else {
					result->count = -1;
					snprintf(result->error, sizeof(result->error), "audiobookshelf_out_of_memory");
				}
			} else if (job.kind == JOB_PLAY) {
				bool ok = abs_open_session(job.id, &result->job.session, result->error, sizeof(result->error));
				result->count = ok ? 0 : -1;
			} else if (job.kind == JOB_DETAIL) {
				bool ok = abs_get_book(job.id, &result->job.book, result->error, sizeof(result->error));
				result->count = ok ? 0 : -1;
			} else if (job.kind == JOB_SYNC) {
				bool ok = abs_sync_session(job.id, job.sync_position, job.sync_listened, job.sync_duration,
										   result->error, sizeof(result->error));
				result->count = ok ? 0 : -1;
			} else if (job.kind == JOB_CLOSE) {
				bool ok = abs_close_session(job.id, job.sync_position, job.sync_listened, job.sync_duration,
											result->error, sizeof(result->error));
				result->count = ok ? 0 : -1;
			} else {
				bool ok = job.kind != JOB_CONNECT || abs_authenticate(&job.credentials, job.remember, result->error,
																		 sizeof(result->error));
				pthread_mutex_lock(&job_lock);
				configuring = false; // a Forget may proceed while the ping finishes
				pthread_mutex_unlock(&job_lock);
				if (ok) {
					ok = abs_ping(result->error, sizeof(result->error));
				}
				result->count = ok ? 0 : -1;
			}
		}
		memset(&job.credentials, 0, sizeof(job.credentials));
		pthread_mutex_lock(&job_lock);
		configuring = false;
		free_result(mail);
		mail = result;
		if (!result) {
			failed_serial = job.serial;
		}
		pthread_mutex_unlock(&job_lock);
	}
	return NULL;
}

static bool submit(job_t *job) {
	if (!worker_started) {
		pthread_t worker;
		pthread_attr_t attr;
		int err = pthread_attr_init(&attr);
		if (!err) {
			err = pthread_attr_setstacksize(&attr, 256 * 1024);
			if (!err) err = pthread_create(&worker, &attr, worker_main, NULL);
			pthread_attr_destroy(&attr);
		}
		if (err) {
			toast_error("audiobookshelf_out_of_memory");
			return false;
		}
		pthread_detach(worker);
		worker_started = true;
	}
	pthread_mutex_lock(&job_lock);
	job->serial = ++serial;
	pending = *job;
	have_job = true;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
	// Progress sync/close run in the background while listening; they must not
	// block the interface with a busy overlay.
	if (job->kind == JOB_SYNC || job->kind == JOB_CLOSE) {
		return true;
	}
	busy = true;
	// Connect / save and Test connection are both rows of the settings page.
	job_owner = job->kind == JOB_BROWSE ? list_screen : settings_screen;
	toast_busy("loading");
	return true;
}

static void invalidate_job(void) {
	pthread_mutex_lock(&job_lock);
	serial++;
	have_job = false;
	memset(&pending, 0, sizeof(pending));
	free_result(mail);
	mail = NULL;
	pthread_mutex_unlock(&job_lock);
	busy = false;
	job_owner = NULL;
	toast_busy_end();
}

static void page_left_cb(lv_event_t *e) {
	// Back/player navigation must not leave a global busy overlay behind or
	// let a late result rebuild a hidden list/show a toast on another page.
	if (busy && lv_event_get_target(e) == job_owner) {
		invalidate_job();
	}
}

static void settings_refresh(void) {
	lv_label_set_text(server_value, draft.server[0] ? draft.server : tr("audiobookshelf_not_set"));
	lv_label_set_text(user_value, draft.username[0] ? draft.username : tr("audiobookshelf_not_set"));
	if (draft_remember) {
		lv_obj_add_state(remember_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(remember_switch, LV_STATE_CHECKED);
	}
	// Read back rather than remembered here: the setting is [network]
	// tls_verify, which the developer options or an edited config file can also
	// have changed, and the switch has to agree with what is in force.
	if (tls_verify_mode() == TLS_VERIFY_RELAXED) {
		lv_obj_add_state(relaxed_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(relaxed_switch, LV_STATE_CHECKED);
	}
}

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	abs_account_info(&(abs_account_info_t){0});
	// The draft mirrors the saved account; the password is never saved, so it
	// starts empty and is only filled by typing.
	memset(&draft, 0, sizeof(draft));
	abs_account_info_t info;
	abs_account_info(&info);
	snprintf(draft.server, sizeof(draft.server), "%s", info.server);
	snprintf(draft.username, sizeof(draft.username), "%s", info.username);
	draft_remember = info.remembered;
	settings_refresh();
	switch_screen(settings_screen);
}

static void remember_cb(lv_event_t *e) {
	draft_remember = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
}

// The certificate switch is the one control on this page that is not about this
// server: it is [network] tls_verify, which every https:// the player opens
// reads, radio stations included. Written and applied at once -- the reason
// somebody is looking at it is a connection that just failed with a certificate
// error, and a setting that only worked after a restart would be of no use.
static void certificates_cb(lv_event_t *e) {
	(void)e;
	bool relaxed = lv_obj_has_state(relaxed_switch, LV_STATE_CHECKED);
	tls_set_verify_mode(relaxed ? TLS_VERIFY_RELAXED : TLS_VERIFY_STRICT);
}

// 0 server, 1 username, 2 password, 3 the query typed into a library search.
static void open_edit(int which) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	editing = which;
	const char *keys[] = {"audiobookshelf_server_url", "audiobookshelf_username", "password", "audiobookshelf_search"};
	const char *values[] = {draft.server, draft.username, draft.password, ""};
	const size_t sizes[] = {sizeof(draft.server), sizeof(draft.username), sizeof(draft.password), 200};
	lv_label_set_text(edit_title, tr(keys[editing]));
	lv_textarea_set_max_length(edit_field, (uint32_t)sizes[editing] - 1);
	// Keep the password readable so it can be checked before connecting.
	lv_textarea_set_password_mode(edit_field, false);
	lv_textarea_set_text(edit_field, values[editing]);
	lv_textarea_set_placeholder_text(edit_field, editing == 0 ? "https://abs.example.com" : tr(keys[editing]));
	keyboard_reset(keyboard);
	keyboard_set_visible(keyboard, true);
	switch_screen(edit_screen);
}

static void edit_cb(lv_event_t *e) { open_edit((int)(intptr_t)lv_event_get_user_data(e)); }

static void accept_edit_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(edit_field);
	if (editing == 3) {
		// Search query: run the search in the chosen library.
		lv_textarea_set_text(edit_field, "");
		if (!text[0]) {
			switch_screen_return_to(list_screen);
			return;
		}
		job_t job = {.kind = JOB_BROWSE, .browse = ABS_BROWSE_SEARCH};
		snprintf(job.id, sizeof(job.id), "%s", search_library);
		snprintf(job.query, sizeof(job.query), "%s", text);
		snprintf(job.title, sizeof(job.title), "%s", text);
		run_list(job, true);
		return;
	}
	char *destinations[] = {draft.server, draft.username, draft.password};
	const size_t sizes[] = {sizeof(draft.server), sizeof(draft.username), sizeof(draft.password)};
	// LVGL counts characters, but UTF-8 credentials are byte strings to the
	// protocol. Refuse an overlong value rather than truncate its identity.
	if (strlen(text) >= sizes[editing]) {
		toast_error("audiobookshelf_invalid_credentials");
		return;
	}
	snprintf(destinations[editing], sizes[editing], "%s", text);
	lv_textarea_set_text(edit_field, "");
	settings_refresh();
	switch_screen_return_to(settings_screen);
}

static void edit_left_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(edit_field, "");
}

static void reset_library(void) {
	absstream_reset();
	free(shown);
	shown = NULL;
	shown_count = history_count = 0;
	shown_more = false;
	current_list = (job_t){.kind = JOB_BROWSE, .browse = ABS_BROWSE_LIBRARIES};
	snprintf(current_list.title, sizeof(current_list.title), "%s", tr("audiobookshelf_libraries"));
	lv_obj_clean(list_container);
	lv_label_set_text(list_title, current_list.title);
}

static void connect_cb(lv_event_t *e) {
	(void)e;
	if (busy) {
		return;
	}
	char current[512];
	audio_get_current_file(current, sizeof(current));
	if (absstream_owns(current)) {
		audio_stop();
	}
	reset_library();
	job_t job = {.kind = JOB_CONNECT, .credentials = draft, .remember = draft_remember};
	submit(&job);
	memset(&job.credentials, 0, sizeof(job.credentials));
}

static void ping_cb(lv_event_t *e) {
	(void)e;
	if (busy) {
		return;
	}
	if (!abs_logged_in()) {
		// Already on the settings page: say why, rather than reload the
		// fields from the saved account over what was just typed.
		toast_error("audiobookshelf_not_configured");
		return;
	}
	job_t job = {.kind = JOB_PING};
	submit(&job);
}

static void forget(void *user) {
	(void)user;
	invalidate_job();
	pthread_mutex_lock(&job_lock);
	bool saving = configuring;
	pthread_mutex_unlock(&job_lock);
	if (saving) {
		toast_error("audiobookshelf_settings_busy");
		return; // an in-progress save must not re-create a just-forgotten account
	}
	char current[512];
	audio_get_current_file(current, sizeof(current));
	if (absstream_owns(current)) {
		audio_stop();
	}
	reset_library();
	bool removed = abs_forget();
	memset(&draft, 0, sizeof(draft));
	draft_remember = false;
	settings_refresh();
	if (removed) toast_success("audiobookshelf_forgotten");
	else toast_error("audiobookshelf_cannot_save_credentials");
}

static void forget_cb(lv_event_t *e) {
	(void)e;
	if (!busy) {
		confirm_show("audiobookshelf_forget_server", "audiobookshelf_forget_note", NULL, forget, NULL);
	}
}

static void run_list(job_t job, bool push_history) {
	if (!abs_logged_in()) {
		open_settings_cb(NULL);
		return;
	}
	if (push_history && lv_screen_active() == list_screen && history_count < HISTORY_DEPTH) {
		history[history_count++] = current_list;
	} else if (lv_screen_active() != list_screen) {
		history_count = 0;
	}
	current_list = job;
	free(shown);
	shown = NULL;
	shown_count = 0;
	shown_more = false;
	lv_obj_clean(list_container);
	lv_label_set_text(list_title, job.title);
	if (lv_screen_active() != list_screen) {
		switch_screen(list_screen);
	}
	submit(&job);
}

static bool list_back_has_step(void) { return history_count > 0; }

static bool list_back(void) {
	if (history_count > 0) {
		run_list(history[--history_count], false);
		return true;
	}
	invalidate_job();
	return false;
}

static void browse(abs_browse_t which) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	job_t job = {.kind = JOB_BROWSE, .browse = which};
	const char *key = which == ABS_BROWSE_CONTINUE ? "audiobookshelf_continue" : "audiobookshelf_libraries";
	snprintf(job.title, sizeof(job.title), "%s", tr(key));
	run_list(job, false);
}

static void page_cb(lv_event_t *e) {
	if (busy) {
		return;
	}
	job_t job = current_list;
	job.offset += (int)(intptr_t)lv_event_get_user_data(e) * ABS_PAGE_SIZE;
	if (job.offset >= 0) {
		run_list(job, false);
	}
}

// Finds the queue entry the resume position falls in.
static int resume_track(const abs_session_t *session) {
	if (session->current_time <= 0) {
		return 0;
	}
	int chosen = 0;
	for (int i = 0; i < session->track_count; i++) {
		if (session->tracks[i].start_offset <= session->current_time) {
			chosen = i;
		}
	}
	return chosen;
}

static void play_session(const abs_session_t *session) {
	char (*paths)[96] = calloc(ABS_MAX_TRACKS, sizeof(*paths));
	const char **pointers = calloc(ABS_MAX_TRACKS, sizeof(*pointers));
	int count = 0, selected = 0;
	char error[192] = "";
	bool ok = paths && pointers && absstream_queue(session, resume_track(session), paths, pointers, &count, &selected,
													error, sizeof(error));
	if (ok) {
		streamturn_abandon_all();
		device_state_play_list(pointers, count, selected);
		player_refresh_now_playing();
		player_sheet_open(true);
	} else {
		toast_error(error[0] ? error : "audiobookshelf_out_of_memory");
	}
	free(pointers);
	free(paths);
}

static void play_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!detail_have_book) {
		return;
	}
	job_t job = {.kind = JOB_PLAY};
	snprintf(job.id, sizeof(job.id), "%s", detail_book.id);
	submit(&job);
}

static void download_cb(lv_event_t *e) {
	(void)e;
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!detail_have_book) {
		return;
	}
	if (absdl_busy()) {
		toast_error("audiobookshelf_download_already_running");
		return;
	}
	if (!absdl_start(&detail_book)) {
		toast_error("audiobookshelf_download_cannot_start");
		return;
	}
	toast_success("audiobookshelf_downloading");
}

static void detail_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= shown_count) {
		return;
	}
	const abs_entry_t *item = &shown[index];
	if (item->kind == ABS_ITEM_LIBRARY && picking_for_search) {
		snprintf(search_library, sizeof(search_library), "%s", item->id);
		picking_for_search = false;
		open_edit(3);
		return;
	}
	if (item->kind == ABS_ITEM_LIBRARY) {
		job_t job = {.kind = JOB_BROWSE, .browse = ABS_BROWSE_ITEMS};
		snprintf(job.id, sizeof(job.id), "%s", item->id);
		snprintf(job.title, sizeof(job.title), "%s", item->title);
		run_list(job, true);
		return;
	}
	job_t job = {.kind = JOB_DETAIL};
	snprintf(job.id, sizeof(job.id), "%s", item->id);
	submit(&job);
}

// Long press on a library searches inside it: the query field opens straight
// away instead of another menu.
static void search_in_library(void *user) {
	int index = (int)(intptr_t)user;
	if (index < 0 || index >= shown_count || shown[index].kind != ABS_ITEM_LIBRARY) {
		return;
	}
	snprintf(search_library, sizeof(search_library), "%s", shown[index].id);
	picking_for_search = false;
	open_edit(3);
}

static void list_row_long_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	lv_indev_t *indev = lv_indev_active();
	if (indev) {
		lv_indev_wait_release(indev);
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= shown_count || shown[index].kind != ABS_ITEM_LIBRARY) {
		return;
	}
	popover_item_t items[] = {
		{.label = "audiobookshelf_search", .action = search_in_library, .user = (void *)(intptr_t)index},
	};
	popover_show(lv_event_get_current_target(e), items, 1);
}

static void rebuild_list(void) {
	lv_obj_clean(list_container);
	lv_obj_scroll_to_y(list_container, 0, LV_ANIM_OFF);
	if (current_list.offset > 0) {
		settingsrow_action(list_container, "audiobookshelf_previous_page", page_cb, (void *)(intptr_t)-1);
	}
	if (!shown_count) {
		lv_obj_t *empty = lv_label_create(list_container);
		lv_obj_add_style(empty, &theme_style_text_dim, 0);
		lv_obj_set_width(empty, lv_pct(100));
		lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
		lv_label_set_text(empty, tr("audiobookshelf_empty"));
	}
	for (int i = 0; i < shown_count; i++) {
		const abs_entry_t *item = &shown[i];
		lv_obj_t *row = settingsrow_add(list_container, "", NULL, detail_cb, (void *)(intptr_t)i);
		if (item->kind == ABS_ITEM_BOOK && item->author[0]) {
			char text[sizeof(item->title) + sizeof(item->author) + 4];
			snprintf(text, sizeof(text), "%s \xC2\xB7 %s", item->title, item->author);
			lv_label_set_text(settingsrow_name_label(row), text);
		} else {
			lv_label_set_text(settingsrow_name_label(row), item->title);
		}
		settingsrow_name_lines(row, 2);
		const lv_image_dsc_t *icon = item->kind == ABS_ITEM_LIBRARY ? &icon_folder : &icon_book_headphones;
		settingsrow_add_icon(row, icon, THEME_SEMANTIC_AMBER);
		if (item->kind == ABS_ITEM_BOOK && item->progress > 0 && !item->is_finished) {
			settingsrow_add_accent_icon(row, &icon_bookmark);
		}
		if (item->kind == ABS_ITEM_LIBRARY) {
			lv_obj_add_event_cb(row, list_row_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
		}
	}
	if (shown_more) {
		settingsrow_action(list_container, "audiobookshelf_next_page", page_cb, (void *)(intptr_t)1);
	}
}

static void format_duration(double seconds, char *out, size_t size) {
	if (seconds <= 0) {
		out[0] = '\0';
		return;
	}
	long total = (long)seconds;
	long hours = total / 3600;
	long minutes = (total % 3600) / 60;
	long secs = total % 60;
	if (hours > 0) {
		snprintf(out, size, "%ld:%02ld:%02ld", hours, minutes, secs);
	} else {
		snprintf(out, size, "%ld:%02ld", minutes, secs);
	}
}

static void rebuild_detail(void) {
	lv_obj_clean(detail_container);
	lv_obj_scroll_to_y(detail_container, 0, LV_ANIM_OFF);
	lv_label_set_text(detail_title, detail_book.title);
	char duration[32];
	format_duration(detail_book.duration, duration, sizeof(duration));
	// Metadata rows: author, narrator, series, duration, progress.
	if (detail_book.author[0]) {
		lv_obj_t *row = settingsrow_add(detail_container, "", NULL, NULL, NULL);
		lv_label_set_text(settingsrow_name_label(row), detail_book.author);
		settingsrow_add_icon(row, &icon_artist, THEME_SEMANTIC_AMBER);
	}
	if (detail_book.narrator[0]) {
		lv_obj_t *row = settingsrow_add(detail_container, "", NULL, NULL, NULL);
		char text[160];
		snprintf(text, sizeof(text), "%s: %s", tr("audiobookshelf_narrator"), detail_book.narrator);
		lv_label_set_text(settingsrow_name_label(row), text);
		settingsrow_add_icon(row, &icon_book_headphones, THEME_SEMANTIC_AMBER);
	}
	if (detail_book.series[0]) {
		lv_obj_t *row = settingsrow_add(detail_container, "", NULL, NULL, NULL);
		char text[200];
		if (detail_book.series_sequence[0]) {
			snprintf(text, sizeof(text), "%s %s", detail_book.series, detail_book.series_sequence);
		} else {
			snprintf(text, sizeof(text), "%s", detail_book.series);
		}
		lv_label_set_text(settingsrow_name_label(row), text);
		settingsrow_add_icon(row, &icon_menu_audiobook_series, THEME_SEMANTIC_AMBER);
	}
	if (duration[0]) {
		lv_obj_t *row = settingsrow_add(detail_container, "", NULL, NULL, NULL);
		lv_label_set_text(settingsrow_name_label(row), duration);
		settingsrow_add_icon(row, &icon_music_note, THEME_SEMANTIC_AMBER);
	}
	if (detail_book.progress > 0 && !detail_book.is_finished && detail_book.current_time > 0) {
		char resume[32];
		format_duration(detail_book.current_time, resume, sizeof(resume));
		lv_obj_t *row = settingsrow_add(detail_container, "", NULL, NULL, NULL);
		char text[96];
		snprintf(text, sizeof(text), "%s: %s", tr("audiobookshelf_resume"), resume);
		lv_label_set_text(settingsrow_name_label(row), text);
		settingsrow_add_icon(row, &icon_bookmark, THEME_SEMANTIC_AMBER);
	}
	if (detail_book.description[0]) {
		lv_obj_t *note = lv_label_create(detail_container);
		lv_obj_add_style(note, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(note, &font_ui_18, 0);
		lv_obj_set_width(note, lv_pct(100));
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_label_set_text(note, detail_book.description);
	}
	// Play / Resume and Download.
	bool resume = detail_book.current_time > 0 && !detail_book.is_finished;
	lv_obj_t *play = settingsrow_action(detail_container, resume ? "audiobookshelf_resume" : "audiobookshelf_play",
										play_cb, NULL);
	settingsrow_add_icon(play, &icon_play, THEME_SEMANTIC_GREEN);
	if (absdl_present(&detail_book)) {
		lv_obj_t *row = settingsrow_add(detail_container, "audiobookshelf_on_card", NULL, NULL, NULL);
		settingsrow_add_icon(row, &icon_check, THEME_SEMANTIC_GREEN);
	} else {
		lv_obj_t *dl = settingsrow_action(detail_container, "audiobookshelf_download_book", download_cb, NULL);
		settingsrow_add_icon(dl, &icon_download, THEME_SEMANTIC_CYAN);
	}
}

// The row at the top of the Saved page while a book is being written: its name
// and how far the current file has come. Rebuilt with the list, updated in
// place by the poll so a long download does not repaint the card.
static void saved_progress_row(void) {
	saved_progress_label = NULL;
	saved_progress_bar = NULL;
	absdl_progress_t progress;
	absdl_progress(&progress);
	if (progress.state != ABSDL_RUNNING) {
		return;
	}
	char text[256];
	long percent = progress.bytes_total > 0
					   ? (long)((progress.bytes_done * 100) / progress.bytes_total)
					   : 0;
	snprintf(text, sizeof(text), "%s - %s (%ld%%)", tr("audiobookshelf_downloading"),
			 progress.title[0] ? progress.title : "", percent);
	saved_progress_label = lv_label_create(saved_container);
	lv_obj_add_style(saved_progress_label, &theme_style_text, 0);
	lv_obj_set_style_text_font(saved_progress_label, &font_ui_18, 0);
	lv_obj_set_width(saved_progress_label, lv_pct(100));
	lv_label_set_long_mode(saved_progress_label, LV_LABEL_LONG_WRAP);
	lv_label_set_text(saved_progress_label, text);
	saved_progress_bar = lv_bar_create(saved_container);
	lv_obj_set_width(saved_progress_bar, lv_pct(100));
	lv_bar_set_range(saved_progress_bar, 0, 100);
	lv_bar_set_value(saved_progress_bar, (int32_t)percent, LV_ANIM_OFF);
}

// Keeps that row current without touching the rest of the card, and repaints
// the list once the worker has finished so the new book is there.
static void saved_progress_update(void) {
	absdl_progress_t progress;
	absdl_progress(&progress);
	bool running = progress.state == ABSDL_RUNNING;
	if (!running) {
		if (saved_progress_label || saved_progress_bar) {
			if (lv_screen_active() == saved_screen) {
				saved_repaint();
			} else {
				saved_progress_label = NULL;
				saved_progress_bar = NULL;
			}
		}
		return;
	}
	if (!saved_progress_label || !saved_progress_bar) {
		if (lv_screen_active() == saved_screen) {
			saved_repaint();
		}
		return;
	}
	long percent = progress.bytes_total > 0 ? (long)((progress.bytes_done * 100) / progress.bytes_total) : 0;
	char text[256];
	snprintf(text, sizeof(text), "%s - %s (%ld%%)", tr("audiobookshelf_downloading"),
			 progress.title[0] ? progress.title : "", percent);
	lv_label_set_text(saved_progress_label, text);
	lv_bar_set_value(saved_progress_bar, (int32_t)percent, LV_ANIM_OFF);
}

static void saved_repaint(void) {
	free(saved_entries);
	saved_entries = calloc(ABSDL_HISTORY_MAX, sizeof(*saved_entries));
	saved_count = saved_entries ? absdl_history(saved_entries, ABSDL_HISTORY_MAX) : 0;
	lv_obj_clean(saved_container);
	lv_obj_scroll_to_y(saved_container, 0, LV_ANIM_OFF);
	saved_progress_label = NULL;
	saved_progress_bar = NULL;
	saved_progress_row();
	if (!saved_count) {
		lv_obj_t *empty = lv_label_create(saved_container);
		lv_obj_add_style(empty, &theme_style_text_dim, 0);
		lv_obj_set_width(empty, lv_pct(100));
		lv_label_set_long_mode(empty, LV_LABEL_LONG_WRAP);
		lv_label_set_text(empty, tr("audiobookshelf_downloads_empty"));
	}
	for (int i = 0; i < saved_count; i++) {
		const absdl_entry_t *item = &saved_entries[i];
		lv_obj_t *row = settingsrow_add(saved_container, "", NULL, NULL, NULL);
		if (item->author[0]) {
			char text[sizeof(item->title) + sizeof(item->author) + 4];
			snprintf(text, sizeof(text), "%s \xC2\xB7 %s", item->title, item->author);
			lv_label_set_text(settingsrow_name_label(row), text);
		} else {
			lv_label_set_text(settingsrow_name_label(row), item->title);
		}
		settingsrow_name_lines(row, 2);
		settingsrow_add_icon(row, &icon_book_headphones, THEME_SEMANTIC_AMBER);
		lv_obj_add_event_cb(row, saved_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
		lv_obj_add_event_cb(row, saved_row_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)i);
	}
}

static void saved_open(void) {
	saved_repaint();
	switch_screen(saved_screen);
}

static void saved_play(int index) {
	if (index < 0 || index >= saved_count) {
		return;
	}
	const absdl_entry_t *item = &saved_entries[index];
	// Gather the book's audio files in name order and play them locally.
	char (*paths)[1100] = calloc(64, sizeof(*paths));
	const char **pointers = calloc(64, sizeof(*pointers));
	int count = 0;
	DIR *d = opendir(item->folder);
	if (d) {
		struct dirent *de;
		while ((de = readdir(d)) && count < 64) {
			if (de->d_name[0] == '.') {
				continue;
			}
			const char *ext = strrchr(de->d_name, '.');
			if (!ext) {
				continue;
			}
			if (strcasecmp(ext, ".mp3") && strcasecmp(ext, ".flac") && strcasecmp(ext, ".opus") &&
				strcasecmp(ext, ".m4b") && strcasecmp(ext, ".m4a") && strcasecmp(ext, ".ogg") &&
				strcasecmp(ext, ".wav") && strcasecmp(ext, ".dsf") && strcasecmp(ext, ".dff")) {
				continue;
			}
			snprintf(paths[count], sizeof(paths[count]), "%s/%s", item->folder, de->d_name);
			pointers[count] = paths[count];
			count++;
		}
		closedir(d);
	}
	if (count > 0) {
		// Simple insertion sort by name: chapter order is file order.
		for (int i = 1; i < count; i++) {
			char tmp[1100];
			const char *ptr = pointers[i];
			snprintf(tmp, sizeof(tmp), "%s", paths[i]);
			int j = i - 1;
			while (j >= 0 && strcmp(paths[j], tmp) > 0) {
				snprintf(paths[j + 1], sizeof(paths[j + 1]), "%s", paths[j]);
				pointers[j + 1] = paths[j + 1];
				j--;
			}
			snprintf(paths[j + 1], sizeof(paths[j + 1]), "%s", tmp);
			pointers[j + 1] = paths[j + 1];
			(void)ptr;
		}
		device_state_play_list(pointers, count, 0);
		player_refresh_now_playing();
		player_sheet_open(true);
	} else {
		toast_error("audiobookshelf_empty");
	}
	free(pointers);
	free(paths);
}

static void saved_delete_confirmed(void *user) {
	int index = (int)(intptr_t)user;
	if (index < 0 || index >= saved_count) {
		return;
	}
	// The folder is copied: repainting the list frees the entry the index
	// belonged to before the delete finishes.
	char folder[768];
	snprintf(folder, sizeof(folder), "%s", saved_entries[index].folder);
	if (absdl_delete(folder)) {
		toast_success("audiobookshelf_download_deleted");
		saved_repaint();
	} else {
		toast_error("audiobookshelf_download_delete_failed");
	}
}

static void saved_delete(void *user) {
	int index = (int)(intptr_t)user;
	if (index < 0 || index >= saved_count) {
		return;
	}
	confirm_show("audiobookshelf_download_delete", "audiobookshelf_download_delete_note", "delete",
				 saved_delete_confirmed, (void *)(intptr_t)index);
}

static void saved_play_row(void *user) { saved_play((int)(intptr_t)user); }

static void saved_row_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	saved_play((int)(intptr_t)lv_event_get_user_data(e));
}

static void saved_row_long_cb(lv_event_t *e) {
	if (busy || switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= saved_count) {
		return;
	}
	lv_indev_t *indev = lv_indev_active();
	if (indev) {
		lv_indev_wait_release(indev);
	}
	popover_item_t items[] = {
		{.label = "audiobookshelf_play", .action = saved_play_row, .user = (void *)(intptr_t)index},
		{.label = "audiobookshelf_download_delete", .action = saved_delete, .user = (void *)(intptr_t)index},
	};
	popover_show(lv_event_get_current_target(e), items, 2);
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	pthread_mutex_lock(&job_lock);
	result_t *result = mail;
	mail = NULL;
	unsigned latest = serial, failed = failed_serial;
	failed_serial = 0;
	pthread_mutex_unlock(&job_lock);
	if (failed && failed == latest) {
		busy = false;
		toast_busy_end();
		toast_error("audiobookshelf_out_of_memory");
	}
	if (result) {
		if (result->job.serial == latest) {
			busy = false;
			toast_busy_end();
			if (result->count < 0) {
				toast_error(result->error[0] ? result->error : "audiobookshelf_connection_failed");
			} else if (result->job.kind == JOB_BROWSE) {
				free(shown);
				shown = result->entries;
				result->entries = NULL;
				shown_count = result->count;
				shown_more = result->more;
				current_list = result->job;
				rebuild_list();
			} else if (result->job.kind == JOB_PLAY) {
				const abs_session_t *session = &result->job.session;
				// Start the sync clock from where this book resumes, so the first
				// report covers listening and not the jump to the resume point.
				snprintf(sync_session_id, sizeof(sync_session_id), "%s", session->session_id);
				snprintf(sync_item_id, sizeof(sync_item_id), "%s", session->item_id);
				sync_duration = session->duration;
				sync_last_position = session->current_time;
				sync_last_wall = wall_now();
				sync_last_file[0] = '\0';
				play_session(session);
			} else if (result->job.kind == JOB_DETAIL) {
				detail_book = result->job.book;
				detail_have_book = true;
				rebuild_detail();
				switch_screen(detail_screen);
			} else if (result->job.kind == JOB_CONNECT && lv_screen_active() == settings_screen) {
				memset(&draft.password, 0, sizeof(draft.password));
				switch_screen_return_to(audiobookshelf_screen);
			} else if (result->job.kind == JOB_CONNECT || result->job.kind == JOB_PING) {
				toast_success("audiobookshelf_connected");
			}
		}
		free_result(result);
	}

	saved_progress_update();

	char error[192];
	if (absstream_take_error(error, sizeof(error))) {
		toast_error(error);
	}
	if (audio_get_status() == AUDIO_STATUS_PLAYING) {
		char current[512], next[512];
		audio_get_current_file(current, sizeof(current));
		if (absstream_owns(current)) {
			double position = 0, duration = 0;
			audio_get_progress(&position, &duration);
			if (duration > 0 && position >= duration * 0.90) {
				if (playlist_peek_auto(next, sizeof(next)) && absstream_owns(next)) {
					absstream_prefetch(next);
				} else {
					absstream_prefetch(NULL);
				}
			}
			// Note which book is playing before syncing, so the first sync after a
			// book is opened already knows its session.
			abs_session_t session;
			absstream_session(&session);
			if (session.session_id[0] && strcmp(session.session_id, sync_session_id) != 0) {
				snprintf(sync_session_id, sizeof(sync_session_id), "%s", session.session_id);
				snprintf(sync_item_id, sizeof(sync_item_id), "%s", session.item_id);
				sync_duration = session.duration;
				sync_last_position = session.current_time > 0 ? session.current_time : 0;
				sync_last_wall = wall_now();
			}
			snprintf(sync_last_file, sizeof(sync_last_file), "%s", current);
			// Periodic progress sync: every 30 seconds while listening. The
			// current time is the book position the server stores; timeListened
			// is how much of it the clock actually advanced, so a seek does not
			// count as hours of listening.
			double book_position = position;
			if (absstream_book_position(current, position, &book_position) && sync_session_id[0]) {
				double now = wall_now();
				if (now - sync_last_wall >= 30.0) {
					double listened = book_position - sync_last_position;
					double wall = now - sync_last_wall;
					if (listened < 0) listened = 0;
					if (listened > wall) listened = wall;
					job_t job = {.kind = JOB_SYNC};
					snprintf(job.id, sizeof(job.id), "%s", sync_session_id);
					job.sync_position = book_position;
					job.sync_listened = listened;
					job.sync_duration = sync_duration > 0 ? sync_duration : duration;
					submit(&job);
					sync_last_position = book_position;
					sync_last_wall = now;
				}
			}
		}
	} else if (sync_session_id[0]) {
		// Playback stopped or moved away: close the session with the final
		// position so the server's progress is current.
		double final_position = sync_last_position;
		char last[512];
		snprintf(last, sizeof(last), "%s", sync_last_file);
		if (last[0]) {
			double position = 0, duration = 0;
			audio_get_progress(&position, &duration);
			double book_position = position;
			if (absstream_book_position(last, position, &book_position)) {
				final_position = book_position;
				if (sync_duration <= 0) {
					sync_duration = duration;
				}
			}
		}
		double listened = final_position - sync_last_position;
		if (listened < 0) listened = 0;
		job_t job = {.kind = JOB_CLOSE};
		snprintf(job.id, sizeof(job.id), "%s", sync_session_id);
		job.sync_position = final_position;
		job.sync_listened = listened;
		job.sync_duration = sync_duration;
		submit(&job);
		sync_session_id[0] = '\0';
		sync_item_id[0] = '\0';
		sync_last_file[0] = '\0';
		sync_duration = 0;
		sync_last_position = 0;
	}
}

static lv_obj_t *screen(void) {
	lv_obj_t *obj = lv_obj_create(NULL);
	lv_obj_add_style(obj, &theme_style_screen, 0);
	lv_obj_add_event_cb(obj, page_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(obj);
	return obj;
}

// A paragraph of explanation under the row it belongs to. Wraps, because a
// translated note is longer than the panel is wide and an ellipsis would drop
// the half that says what the setting does.
static void add_note(lv_obj_t *container, const char *key) {
	lv_obj_t *note = lv_label_create(container);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_label_set_text(note, tr(key));
}

static void build_settings(void) {
	settings_screen = screen();
	lv_obj_t *container = settingsrow_page(settings_screen, config, "audiobookshelf_server_settings");
	lv_obj_t *row = settingsrow_add(container, "audiobookshelf_server_url", &server_value, edit_cb, (void *)(intptr_t)0);
	settingsrow_add_icon(row, &icon_wifi_high, THEME_SEMANTIC_AMBER);
	settingsrow_add(container, "audiobookshelf_username", &user_value, edit_cb, (void *)(intptr_t)1);
	settingsrow_add(container, "password", NULL, edit_cb, (void *)(intptr_t)2);
	settingsrow_toggle(container, "audiobookshelf_remember", &remember_switch, remember_cb);
	// Straight under the account, because it is what a self-hosted server needs
	// before any of the above can work over https://.
	settingsrow_toggle(container, "audiobookshelf_allow_self_signed", &relaxed_switch, certificates_cb);
	add_note(container, "audiobookshelf_allow_self_signed_note");
	row = settingsrow_action(container, "audiobookshelf_connect_save", connect_cb, NULL);
	settingsrow_add_icon(row, &icon_check, THEME_SEMANTIC_GREEN);
	// Checks the saved account, not the fields above: Connect / save is what
	// tries those.
	row = settingsrow_action(container, "audiobookshelf_test_connection", ping_cb, NULL);
	settingsrow_add_icon(row, &icon_wifi_high, THEME_SEMANTIC_GREEN);
	row = settingsrow_action(container, "audiobookshelf_forget_server", forget_cb, NULL);
	settingsrow_add_icon(row, &icon_log_out, THEME_SEMANTIC_RED);
	add_note(container, "audiobookshelf_settings_note");
	player_sheet_attach_drag(container, true);

	edit_screen = screen();
	edit_title = settingsrow_title(edit_screen, config, "audiobookshelf_server_url");
	edit_field = lv_textarea_create(edit_screen);
	lv_textarea_set_one_line(edit_field, true);
	lv_obj_add_style(edit_field, &theme_style_card, 0);
	lv_obj_set_style_text_font(edit_field, &font_ui_24, 0);
	lv_obj_set_style_pad_all(edit_field, 8, 0);
	lv_obj_set_size(edit_field, config->screen_width - 2 * config->padding, config->screen_width < 320 ? 44 : 64);
	lv_obj_align(edit_field, LV_ALIGN_TOP_LEFT, config->padding, settingsrow_content_top(config));
	keyboard_style_caret(edit_field);
	keyboard = keyboard_create(edit_screen, config->screen_width, config->screen_width < 320 ? 144 : 316,
							   edit_field, NULL, "ok", accept_edit_cb, NULL);
	lv_obj_add_event_cb(edit_screen, edit_left_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	memset(&draft, 0, sizeof(draft));
	settings_refresh();
}

// Tiles call a plain action: the grid already drops a tap that was really a
// swipe, and nothing here needs the event.
static void home_continue_action(void) { browse(ABS_BROWSE_CONTINUE); }
static void home_libraries_action(void) { browse(ABS_BROWSE_LIBRARIES); }
static void home_search_action(void) {
	if (busy || switcher_back_drag_active()) {
		return;
	}
	if (!abs_logged_in()) {
		open_settings_cb(NULL);
		return;
	}
	// Search is per library: pick the library first, then type the query.
	picking_for_search = true;
	job_t job = {.kind = JOB_BROWSE, .browse = ABS_BROWSE_LIBRARIES};
	snprintf(job.title, sizeof(job.title), "%s", tr("audiobookshelf_search"));
	run_list(job, false);
}
static void home_saved_action(void) { saved_open(); }
static void menu_settings_btn_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	open_settings_cb(NULL);
}

// The cards are twice a menu row's height and they are the whole page, so the
// picture is drawn large and centred with the caption underneath in every
// theme -- including the flat ones, whose menu rows would otherwise put the
// glyph beside the text.
static void home_style_tiles(void) {
	if (!home_grid) {
		return;
	}
	static const lv_image_dsc_t *const art[ABS_HOME_TILES] = {
		&icon_menu_audiobook_continue,
		&icon_menu_audiobook_library,
		&icon_search,
		&icon_download,
	};
	static const lv_image_dsc_t *const glyphs[ABS_HOME_TILES] = {
		&icon_book_headphones,
		&icon_files_audiobook,
		&icon_search,
		&icon_download,
	};
	static const theme_semantic_t tones[ABS_HOME_TILES] = {
		THEME_SEMANTIC_AMBER,
		THEME_SEMANTIC_CYAN,
		THEME_SEMANTIC_PURPLE,
		THEME_SEMANTIC_GREEN,
	};
	bool glyph = theme_uses_function_glyphs();
	for (int i = 0; i < ABS_HOME_TILES; i++) {
		// Both pictures are rendered at exactly the size they are drawn at, so
		// a card shows its own pixels and never a resampled copy of them.
		gridpage_set_tile_icon_style(home_grid, i, glyph ? glyphs[i] : art[i],
									 glyph ? ABS_TILE_GLYPH_PX : ABS_TILE_ART_PX, glyph,
									 theme_semantic_color(tones[i]), false);
		// Picture above, caption underneath, in every theme. Re-applying the
		// layout also measures the caption against the picture's new width.
		gridpage_set_tile_orientation(home_grid, i, false);
	}
}

void audiobookshelfpage_init(gui_config_t *cfg) {
	config = cfg;
	abs_init();
	device_state_add_prepare_cb(absstream_prepare);
	streamturn_register_abandon(absstream_cancel);
	audiobookshelf_screen = screen();
	settingsrow_title(audiobookshelf_screen, cfg, "audiobookshelf");
	// The four ways into the library, in the order a listener reaches for
	// them. Two by three, sized from the space under the heading so there is
	// never a row to scroll to.
	const grid_entry_t home_entries[] = {
		{"audiobookshelf_continue_tile", &icon_menu_audiobook_continue, NULL, home_continue_action},
		{"audiobookshelf_libraries", &icon_menu_audiobook_library, NULL, home_libraries_action},
		{"audiobookshelf_search", &icon_search, NULL, home_search_action},
		{"audiobookshelf_saved", &icon_download, NULL, home_saved_action},
	};
	home_grid = gridpage_build(audiobookshelf_screen, cfg, home_entries, ABS_HOME_TILES, 2, 3, true);
	home_style_tiles();
	theme_register_refresh(home_style_tiles);
	player_sheet_attach_drag(audiobookshelf_screen, true);
	// The account is one tap from the tiles, in the corner where the Music and
	// Subsonic pages keep theirs: the gear.
	lv_obj_t *btn = lv_btn_create(audiobookshelf_screen);
	settingsrow_place_corner_button(btn, cfg, 0);
	lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_all(btn, 0, 0);
	lv_obj_t *icon = lv_image_create(btn);
	lv_image_set_src(icon, &icon_music_settings);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(icon, cfg);
	lv_obj_center(icon);
	lv_obj_add_event_cb(btn, menu_settings_btn_cb, LV_EVENT_CLICKED, NULL);
	// The heading reserves the corner place, or a long translation of
	// "Audiobookshelf" would run under the button.
	settingsrow_title_corner_slots(settingsrow_page_title(audiobookshelf_screen), cfg, 1);

	list_screen = screen();
	list_container = settingsrow_page(list_screen, cfg, "audiobookshelf");
	list_title = settingsrow_page_title(list_screen);
	player_sheet_attach_drag(list_container, true);
	switcher_set_back_guard(list_screen, list_back);
	switcher_set_back_guard_peek(list_screen, list_back_has_step);

	detail_screen = screen();
	detail_container = settingsrow_page(detail_screen, cfg, "audiobookshelf");
	detail_title = settingsrow_page_title(detail_screen);
	player_sheet_attach_drag(detail_container, true);

	saved_screen = screen();
	saved_container = settingsrow_page(saved_screen, cfg, "audiobookshelf_saved");
	saved_title = settingsrow_page_title(saved_screen);
	player_sheet_attach_drag(saved_container, true);

	build_settings();
	// Piggybacks on LVGL's existing event loop. Idle fetch workers themselves
	// sleep on conditions; this tiny two-Hz check does no REST/socket/file I/O.
	lv_timer_create(poll_cb, 500, NULL);
}
