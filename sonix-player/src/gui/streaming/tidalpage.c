#include "tidalpage.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>
#include <malloc.h>

#include "src/gui/board_profile.h"
#include "src/gui/library/medialist.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/popover.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/gui/streaming/stockkeys_ui.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/decode/growfile.h"
#include "src/system/playback/device_state.h"
#include "src/system/core/lang.h"
#include "src/system/core/config.h"
#include "src/system/playback/playlist.h"
#include "src/system/device/system.h"
#include "src/system/streaming/tidal.h"
#include "src/system/streaming/listcache.h"
#include "src/system/streaming/tidalcache.h"
#include "src/system/streaming/streamkeep.h"
#include "src/system/streaming/streamturn.h"
#include "src/system/streaming/tidalsync.h"
#include "src/system/device/power.h"
#include "src/system/core/utils.h"
#include "src/system/net/wifi.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/net/wifi.h"

#include <dirent.h>
#include <sys/stat.h>

// ---------------------------------------------------------------------------
// Tidal, front end.
//
// Shaped like the Qobuz page. Everything that talks to the network blocks (see
// tidal.h) and cannot run on the GUI thread: one worker, one slot for the job
// to do, and results come back via gui_post() (lv_async_call is not
// thread-safe, see gui.h). One slot rather than a queue -- if a second entry is
// tapped while the first is still loading, the second is the one that matters.
//
// Three things differ from Qobuz: login is a code typed elsewhere rather than a
// password; playlists are identified by UUID rather than by number; and a
// track's address is a manifest that can be a file or a list of segments, so it
// travels in a large struct instead of a string.
// ---------------------------------------------------------------------------

#define TIDAL_PAGE_LIMIT 50
// Cap on held entries: four pages, like the radio stations. Reaching the end
// asks for fifty more; past this cap the list really does stop, because every
// entry is static memory on a device with 64 MB in total.
#define TIDAL_MAX_HELD (4 * TIDAL_PAGE_LIMIT)


static lv_obj_t *login_screen;
lv_obj_t *tidal_list_screen;
#define list_screen tidal_list_screen
static lv_obj_t *search_screen;

// Global rather than behind a function: the Streaming grid wants the address
// of the variable (grid_entry_t.target), as for every other page.
lv_obj_t *tidal_screen;

// ---------------------------------------------------------------------------
// the worker
// ---------------------------------------------------------------------------

typedef enum {
	JOB_NONE = 0,
	JOB_LOGIN_BEGIN,
	JOB_LOGIN_POLL,
	JOB_SEARCH_TRACKS,
	JOB_SEARCH_ALBUMS,
	JOB_SEARCH_ARTISTS,
	JOB_ALBUM_TRACKS,
	JOB_ARTIST_ALBUMS,
	JOB_PLAYLIST_TRACKS,
	// The tracks of a playlist the account only keeps as a favourite. The same
	// request and the same rows as JOB_PLAYLIST_TRACKS, but a kind of its own:
	// the playlist is somebody else's, nothing can be taken out of it, and the
	// kind is what the row menu and the selection sheet go by.
	JOB_FAV_PLAYLIST_TRACKS,
	JOB_FAV_TRACKS,
	JOB_FAV_ALBUMS,
	JOB_FAV_ARTISTS,
	JOB_FAV_PLAYLISTS,
	JOB_USER_PLAYLISTS,
	JOB_FEATURED,
	JOB_SEARCH_PLAYLISTS,
	JOB_PLAY,
	JOB_BULK_DOWNLOAD,
	JOB_DOWNLOAD_ALBUM,
	JOB_DOWNLOAD_PLAYLIST,
} job_kind_t;

typedef struct {
	job_kind_t kind;
	char text[256];	  // search terms, or the title the list will carry
	char text2[64];	  // which showcase, for the featured lists
	// Album and playlist share one field: both identifiers are text (Tidal
	// playlists are named by UUID), and a job can never concern an album and a
	// playlist at the same time.
	char id_text[TIDAL_ID_MAX];
	long id;   // numeric identifier: artists only
	int index; // which track playback starts from; which showcase for the featured lists
	int offset; // which entry this page starts at: 0 = new list
} job_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static job_t pending;
static bool have_pending;
static bool worker_started;

// Job generation: when it changes, a late result belongs to a request nobody
// cares about any more and is discarded.
static unsigned job_serial;

// What came back. Only the worker writes here, and only while the GUI is not
// reading (it reads inside the async, which runs after the worker is done).
static tidal_track_t result_tracks[TIDAL_MAX_HELD];
// Bulk downloads do not need a track's cover URL or streaming metadata. Keep
// only what the worker uses instead of duplicating the full (1 KB cover URL)
// Tidal record for every selected track.
typedef struct {
	long id;
	char title[TIDAL_TITLE_MAX];
	char artist[TIDAL_NAME_MAX];
	char album[TIDAL_TITLE_MAX];
	char album_id[TIDAL_ID_MAX];
	char cover_uuid[40];
	int duration;
	int track_number;
	bool streamable;
} tidal_download_track_t;

// The API record stores a full, 1 KB artwork URL. The bulk queue keeps just
// the 36-character image UUID and rebuilds the URL when that track is saved.
static void tidal_cover_uuid_from_url(const char *url, char out[40]) {
	out[0] = '\0';
	const char *p = url ? strstr(url, "/images/") : NULL;
	if (!p) {
		return;
	}
	p += sizeof("/images/") - 1;
	const char *end = strrchr(p, '/');
	if (!end || end <= p) {
		return;
	}
	size_t n = 0;
	for (; p < end; p++) {
		if (n >= 36) {
			out[0] = '\0';
			return;
		}
		out[n++] = *p == '/' ? '-' : *p;
	}
	if (n != 36) {
		out[0] = '\0';
		return;
	}
	out[n] = '\0';
}

#define TIDAL_DOWNLOAD_MAX 1000

static pthread_mutex_t download_ui_lock = PTHREAD_MUTEX_INITIALIZER;
static tidal_download_track_t *download_queue;
static int download_queue_count;
static int download_queue_cap;
static char download_collection_title[160];
static int download_ui_at;
static bool download_cancel_requested;
static bool download_ui_saving;

static void download_queue_reset(const char *collection_title) {
	pthread_mutex_lock(&download_ui_lock);
	free(download_queue);
	download_queue = NULL;
	download_queue_count = 0;
	download_queue_cap = 0;
	download_ui_at = 0;
	download_cancel_requested = false;
	download_ui_saving = false;
	snprintf(download_collection_title, sizeof(download_collection_title), "%s",
			 collection_title ? collection_title : "");
	pthread_mutex_unlock(&download_ui_lock);
}

static bool download_queue_push(const tidal_track_t *track) {
	if (!track || track->id <= 0) {
		return false;
	}
	pthread_mutex_lock(&download_ui_lock);
	if (download_queue_count >= TIDAL_DOWNLOAD_MAX) {
		pthread_mutex_unlock(&download_ui_lock);
		return false;
	}
	if (download_queue_count == download_queue_cap) {
		int next = download_queue_cap ? download_queue_cap * 2 : 16;
		if (next > TIDAL_DOWNLOAD_MAX) {
			next = TIDAL_DOWNLOAD_MAX;
		}
		tidal_download_track_t *grown = realloc(download_queue, (size_t)next * sizeof(*grown));
		if (!grown) {
			pthread_mutex_unlock(&download_ui_lock);
			return false;
		}
		download_queue = grown;
		download_queue_cap = next;
	}
	tidal_download_track_t *dst = &download_queue[download_queue_count++];
	*dst = (tidal_download_track_t){
		.id = track->id, .duration = track->duration,
		.track_number = track->track_number, .streamable = track->streamable,
	};
	snprintf(dst->title, sizeof(dst->title), "%s", track->title);
	snprintf(dst->artist, sizeof(dst->artist), "%s", track->artist);
	snprintf(dst->album, sizeof(dst->album), "%s", track->album);
	snprintf(dst->album_id, sizeof(dst->album_id), "%s", track->album_id);
	tidal_cover_uuid_from_url(track->cover, dst->cover_uuid);
	pthread_mutex_unlock(&download_ui_lock);
	return true;
}
static tidal_album_t result_albums[TIDAL_MAX_HELD];
static tidal_artist_t result_artists[TIDAL_MAX_HELD];
static tidal_playlist_t result_playlists[TIDAL_MAX_HELD];
static int result_count;
static int result_from; // where the last page received starts (0 = new list)
// The result just delivered has not been read yet.
//
// The result_* buffers are a single slot, written by the worker and read by the
// GUI inside the async, so the worker waits for the result to be taken before
// picking up the next job. Code-based login polls every two seconds, fast
// enough for the next job to overwrite a result the GUI has not read yet.
//
// The wait is bounded: if the gui_post queue is full the message is dropped and
// nothing will ever take the result, and a permanently stuck page would be
// worse than one lost result.
static bool result_pending;
static pthread_cond_t result_taken = PTHREAD_COND_INITIALIZER;

static job_kind_t result_kind;
static char result_error[256];
static char result_title[160];
// Which playlist the tracks that just arrived belong to: the rows of a playlist
// can be taken out of it, and a row knows its position but not the playlist.
static char result_playlist_id[TIDAL_ID_MAX];

// The showcase that came back empty, as a slot among the three featured
// entries; -1 when it worked.
static int result_featured_gone = -1;

// What the list currently shows, so a tap on a row knows what to do.
static job_kind_t list_kind;

// Pagination, like the radio: the last page came back full, so another one may
// exist -- and only one request at a time.
static bool page_more;
static bool page_loading;

static void submit(const job_t *job) {
	pthread_mutex_lock(&job_lock);
	pending = *job;
	have_pending = true;
	job_serial++;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
}

// ---------------------------------------------------------------------------
// the busy veil
//
// Only for requests that lead to a list, and only because it stops a second
// entry being tapped while the first is arriving. It lasts as long as one HTTP
// request.
//
// Neither playback (the track starts while it downloads, see tidalcache_start)
// nor login raises it; login has its own spinner on the code page, which the
// veil would hide.
// ---------------------------------------------------------------------------

// A spinner in the middle of the screen, no text: understood without reading
// and needing no translation. The string callers pass is ignored.
static lv_obj_t *busy_layer;

static void busy_hide(void) {
	if (busy_layer) {
		lv_obj_set_hidden(busy_layer, true);
	}
}

static void busy_show(const char *text) {
	(void)text;
	if (!busy_layer) {
		return;
	}
	lv_obj_set_hidden(busy_layer, false);
	lv_obj_move_foreground(busy_layer);
}

static void build_busy_layer(void) {
	busy_layer = lv_obj_create(lv_layer_sys());
	lv_obj_set_size(busy_layer, lv_pct(100), lv_pct(100));
	lv_obj_set_pos(busy_layer, 0, 0);
	lv_obj_set_style_bg_color(busy_layer, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(busy_layer, LV_OPA_50, 0);
	lv_obj_set_style_border_width(busy_layer, 0, 0);
	lv_obj_set_style_radius(busy_layer, 0, 0);
	lv_obj_set_scrollable(busy_layer, false);
	lv_obj_set_hidden(busy_layer, true);
	lv_obj_set_flex_flow(busy_layer, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(busy_layer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	// White rather than the theme colour: the veil under it is 50% black over
	// any page, so the background here is dark in both themes.
	lv_obj_t *spin = spinner_create(busy_layer, &icon_loader_big);
	lv_obj_set_style_image_recolor(spin, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(spin, LV_OPA_COVER, 0);
}

// ---------------------------------------------------------------------------
// the result list
// ---------------------------------------------------------------------------

static lv_obj_t *list_container;
static lv_obj_t *list_title;
static lv_obj_t *list_empty;

static void rebuild_home(void);
static void row_clicked_cb(lv_event_t *e);
static void login_code_arrived(void);
static void login_poll_result(void);
static void login_failed(const char *why);
static void featured_gone(int slot);

// The list history lives at the end of the file, but job_done_cb() above
// decides whether to move it: the arrival of the result is what says whether
// the page actually opened.
static bool job_is_list(job_kind_t kind);
static void list_nav_commit(void);
static void list_nav_drop(void);

// the per-row menu
//
// Not every list has something to offer on a row, and those that do offer
// different things: search results add to favourites, the favourites lists
// remove (the favourite playlists too: one of those leaves the favourites and
// is never deleted), "My playlists" deletes. Three actions, two of them
// irreversible and therefore behind a confirmation.
// ---------------------------------------------------------------------------

static void run(const job_t *job, const char *waiting_text);

// A short notice when something is added to favourites: the list on screen
// does not change, so without a word nothing would be visible.
static void added_toast_async(void *user) {
	(void)user;
	toast_success("added_to_favourites");
}

typedef enum {
	ROW_MENU_NONE = 0,
	ROW_MENU_TRACK_ADD,	   // "add to favourites" on a track
	ROW_MENU_TRACK_REMOVE, // "remove from favourites" on a track
	// The same track, seen inside a playlist: it can also be taken out of it.
	ROW_MENU_PLAYLIST_TRACK,
	ROW_MENU_ALBUM_ADD,
	ROW_MENU_ALBUM_REMOVE,
	ROW_MENU_ARTIST_ADD,
	ROW_MENU_ARTIST_REMOVE,
	ROW_MENU_PLAYLIST_DELETE,
	// A playlist that is only a favourite leaves the favourites. It is never
	// deleted: it is not the account's to delete.
	ROW_MENU_PLAYLIST_UNFAVORITE,
	// A playlist found through search: read-only, with whole-playlist download.
	ROW_MENU_PLAYLIST_SEARCH,
} row_menu_t;

static row_menu_t row_menu_kind(job_kind_t kind) {
	switch (kind) {
	case JOB_SEARCH_TRACKS:
	case JOB_ALBUM_TRACKS:
	// Somebody else's playlist is read-only, like an album: its tracks can be
	// favourited and kept on the card, and that is all.
	case JOB_FAV_PLAYLIST_TRACKS:
		return ROW_MENU_TRACK_ADD;
	case JOB_PLAYLIST_TRACKS:
		return ROW_MENU_PLAYLIST_TRACK;
	case JOB_FAV_TRACKS:
		return ROW_MENU_TRACK_REMOVE;
	case JOB_SEARCH_ALBUMS:
	case JOB_ARTIST_ALBUMS:
	case JOB_FEATURED:
		return ROW_MENU_ALBUM_ADD;
	case JOB_FAV_ALBUMS:
		return ROW_MENU_ALBUM_REMOVE;
	case JOB_SEARCH_ARTISTS:
		return ROW_MENU_ARTIST_ADD;
	case JOB_FAV_ARTISTS:
		return ROW_MENU_ARTIST_REMOVE;
	case JOB_FAV_PLAYLISTS:
		return ROW_MENU_PLAYLIST_UNFAVORITE;
	case JOB_USER_PLAYLISTS:
		return ROW_MENU_PLAYLIST_DELETE;
	case JOB_SEARCH_PLAYLISTS:
		return ROW_MENU_PLAYLIST_SEARCH;
	default:
		return ROW_MENU_NONE;
	}
}

// The playlist being shown, when the list on screen is one. The removal needs
// it: the row knows its position but not which playlist it belongs to.
static char list_playlist_id[TIDAL_ID_MAX];

// The row the menu was opened on. Only one: the menu is modal.
static int menu_index = -1;

static char sync_message[192];

// Re-reads the list on screen: after removing a favourite or deleting a
// playlist, what is displayed is no longer true.
static void reload_current_list(void) {
	job_t job = {0};
	job.kind = list_kind;
	switch (list_kind) {
	case JOB_FAV_TRACKS:
	case JOB_FAV_ALBUMS:
	case JOB_FAV_ARTISTS:
	case JOB_FAV_PLAYLISTS:
	case JOB_USER_PLAYLISTS:
		run(&job, "loading");
		break;
	case JOB_PLAYLIST_TRACKS:
		// The same playlist again, now one entry shorter. It is the same job,
		// so the history sees a re-read and not a step forward.
		if (!list_playlist_id[0]) {
			break;
		}
		snprintf(job.id_text, sizeof(job.id_text), "%s", list_playlist_id);
		snprintf(job.text, sizeof(job.text), "%s", result_title);
		run(&job, "loading");
		break;
	default:
		break;
	}
}

static void sync_result_async(void *user) {
	bool reload = (bool)(intptr_t)user;
	if (sync_message[0]) {
		gui_notify_popup(sync_message);
		return;
	}
	if (reload) {
		reload_current_list();
	}
}

static void row_sync_done(bool ok, const char *error, void *user) {
	snprintf(sync_message, sizeof(sync_message), "%s",
			 ok ? "" : (error && error[0] ? error : tr("tidal_change_refused")));
	gui_post(sync_result_async, user);
}

// Adding to favourites does not change the list on screen (this happens from
// search results), so only success is reported.
static void row_added_done(bool ok, const char *error, void *user) {
	(void)user;
	snprintf(sync_message, sizeof(sync_message), "%s",
			 ok ? "" : (error && error[0] ? error : tr("tidal_change_refused")));
	gui_post(sync_result_async, (void *)(intptr_t)0);
	if (ok) {
		gui_post(added_toast_async, NULL);
	}
}

static void do_track_add(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	long id = result_tracks[menu_index].id;
	// The menu says Add only when the mirror says it is not there, so this
	// should not happen -- but a second request for a favourite and a second
	// "added" notice are worse than a tap that does nothing.
	if (tidalsync_is_favorite(id)) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_FAV_TRACKS); // the favourites list just changed
	tidalsync_favorite_toggle(id, true, row_added_done, NULL);
}

static void do_track_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_FAV_TRACKS);
	tidalsync_favorite_toggle(result_tracks[menu_index].id, false, row_sync_done, (void *)(intptr_t)1);
}

static void do_album_add(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	if (tidalsync_album_is_favorite(result_albums[menu_index].id)) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_FAV_ALBUMS);
	tidalsync_album_favorite(result_albums[menu_index].id_text, true, row_added_done, NULL);
}

static void do_album_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_FAV_ALBUMS);
	tidalsync_album_favorite(result_albums[menu_index].id_text, false, row_sync_done, (void *)(intptr_t)1);
}

static void do_artist_add(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	if (tidalsync_artist_is_favorite(result_artists[menu_index].id)) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_FAV_ARTISTS);
	tidalsync_artist_favorite(result_artists[menu_index].id, true, row_added_done, NULL);
}

static void do_artist_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_FAV_ARTISTS);
	tidalsync_artist_favorite(result_artists[menu_index].id, false, row_sync_done, (void *)(intptr_t)1);
}

// Taking a track out of the playlist it was opened in. The row's index is the
// entry's position in the playlist, which is what Tidal asks for.
static void do_playlist_track_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count || !list_playlist_id[0]) {
		return;
	}
	{
		// Both files the write made wrong: this playlist's rows, and the
		// account's list with its track count.
		char key[64];
		listcache_tidal_playlist_key(list_playlist_id, key, sizeof(key));
		listcache_drop(key);
		listcache_drop(LISTCACHE_TIDAL_PLAYLISTS);
	}
	tidalsync_playlist_track_remove(list_playlist_id, menu_index, row_sync_done, (void *)(intptr_t)1);
}

static void do_playlist_delete(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_PLAYLISTS);
	tidalsync_playlist_remove(result_playlists[menu_index].id, row_sync_done, (void *)(intptr_t)1);
}

// A favourited playlist leaves the favourites. Nothing is deleted: the playlist
// is somebody else's and stays where it is.
static void do_playlist_unfavorite(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	listcache_drop(LISTCACHE_TIDAL_FAV_PLAYLISTS);
	tidalsync_playlist_unfavorite(result_playlists[menu_index].id, row_sync_done, (void *)(intptr_t)1);
}

// ---------------------------------------------------------------------------
// choosing several rows
//
// A long press starts it, as on the Music page: a tap then chooses a row or lets
// it go, letting go of the last one ends it, and the list's corner trades its
// two buttons for the action this kind of list can take in bulk and the way out.
//
// What can be done in bulk is exactly what the row's own three dots do, with two
// exception that is not a bulk operation in disguise: a playlist's tracks are
// removed by position (each removal renumbers the ones after it), so that stays
// a single-row action. Lists with no row action at all -- a search's albums,
// the showcases -- take no selection.
//
// tidalsync takes one job at a time and the newest submission replaces the one
// waiting, so the chosen ids are walked one after another, each starting when the
// previous answer comes back. Firing them all at once would perform exactly one
// of them.
// ---------------------------------------------------------------------------

static bool selecting;
// One flag per row of the list on screen, or NULL outside the mode.
static unsigned char *chosen;
static int chosen_count;

// The row objects of the current fill, so a tick can be put on one without
// rebuilding the list (which would lose the scroll position under the finger).
static lv_obj_t *row_objs[TIDAL_MAX_HELD];
static lv_obj_t *row_checks[TIDAL_MAX_HELD];
static lv_obj_t *row_menus[TIDAL_MAX_HELD];

static lv_obj_t *sel_action_btn;
static lv_obj_t *sel_close_btn;
static lv_obj_t *list_download_btn;
// The layout numbers the list page's heading needs when the corner is taken.
static gui_config_t *page_cfg;

static void update_corner_buttons(void);

static void selection_stop(void);

static void row_tick_put(int index, bool on) {
	if (index < 0 || index >= TIDAL_MAX_HELD || !row_objs[index]) {
		return;
	}
	lv_obj_t *check = row_checks[index];
	if (!check) {
		check = lv_image_create(row_objs[index]);
		lv_obj_set_size(check, 32, 32);
		// The plain tick the file browser puts on a chosen row: the circled one
		// this used to show was a 36 px ring around its own tick, and at 22 px
		// the two ran into each other and read as a smudge.
		lv_image_set_src(check, &icon_check);
		lv_obj_add_style(check, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor(check, theme()->accent, 0);
		lv_obj_set_style_image_recolor_opa(check, LV_OPA_COVER, 0);
		theme_icon_fit_scale(check, &icon_check, 22);
		lv_obj_set_event_bubble(check, true);
		row_checks[index] = check;
	}
	lv_obj_set_hidden(check, !on);
}

static void selection_stop(void) {
	if (!selecting) {
		return;
	}
	selecting = false;
	for (int i = 0; i < TIDAL_MAX_HELD; i++) {
		if (row_checks[i]) {
			lv_obj_set_hidden(row_checks[i], true);
		}
		if (row_menus[i]) {
			lv_obj_set_hidden(row_menus[i], false);
		}
	}
	free(chosen);
	chosen = NULL;
	chosen_count = 0;
	update_corner_buttons();
}

// What the list on screen can do in bulk, or BULK_NONE when it can do nothing.
typedef enum {
	BULK_NONE,
	BULK_TRACK_ADD,
	BULK_TRACK_REMOVE,
	BULK_TRACK_DOWNLOAD,
	// A playlist's own tracks: removed by position, from the end of the list
	// backwards, because every removal renumbers the ones after it (see
	// bulk_step).
	BULK_PLAYLIST_REMOVE,
	BULK_ALBUM_ADD,
	BULK_ALBUM_REMOVE,
	BULK_ARTIST_ADD,
	BULK_ARTIST_REMOVE,
	BULK_PLAYLIST_DELETE,
	BULK_PLAYLIST_UNFAVORITE,
} bulk_kind_t;

static bulk_kind_t bulk_kind_for(job_kind_t kind) {
	switch (row_menu_kind(kind)) {
	case ROW_MENU_TRACK_ADD:
		return BULK_TRACK_ADD;
	case ROW_MENU_TRACK_REMOVE:
		return BULK_TRACK_REMOVE;
	case ROW_MENU_PLAYLIST_TRACK:
		return BULK_PLAYLIST_REMOVE;
	case ROW_MENU_ALBUM_ADD:
		return BULK_ALBUM_ADD;
	case ROW_MENU_ALBUM_REMOVE:
		return BULK_ALBUM_REMOVE;
	case ROW_MENU_ARTIST_ADD:
		return BULK_ARTIST_ADD;
	case ROW_MENU_ARTIST_REMOVE:
		return BULK_ARTIST_REMOVE;
	case ROW_MENU_PLAYLIST_DELETE:
		return BULK_PLAYLIST_DELETE;
	case ROW_MENU_PLAYLIST_UNFAVORITE:
		return BULK_PLAYLIST_UNFAVORITE;
	default:
		return BULK_NONE;
	}
}

static bool selection_start(void) {
	if (selecting) {
		return true;
	}
	if (result_count <= 0 || bulk_kind_for(list_kind) == BULK_NONE) {
		return false;
	}
	chosen = calloc((size_t)result_count, 1);
	if (!chosen) {
		return false;
	}
	selecting = true;
	chosen_count = 0;
	for (int i = 0; i < TIDAL_MAX_HELD; i++) {
		if (row_menus[i]) {
			lv_obj_set_hidden(row_menus[i], true);
		}
	}
	update_corner_buttons();
	return true;
}

// Chooses the row, or lets it go. Letting go of the last one leaves the mode.
static void selection_toggle(int index) {
	if (!selecting || !chosen || index < 0 || index >= result_count) {
		return;
	}
	chosen[index] = !chosen[index];
	if (chosen[index]) {
		chosen_count++;
	} else if (--chosen_count == 0) {
		selection_stop();
		return;
	}
	row_tick_put(index, chosen[index]);
}

// The ids of the chosen rows, gathered in the order they appear on screen.
static bulk_kind_t bulk_kind;
static bool bulk_running;
static bool bulk_failed;
static int bulk_at;
static int bulk_count;
static long bulk_track_ids[TIDAL_MAX_HELD];
static int bulk_positions[TIDAL_MAX_HELD]; // playlist rows: the position on screen
static long bulk_artist_ids[TIDAL_MAX_HELD];
static char bulk_album_ids[TIDAL_MAX_HELD][TIDAL_ID_MAX];
static char bulk_playlist_ids[TIDAL_MAX_HELD][TIDAL_ID_MAX];
static char bulk_message[192];

// Tidal downloads can span several tracks. Keep the queue position and cancel
// request synchronized with the worker; the progress itself comes from the
// cache downloader, which also serves foreground playback.
static lv_obj_t *download_veil;
static lv_obj_t *download_name;
static lv_obj_t *download_queue_label;
static lv_obj_t *download_bar;
static lv_obj_t *download_amount;
static lv_obj_t *download_cancel_button;
static lv_timer_t *download_timer;

static bool download_cancelled(void) {
	pthread_mutex_lock(&download_ui_lock);
	bool cancelled = download_cancel_requested;
	pthread_mutex_unlock(&download_ui_lock);
	return cancelled;
}

static void download_layer_hide(void) {
	pthread_mutex_lock(&download_ui_lock);
	download_ui_saving = false;
	pthread_mutex_unlock(&download_ui_lock);
	if (download_timer) {
		lv_timer_pause(download_timer);
	}
	if (download_veil) {
		lv_obj_set_hidden(download_veil, true);
	}
	power_hold_screen_on(false);
}

static void download_layer_poll(lv_timer_t *timer) {
	(void)timer;
	pthread_mutex_lock(&download_ui_lock);
	int at = download_ui_at;
	int total_tracks = download_queue_count;
	tidal_download_track_t track_snap = {0};
	bool have_track = download_queue && at >= 0 && at < total_tracks;
	if (have_track) {
		track_snap = download_queue[at];
	}
	char collection_title[sizeof(download_collection_title)];
	snprintf(collection_title, sizeof(collection_title), "%s", download_collection_title);
	bool saving = download_ui_saving;
	bool cancelled = download_cancel_requested;
	pthread_mutex_unlock(&download_ui_lock);

	if (have_track) {
		lv_label_set_text_fmt(download_name, "%s\n%s", track_snap.title, track_snap.artist);
		lv_label_set_text_fmt(download_queue_label, "%d / %d", at + 1, total_tracks);
	} else if (collection_title[0]) {
		lv_label_set_text(download_name, collection_title);
		lv_label_set_text(download_queue_label, "");
	}
	long id = tidalcache_downloading_id();
	long done = 0, total = 0;
	tidalcache_progress(&done, &total);
	if (saving) {
		lv_bar_set_mode(download_bar, LV_BAR_MODE_RANGE);
		lv_bar_set_value(download_bar, 1000, LV_ANIM_OFF);
		int phase = (int)((lv_tick_get() / 3) % 1560);
		int start = phase <= 780 ? phase : 1560 - phase;
		lv_bar_set_start_value(download_bar, start, LV_ANIM_OFF);
		lv_bar_set_value(download_bar, start + 220, LV_ANIM_OFF);
		lv_label_set_text(download_amount, tr("copying"));
		if (cancelled) lv_label_set_text(download_amount, tr("podcast_download_cancelling"));
		return;
	}
	if (total > 0) {
		lv_bar_set_mode(download_bar, LV_BAR_MODE_NORMAL);
		int permille = done >= total ? 1000 : (int)((int64_t)done * 1000 / total);
		if (permille < 0) permille = 0;
		if (permille > 1000) permille = 1000;
		lv_bar_set_value(download_bar, permille, LV_ANIM_OFF);
		lv_label_set_text_fmt(download_amount, "%.1f / %.1f MB \xC2\xB7 %d%%", (double)done / (1024.0 * 1024.0),
							  (double)total / (1024.0 * 1024.0), permille / 10);
	} else {
		// DASH tracks do not publish their final byte count. Keep a visible
		// moving range in the bar while the byte counter reports live progress.
		lv_bar_set_mode(download_bar, LV_BAR_MODE_RANGE);
		lv_bar_set_value(download_bar, 1000, LV_ANIM_OFF);
		int phase = (int)((lv_tick_get() / 3) % 1560);
		int start = phase <= 780 ? phase : 1560 - phase;
		lv_bar_set_start_value(download_bar, start, LV_ANIM_OFF);
		lv_bar_set_value(download_bar, start + 220, LV_ANIM_OFF);
		if (id) {
			lv_label_set_text_fmt(download_amount, "%.1f MB", (double)done / (1024.0 * 1024.0));
		} else {
			lv_label_set_text(download_amount, tr("loading"));
		}
	}
	if (cancelled) {
		lv_label_set_text(download_amount, tr("podcast_download_cancelling"));
	}
}

static void download_cancel_cb(lv_event_t *e) {
	(void)e;
	pthread_mutex_lock(&download_ui_lock);
	download_cancel_requested = true;
	int at = download_ui_at;
	long track_id = (download_queue && at >= 0 && at < download_queue_count) ? download_queue[at].id : 0;
	pthread_mutex_unlock(&download_ui_lock);
	if (track_id > 0) {
		tidalcache_cancel_background_download(track_id);
	}
	lv_obj_add_state(download_cancel_button, LV_STATE_DISABLED);
	lv_label_set_text(download_amount, tr("podcast_download_cancelling"));
}

static void download_layer_show(void) {
	pthread_mutex_lock(&download_ui_lock);
	download_ui_at = 0;
	download_cancel_requested = false;
	download_ui_saving = false;
	int total_tracks = download_queue_count;
	tidal_download_track_t first = {0};
	bool have_first = download_queue && total_tracks > 0;
	if (have_first) {
		first = download_queue[0];
	}
	char collection_title[sizeof(download_collection_title)];
	snprintf(collection_title, sizeof(collection_title), "%s", download_collection_title);
	pthread_mutex_unlock(&download_ui_lock);

	if (download_cancel_button) {
		lv_obj_clear_state(download_cancel_button, LV_STATE_DISABLED);
	}
	if (download_veil) {
		if (have_first) {
			lv_label_set_text_fmt(download_name, "%s\n%s", first.title, first.artist);
			lv_label_set_text_fmt(download_queue_label, "1 / %d", total_tracks);
		} else {
			lv_label_set_text(download_name, collection_title);
			lv_label_set_text(download_queue_label, "");
		}
		lv_bar_set_value(download_bar, 0, LV_ANIM_OFF);
		lv_label_set_text(download_amount, tr("loading"));
		lv_obj_set_hidden(download_veil, false);
		lv_obj_move_foreground(download_veil);
		power_hold_screen_on(true);
		lv_timer_reset(download_timer);
		lv_timer_resume(download_timer);
	}
}

static void build_download_layer(gui_config_t *cfg) {
	download_veil = lv_obj_create(lv_layer_top());
	lv_obj_set_size(download_veil, lv_pct(100), lv_pct(100));
	lv_obj_set_style_bg_color(download_veil, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(download_veil, LV_OPA_60, 0);
	lv_obj_set_style_border_width(download_veil, 0, 0);
	lv_obj_set_style_radius(download_veil, 0, 0);
	lv_obj_set_scrollable(download_veil, false);
	lv_obj_set_clickable(download_veil, true);
	lv_obj_set_hidden(download_veil, true);

	lv_obj_t *card = lv_obj_create(download_veil);
	lv_obj_set_size(card, cfg->screen_width - 2 * cfg->padding, LV_SIZE_CONTENT);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, 16, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, 20, 0);
	lv_obj_set_style_pad_row(card, 12, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_COLUMN);
	lv_obj_align(card, LV_ALIGN_CENTER, 0, cfg->top_bar_height / 2);

	lv_obj_t *title = lv_label_create(card);
	lv_label_set_text(title, tr("podcast_downloading"));
	lv_obj_add_style(title, &theme_style_text, 0);
	lv_obj_set_style_text_font(title, &font_ui_24, 0);

	download_queue_label = lv_label_create(card);
	lv_obj_add_style(download_queue_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(download_queue_label, &font_ui_18, 0);

	download_name = lv_label_create(card);
	lv_label_set_long_mode(download_name, LV_LABEL_LONG_DOT);
	lv_obj_set_width(download_name, lv_pct(100));
	lv_obj_set_style_max_height(download_name, 2 * lv_font_get_line_height(&font_ui_20), 0);
	lv_obj_add_style(download_name, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(download_name, &font_ui_20, 0);

	download_bar = lv_bar_create(card);
	lv_obj_set_size(download_bar, lv_pct(100), 12);
	lv_bar_set_range(download_bar, 0, 1000);
	lv_obj_set_style_bg_color(download_bar, theme()->surface_pressed, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(download_bar, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_bg_color(download_bar, theme()->accent, LV_PART_INDICATOR);
	lv_obj_set_style_radius(download_bar, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_radius(download_bar, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);

	download_amount = lv_label_create(card);
	lv_obj_add_style(download_amount, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(download_amount, &font_ui_18, 0);

	download_cancel_button = lv_btn_create(card);
	lv_obj_set_size(download_cancel_button, lv_pct(100), 56);
	lv_obj_set_style_radius(download_cancel_button, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(download_cancel_button, 0, 0);
	lv_obj_set_style_border_width(download_cancel_button, 0, 0);
	lv_obj_set_style_bg_color(download_cancel_button, theme()->surface_pressed, 0);
	lv_obj_add_event_cb(download_cancel_button, download_cancel_cb, LV_EVENT_CLICKED, NULL);
	lv_obj_t *cancel_label = lv_label_create(download_cancel_button);
	lv_label_set_text(cancel_label, tr("cancel"));
	lv_obj_set_style_text_font(cancel_label, &font_ui_22, 0);
	lv_obj_set_style_text_color(cancel_label, theme()->text_primary, 0);
	lv_obj_center(cancel_label);

	download_timer = lv_timer_create(download_layer_poll, 300, NULL);
	lv_timer_pause(download_timer);
}

static void bulk_finish(void) {
	bulk_running = false;
	// The list these writes touched is now wrong on the card.
	switch (bulk_kind) {
	case BULK_TRACK_ADD:
	case BULK_TRACK_REMOVE:
		listcache_drop(LISTCACHE_TIDAL_FAV_TRACKS);
		break;
	case BULK_PLAYLIST_REMOVE: {
		// The playlist's own copy on the card: the positions in it have just
		// changed, so it is dropped rather than patched.
		char key[64];
		listcache_tidal_playlist_key(list_playlist_id, key, sizeof(key));
		listcache_drop(key);
		break;
	}
	case BULK_ALBUM_ADD:
	case BULK_ALBUM_REMOVE:
		listcache_drop(LISTCACHE_TIDAL_FAV_ALBUMS);
		break;
	case BULK_ARTIST_ADD:
	case BULK_ARTIST_REMOVE:
		listcache_drop(LISTCACHE_TIDAL_FAV_ARTISTS);
		break;
	case BULK_PLAYLIST_DELETE:
		listcache_drop(LISTCACHE_TIDAL_PLAYLISTS);
		break;
	case BULK_PLAYLIST_UNFAVORITE:
		listcache_drop(LISTCACHE_TIDAL_FAV_PLAYLISTS);
		break;
	default:
		break;
	}
	bool added = bulk_kind == BULK_TRACK_ADD || bulk_kind == BULK_ALBUM_ADD || bulk_kind == BULK_ARTIST_ADD;
	bool downloaded = bulk_kind == BULK_TRACK_DOWNLOAD;
	bool cancelled = downloaded && download_cancelled();
	download_queue_reset(NULL);
	selection_stop();
	if (cancelled) {
		toast_plain("download_cancelled");
	} else if (bulk_failed) {
		toast_error(bulk_message[0] ? bulk_message : tr("tidal_change_refused"));
	} else if (added) {
		// The omissions change nothing on screen when adding, so without a word
		// the action would look like it did nothing.
		toast_success("added_to_favourites");
	} else if (downloaded) {
		toast_success("stream_keep_done");
	}
	// Removals leave the list on screen, additions leave it as it was. A
	// favourite added from a playlist's own selection does not touch that
	// playlist, so re-reading it would only throw the scroll position away;
	// every other addition is on a screen whose list does not change either
	// (a search, an album), where the re-read has always been a no-op.
	if (!added && !downloaded) {
		reload_current_list();
	}
}

static void bulk_step(void);

static void bulk_continue_async(void *user) {
	(void)user;
	bulk_at++;
	bulk_step();
}

static void bulk_one_done(bool ok, const char *error, void *user) {
	(void)user;
	if (!ok) {
		bulk_failed = true;
		if (error && error[0]) {
			snprintf(bulk_message, sizeof(bulk_message), "%s", error);
		}
	}
	gui_post(bulk_continue_async, NULL);
}

static void bulk_step(void) {
	if (bulk_at >= bulk_count) {
		bulk_finish();
		return;
	}
	switch (bulk_kind) {
	case BULK_TRACK_ADD:
		tidalsync_favorite_toggle(bulk_track_ids[bulk_at], true, bulk_one_done, NULL);
		break;
	case BULK_TRACK_REMOVE:
		tidalsync_favorite_toggle(bulk_track_ids[bulk_at], false, bulk_one_done, NULL);
		break;
	case BULK_PLAYLIST_REMOVE:
		// Backwards: the chosen positions were gathered in screen order, and
		// removing the last one first leaves every position still to come
		// where it was.
		tidalsync_playlist_track_remove(list_playlist_id, bulk_positions[bulk_count - 1 - bulk_at], bulk_one_done,
										NULL);
		break;
	case BULK_ALBUM_ADD:
		tidalsync_album_favorite(bulk_album_ids[bulk_at], true, bulk_one_done, NULL);
		break;
	case BULK_ALBUM_REMOVE:
		tidalsync_album_favorite(bulk_album_ids[bulk_at], false, bulk_one_done, NULL);
		break;
	case BULK_ARTIST_ADD:
		tidalsync_artist_favorite(bulk_artist_ids[bulk_at], true, bulk_one_done, NULL);
		break;
	case BULK_ARTIST_REMOVE:
		tidalsync_artist_favorite(bulk_artist_ids[bulk_at], false, bulk_one_done, NULL);
		break;
	case BULK_PLAYLIST_DELETE:
		tidalsync_playlist_remove(bulk_playlist_ids[bulk_at], bulk_one_done, NULL);
		break;
	case BULK_PLAYLIST_UNFAVORITE:
		tidalsync_playlist_unfavorite(bulk_playlist_ids[bulk_at], bulk_one_done, NULL);
		break;
	default:
		bulk_finish();
		break;
	}
}

static void bulk_confirmed_cb(void *user) {
	(void)user;
	if (!selecting || !chosen || bulk_running || bulk_count <= 0) {
		return;
	}
	bulk_running = true;
	bulk_step();
}

// The corner's tick asks what to do rather than doing it: a selection is a
// deliberate act, and the sheet names the act before anything is written to the
// account. Track rows can also be kept on the card; playlist tracks carry the
// same actions as well as their playlist-specific removal.
static const char *bulk_action_label(bulk_kind_t kind) {
	switch (kind) {
	case BULK_TRACK_ADD:
	case BULK_ALBUM_ADD:
	case BULK_ARTIST_ADD:
		return "medialist_add_to_favourites";
	case BULK_TRACK_REMOVE:
	case BULK_ALBUM_REMOVE:
	case BULK_ARTIST_REMOVE:
	case BULK_PLAYLIST_UNFAVORITE:
		return "remove_from_favourites";
	case BULK_TRACK_DOWNLOAD:
		return "trackmenu_keep_on_card";
	case BULK_PLAYLIST_REMOVE:
		return "medialist_remove_from_playlist";
	case BULK_PLAYLIST_DELETE:
		return "delete_playlist";
	default:
		return NULL;
	}
}

static void start_worker(void);
static void bulk_begin(bulk_kind_t kind);

static void bulk_sheet_action(void *user) {
	bulk_begin((bulk_kind_t)(intptr_t)user);
}

static void bulk_sheet_cb(lv_event_t *e) {
	lv_event_stop_bubbling(e);
	if (!selecting || !chosen || bulk_running) {
		return;
	}
	bool any = false;
	for (int i = 0; i < result_count && !any; i++) {
		any = chosen[i] != 0;
	}
	if (!any) {
		return;
	}
	popover_item_t items[3];
	memset(items, 0, sizeof(items));
	int count = 0;

	// The sheet holds what the row's own three dots hold. A playlist's track
	// has both of them -- favourite it, or take it out of this playlist -- and
	// offering only the removal in bulk made the second of the two
	// unrepresentable for more than one row.
	if (list_kind == JOB_PLAYLIST_TRACKS) {
		items[count].label = "medialist_add_to_favourites";
		items[count].action = bulk_sheet_action;
		items[count].user = (void *)(intptr_t)BULK_TRACK_ADD;
		count++;
		items[count].label = "medialist_remove_from_playlist";
		items[count].action = bulk_sheet_action;
		items[count].user = (void *)(intptr_t)BULK_PLAYLIST_REMOVE;
		count++;
		items[count].label = "trackmenu_keep_on_card";
		items[count].action = bulk_sheet_action;
		items[count].user = (void *)(intptr_t)BULK_TRACK_DOWNLOAD;
		count++;
	} else {
		bulk_kind_t kind = bulk_kind_for(list_kind);
		const char *label = bulk_action_label(kind);
		if (!label) {
			return;
		}
		items[count].label = label;
		items[count].action = bulk_sheet_action;
		items[count].user = (void *)(intptr_t)kind;
		count++;
		if (list_kind == JOB_SEARCH_TRACKS || list_kind == JOB_ALBUM_TRACKS || list_kind == JOB_FAV_TRACKS ||
			list_kind == JOB_FAV_PLAYLIST_TRACKS) {
			items[count].label = "trackmenu_keep_on_card";
			items[count].action = bulk_sheet_action;
			items[count].user = (void *)(intptr_t)BULK_TRACK_DOWNLOAD;
			count++;
		}
	}
	popover_show(lv_event_get_current_target(e), items, count);
}

static bool job_is_download(job_kind_t kind) {
	return kind == JOB_BULK_DOWNLOAD || kind == JOB_DOWNLOAD_ALBUM || kind == JOB_DOWNLOAD_PLAYLIST;
}

static void bulk_begin(bulk_kind_t kind) {
	if (!selecting || !chosen || bulk_running) {
		return;
	}
	bulk_kind = kind;
	bulk_at = 0;
	bulk_count = 0;
	bulk_failed = false;
	bulk_message[0] = '\0';
	if (bulk_kind == BULK_TRACK_DOWNLOAD) {
		download_queue_reset(NULL);
	}

	for (int i = 0; i < result_count && bulk_count < TIDAL_MAX_HELD; i++) {
		if (!chosen[i]) {
			continue;
		}
		switch (bulk_kind) {
		case BULK_TRACK_ADD:
		case BULK_TRACK_REMOVE:
		case BULK_TRACK_DOWNLOAD:
			if (result_tracks[i].id > 0) {
				if (bulk_kind == BULK_TRACK_DOWNLOAD) {
					if (download_queue_push(&result_tracks[i])) {
						bulk_count++;
					}
				} else {
					bulk_track_ids[bulk_count++] = result_tracks[i].id;
				}
			}
			break;
		case BULK_PLAYLIST_REMOVE:
			bulk_positions[bulk_count++] = i;
			break;
		case BULK_ALBUM_ADD:
		case BULK_ALBUM_REMOVE:
			if (result_albums[i].id_text[0]) {
				snprintf(bulk_album_ids[bulk_count], TIDAL_ID_MAX, "%s", result_albums[i].id_text);
				bulk_count++;
			}
			break;
		case BULK_ARTIST_ADD:
		case BULK_ARTIST_REMOVE:
			if (result_artists[i].id > 0) {
				bulk_artist_ids[bulk_count++] = result_artists[i].id;
			}
			break;
		case BULK_PLAYLIST_DELETE:
		case BULK_PLAYLIST_UNFAVORITE:
			if (result_playlists[i].id[0]) {
				snprintf(bulk_playlist_ids[bulk_count++], TIDAL_ID_MAX, "%s", result_playlists[i].id);
			}
			break;
		default:
			selection_stop();
			return;
		}
	}

	if (bulk_count == 0) {
		selection_stop();
		return;
	}
	if (bulk_kind == BULK_PLAYLIST_DELETE) {
		confirm_show("system_are_you_sure", NULL, "delete", bulk_confirmed_cb, NULL);
		return;
	}
	// Asked about as well, where a selection of favourite tracks, albums or
	// artists is not: those can be searched for and put back, and a playlist
	// cannot -- nothing in this player favourites one, so what a slip of the
	// finger takes out stays out until it is favourited again in one of
	// Tidal's own apps.
	if (bulk_kind == BULK_PLAYLIST_UNFAVORITE) {
		confirm_show("remove_from_favourites_2", NULL, "remove", bulk_confirmed_cb, NULL);
		return;
	}
	if (bulk_kind == BULK_TRACK_DOWNLOAD) {
		job_t job = {0};
		job.kind = JOB_BULK_DOWNLOAD;
		bulk_running = true;
		start_worker();
		download_layer_show();
		submit(&job);
		return;
	}
	bulk_running = true;
	bulk_step();
}

static void bulk_cancel_cb(lv_event_t *e) {
	(void)e;
	selection_stop();
}

// A long press on a row of a list that can act in bulk. The lift that ends the
// press would otherwise arrive as a click and take the row straight back out.
static void row_long_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= result_count) {
		return;
	}
	if (bulk_kind_for(list_kind) == BULK_NONE) {
		return; // nothing to do to this list in bulk
	}
	lv_indev_t *indev = lv_indev_active();
	if (indev) {
		lv_indev_wait_release(indev);
	}
	if (!selection_start()) {
		return;
	}
	if (!chosen[index]) {
		selection_toggle(index);
	}
}

// The two destructive actions ask first: an accidental tap on the three dots
// must not delete a playlist.
static void ask_track_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[TIDAL_TITLE_MAX + 64];
	snprintf(message, sizeof(message), tr("will_no_longer_be_one_of"),
			 result_tracks[menu_index].title);
	confirm_show("remove_from_favourites_2", message, "remove", do_track_remove, NULL);
}

static void ask_album_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[TIDAL_TITLE_MAX + 64];
	snprintf(message, sizeof(message), tr("will_no_longer_be_one_of_2"),
			 result_albums[menu_index].title);
	confirm_show("remove_from_favourites_2", message, "remove", do_album_remove, NULL);
}

static void ask_artist_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[TIDAL_NAME_MAX + 96];
	snprintf(message, sizeof(message), tr("will_no_longer_be_one_of_your_artists"),
			 result_artists[menu_index].name);
	confirm_show("remove_from_favourites_2", message, "remove", do_artist_remove, NULL);
}

static void ask_playlist_track_remove(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[TIDAL_TITLE_MAX + 96];
	snprintf(message, sizeof(message), tr("will_be_removed_from_the_playlist"),
			 result_tracks[menu_index].title);
	confirm_show("medialist_remove_from_playlist_2", message, "remove", do_playlist_track_remove, NULL);
}

static void ask_playlist_delete(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[TIDAL_TITLE_MAX + 64];
	snprintf(message, sizeof(message), tr("tidal_delete_playlist_confirm_note"),
			 result_playlists[menu_index].name);
	confirm_show("delete_the_playlist", message, "delete", do_playlist_delete, NULL);
}

// The same question the other three favourites ask, and not the one above: this
// playlist is not deleted, and the words must not say it is.
static void ask_playlist_unfavorite(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	char message[TIDAL_TITLE_MAX + 96];
	snprintf(message, sizeof(message), tr("will_no_longer_be_one_of_your_playlists"),
			 result_playlists[menu_index].name);
	confirm_show("remove_from_favourites_2", message, "remove", do_playlist_unfavorite, NULL);
}

static void download_one_track(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count || bulk_running) {
		return;
	}
	const tidal_track_t *track = &result_tracks[menu_index];
	if (!track->streamable) {
		gui_notify_popup(tr("stream_not_in_subscription"));
		return;
	}

	download_queue_reset(NULL);
	if (!download_queue_push(track)) {
		return;
	}
	bulk_kind = BULK_TRACK_DOWNLOAD;
	bulk_at = 0;
	bulk_count = 1;
	bulk_failed = false;
	bulk_message[0] = '\0';
	bulk_running = true;
	start_worker();
	download_layer_show();
	job_t job = {0};
	job.kind = JOB_BULK_DOWNLOAD;
	submit(&job);
}

static void download_collection(job_kind_t kind, const char *id_text, const char *title) {
	if (bulk_running || !id_text || !id_text[0]) {
		return;
	}
	download_queue_reset(title);
	bulk_kind = BULK_TRACK_DOWNLOAD;
	bulk_at = 0;
	bulk_count = 0;
	bulk_failed = false;
	bulk_message[0] = '\0';
	bulk_running = true;
	start_worker();
	download_layer_show();
	job_t job = {0};
	job.kind = kind;
	snprintf(job.id_text, sizeof(job.id_text), "%s", id_text);
	snprintf(job.text, sizeof(job.text), "%s", title ? title : "");
	submit(&job);
}

static void download_album_row(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	download_collection(JOB_DOWNLOAD_ALBUM, result_albums[menu_index].id_text, result_albums[menu_index].title);
}

static void download_playlist_row(void *user) {
	(void)user;
	if (menu_index < 0 || menu_index >= result_count) {
		return;
	}
	download_collection(JOB_DOWNLOAD_PLAYLIST, result_playlists[menu_index].id, result_playlists[menu_index].name);
}

static void row_menu_cb(lv_event_t *e) {
	lv_event_stop_bubbling(e); // the tap belongs to the menu, not the row
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}

	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= result_count) {
		return;
	}
	menu_index = index;

	popover_item_t items[3];
	memset(items, 0, sizeof(items));
	int count = 1;
	bool track_row = false;

	switch (row_menu_kind(list_kind)) {
	case ROW_MENU_TRACK_ADD:
		track_row = true;
		// A track already in favourites is offered for removal, not for
		// adding again.
		if (tidalsync_is_favorite(result_tracks[index].id)) {
			items[0].label = "remove_from_favourites";
			items[0].action = ask_track_remove;
		} else {
			items[0].label = "medialist_add_to_favourites";
			items[0].action = do_track_add;
		}
		break;
	case ROW_MENU_TRACK_REMOVE:
		track_row = true;
		items[0].label = "remove_from_favourites";
		items[0].action = ask_track_remove;
		break;
	case ROW_MENU_PLAYLIST_TRACK:
		track_row = true;
		// Both things one can do with a track that is in a playlist: favourite
		// it, or take it out of this playlist.
		if (tidalsync_is_favorite(result_tracks[index].id)) {
			items[0].label = "remove_from_favourites";
			items[0].action = ask_track_remove;
		} else {
			items[0].label = "medialist_add_to_favourites";
			items[0].action = do_track_add;
		}
		items[1].label = "medialist_remove_from_playlist";
		items[1].action = ask_playlist_track_remove;
		count = 2;
		break;
	case ROW_MENU_ALBUM_ADD:
		// The favourites mirror decides, not the list the row came from: an
		// album favourited from search is a favourite in the next search too.
		if (tidalsync_album_is_favorite(result_albums[index].id)) {
			items[0].label = "remove_from_favourites";
			items[0].action = ask_album_remove;
		} else {
			items[0].label = "medialist_add_to_favourites";
			items[0].action = do_album_add;
		}
		items[1].label = "tidal_download_album";
		items[1].action = download_album_row;
		count = 2;
		break;
	case ROW_MENU_ALBUM_REMOVE:
		items[0].label = "remove_from_favourites";
		items[0].action = ask_album_remove;
		items[1].label = "tidal_download_album";
		items[1].action = download_album_row;
		count = 2;
		break;
	case ROW_MENU_ARTIST_ADD:
		if (tidalsync_artist_is_favorite(result_artists[index].id)) {
			items[0].label = "remove_from_favourites";
			items[0].action = ask_artist_remove;
		} else {
			items[0].label = "medialist_add_to_favourites";
			items[0].action = do_artist_add;
		}
		break;
	case ROW_MENU_ARTIST_REMOVE:
		items[0].label = "remove_from_favourites";
		items[0].action = ask_artist_remove;
		break;
	case ROW_MENU_PLAYLIST_DELETE:
		items[0].label = "delete_playlist";
		items[0].action = ask_playlist_delete;
		items[1].label = "tidal_download_playlist";
		items[1].action = download_playlist_row;
		count = 2;
		break;
	case ROW_MENU_PLAYLIST_UNFAVORITE:
		items[0].label = "remove_from_favourites";
		items[0].action = ask_playlist_unfavorite;
		items[1].label = "tidal_download_playlist";
		items[1].action = download_playlist_row;
		count = 2;
		break;
	case ROW_MENU_PLAYLIST_SEARCH:
		items[0].label = "tidal_download_playlist";
		items[0].action = download_playlist_row;
		break;
	default:
		return;
	}
	if (track_row && result_tracks[index].streamable) {
		items[count].label = "trackmenu_keep_on_card";
		items[count].action = download_one_track;
		count++;
	}

	popover_show(lv_event_get_current_target(e), items, count);
}

// Side length of a row thumbnail.
//
// 60 px on the 480-px players, 38 on the 240-px V1. The old 88 px row carried a
// 60 px sleeve, which on the V1 showed two and a half tracks per screen and cut
// the artist's name off at the first word: the music tab's own rows are 44 px
// with a 36 px sleeve (see medialist.c) and that is the density to match here.
#define ROW_THUMB bp_pick(38, 60)
#define ROW_HEIGHT bp_pick(52, 88)
#define ROW_TITLE_FONT (bp_is_tempotec_v1() ? &font_ui_18 : &font_ui_22)
#define ROW_DETAIL_FONT (bp_is_tempotec_v1() ? &font_ui_14 : &font_ui_18)

// Row cover art.
//
// The loader has twelve slots and a list can hold up to TIDAL_MAX_HELD rows, so
// slots are a shared pool, not an assigned seat: they go to the rows that are
// visible and move to new ones on scroll.
//
// The loader is the Qobuz one, which is fine: it names cached images by the
// MD5 of the URL, so the two services cannot collide even by accident (see
// qobuzart.h). The URLs here are built by tidal.c from a UUID and are short,
// well within QOBUZART_URL_MAX.
static lv_obj_t *row_thumbs[TIDAL_MAX_HELD];
static char row_cover_url[TIDAL_MAX_HELD][QOBUZART_URL_MAX];
static cover_image_t row_images[TIDAL_MAX_HELD];
static bool row_has_image[TIDAL_MAX_HELD];

// This row already asked for its cover and did not get one: dead URL, image
// that will not decode, host that does not answer. The reload pass restarts
// every time a slot frees up, so without this one broken row would be asked for
// forever and keep a slot from the rows that can be served.
static bool row_art_failed[TIDAL_MAX_HELD];

// The token claiming the art slots for this page: only its address matters,
// never its value. See qobuzart.h.
static const char tidal_art_owner;

// Which row owns each slot right now, -1 = free.
static int slot_owner[QOBUZART_SLOTS];

// Timer that collects covers as they arrive. It lives exactly as long as the
// requests do: resumed when a slot is taken (art_wake()) and pausing itself
// when the last one frees, so it costs nothing when no art is in flight.
static lv_timer_t *art_timer;

static bool art_any_pending(void) {
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		if (slot_owner[i] >= 0) {
			return true;
		}
	}
	return false;
}

static void art_wake(void) {
	if (art_timer) {
		lv_timer_resume(art_timer);
	}
}

static void art_release_slot(int slot) {
	if (slot < 0 || slot >= QOBUZART_SLOTS) {
		return;
	}
	qobuzart_release(&tidal_art_owner, slot);
	slot_owner[slot] = -1;
}

// Finished thumbnails are collected here periodically, in the same shape as
// the local cover loader: the thread works, the list draws, and whatever is
// ready appears on the next pass.
static void art_request_visible(void);

static void art_poll_cb(lv_timer_t *timer) {
	bool freed = false;
	if (!art_any_pending()) {
		lv_timer_pause(timer); // nothing in flight: art_wake() resumes it
		return;
	}

	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		int row = slot_owner[slot];
		if (row < 0 || row >= TIDAL_MAX_HELD || !row_thumbs[row]) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (!qobuzart_take(&tidal_art_owner, slot, &image, &finished)) {
			if (finished) {
				row_art_failed[row] = true; // failed: never ask again
				freed = true;
				slot_owner[slot] = -1; // nothing to show: slot back to the pool
			}
			continue;
		}

		cover_free(&row_images[row]);
		row_images[row] = image;
		row_has_image[row] = true;
		// The grey note placeholder was recoloured by the theme; a real cover
		// must keep its own colours or it becomes a solid square.
		lv_obj_remove_style(row_thumbs[row], &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_TRANSP, 0);
		lv_obj_set_style_radius(row_thumbs[row], 6, 0);
		lv_obj_set_style_clip_corner(row_thumbs[row], true, 0);
		lv_image_set_src(row_thumbs[row], &row_images[row].dsc);
		lv_image_set_scale(row_thumbs[row], LV_SCALE_NONE); // arrived at ROW_THUMB

		// Served: the slot returns to the pool for the next row.
		slot_owner[slot] = -1;
		freed = true;
	}

	// A freed slot must be handed out again immediately. There are more rows
	// than slots, so art_request_visible() serves what it can and returns;
	// without this pass the rows beyond the twelfth would only be asked for
	// again on the next scroll, and never at all if the last scroll happened
	// while every slot was busy.
	if (freed) {
		art_request_visible();
	}

}

// Requests covers for the visible rows plus a margin above and below, so slow
// scrolling finds them already there. Called on fill and on every scroll.
static void art_request_visible(void) {
	if (!list_container) {
		return;
	}

	int32_t view_top = lv_obj_get_scroll_y(list_container);
	int32_t view_height = lv_obj_get_height(list_container);
	int32_t margin = view_height / 2;

	uint32_t children = lv_obj_get_child_count(list_container);
	for (uint32_t c = 0; c < children && c < TIDAL_MAX_HELD; c++) {
		int row = (int)c;
		if (!row_thumbs[row] || row_has_image[row] || row_art_failed[row] || !row_cover_url[row][0]) {
			continue;
		}

		lv_obj_t *widget = lv_obj_get_child(list_container, (int32_t)c);
		int32_t y = lv_obj_get_y(widget);
		int32_t h = lv_obj_get_height(widget);
		if (y + h < view_top - margin || y > view_top + view_height + margin) {
			continue; // too far away to be worth a request
		}

		// Already queued for this row?
		bool queued = false;
		for (int slot = 0; slot < QOBUZART_SLOTS && !queued; slot++) {
			queued = slot_owner[slot] == row;
		}
		if (queued) {
			continue;
		}

		int free_slot = -1;
		for (int slot = 0; slot < QOBUZART_SLOTS && free_slot < 0; slot++) {
			if (slot_owner[slot] < 0) {
				free_slot = slot;
			}
		}
		if (free_slot < 0) {
			return; // all busy: the rest on the next pass
		}

		slot_owner[free_slot] = row;
		art_wake();
		qobuzart_request(&tidal_art_owner, "tidal-cache", free_slot, row_cover_url[row], ROW_THUMB);
	}
}

static void maybe_load_more(void);

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
	maybe_load_more();
}

// The rows all go at once (lv_obj_clean): the pointers have to be forgotten
// first, or the thumbnail pass writes to dead objects.
static void art_forget_rows(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < TIDAL_MAX_HELD; row++) {
		row_thumbs[row] = NULL;
		row_cover_url[row][0] = '\0';
		row_has_image[row] = false;
		row_art_failed[row] = false;
		cover_free(&row_images[row]);
	}
}

// Gives the decoded thumbnails back without taking the list apart.
//
// Not art_forget_rows(): that one is only safe because an lv_obj_clean()
// follows it immediately, so the widgets pointing at the freed pixels are
// destroyed before anything can draw them. Here the rows survive -- coming back
// to the page finds the list where it was left -- so every widget goes back to
// the grey note first, with the note's styles on and the photograph's off.
//
// row_art_failed is deliberately NOT cleared: a cover that would not download
// still will not, and clearing it would send the same failing requests again at
// every visit.
static void art_drop_pictures(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row < TIDAL_MAX_HELD; row++) {
		if (row_thumbs[row] && row_has_image[row]) {
			lv_image_set_src(row_thumbs[row], &icon_music2);
			theme_icon_fit_scale(row_thumbs[row], &icon_music2, 32);
			lv_obj_add_style(row_thumbs[row], &theme_style_icon, 0);
			lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_COVER, 0);
			lv_obj_set_style_clip_corner(row_thumbs[row], false, 0);
			lv_obj_set_style_radius(row_thumbs[row], 0, 0);
		}
		row_has_image[row] = false;
		cover_free(&row_images[row]);
	}
}

// Two hundred rows of 60x60 is 1.4 MB, held until the list is rebuilt, so the
// pictures are given back a while after the page is left. Not the moment it is
// left: tapping a track goes to the player and coming straight back is the
// ordinary way to use this page, and freeing on the way out would re-read and
// re-decode a dozen pictures every time a track is played.
#define ART_DROP_DELAY_MS 20000

static lv_timer_t *art_drop_timer;

static void art_drop_cb(lv_timer_t *timer) {
	lv_timer_pause(timer);
	art_drop_pictures();

	// And back to the kernel, not merely back to the arena. A thumbnail is
	// 7200 bytes, well under the 96 kB mmap threshold main.c sets, so the
	// thumbnails come out of the heap rather than out of their own mappings
	// and freeing them alone leaves the arena holding the space.
	malloc_trim(0);
}

static void list_loaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_pause(art_drop_timer); // back before the wait ran out
	}
	if (!list_container) {
		return; // the screen exists before the page inside it does
	}
	// Whatever was given back while the page was away is asked for again. Free
	// when nothing was dropped: every row still holding its picture is skipped.
	art_wake();
	lv_obj_update_layout(list_container);
	art_request_visible();
}

static void list_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_reset(art_drop_timer);
		lv_timer_resume(art_drop_timer);
	}
}

// A list row: name on top, detail below, and where needed the three dots on
// the right.
//
// The two labels form a flex column with a declared gap, each exactly one line
// high: that is what forces an ellipsis as the only outcome for text that is
// too long, instead of letting it wrap over the subtitle.
static lv_obj_t *make_row(const char *name, const char *detail, const char *cover_url, bool dimmed, int index) {
	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_size(row, lv_pct(100), ROW_HEIGHT);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, bp_pick(10, 12), 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_hor(row, bp_pick(5, 16), 0);
	lv_obj_set_style_pad_ver(row, 0, 0);
	lv_obj_set_style_pad_column(row, bp_pick(6, 8), 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	// The gestures (back, and pulling in the player) often start on a row, and
	// a button keeps the press to itself: without this neither drag works on
	// the lists.
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);
	// The long press starts a selection, where the list has something to do to
	// several rows at once (see "choosing several rows").
	lv_obj_add_event_cb(row, row_long_cb, LV_EVENT_LONG_PRESSED, (void *)(intptr_t)index);
	// Kept so a tick can be put on the row when it is chosen, without rebuilding
	// the list and losing the scroll position.
	if (index >= 0 && index < TIDAL_MAX_HELD) {
		row_objs[index] = row;
	}

	// The cover, where there is a URL for it. Starts as the grey note and
	// becomes the real image once the thread has downloaded it, so the list is
	// readable at once without waiting for the network.
	if (cover_url && cover_url[0] && index < TIDAL_MAX_HELD) {
		lv_obj_t *thumb = lv_image_create(row);
		lv_obj_set_size(thumb, ROW_THUMB, ROW_THUMB);
		lv_image_set_inner_align(thumb, LV_IMAGE_ALIGN_CENTER);
		lv_image_set_src(thumb, &icon_music2);
		theme_icon_fit_scale(thumb, &icon_music2, 32);
		lv_obj_add_style(thumb, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(thumb, LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(thumb, true);
		row_thumbs[index] = thumb;
		snprintf(row_cover_url[index], sizeof(row_cover_url[0]), "%s", cover_url);
	}

	lv_obj_t *texts = lv_obj_create(row);
	lv_obj_set_flex_grow(texts, 1);
	lv_obj_set_height(texts, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(texts, 0, 0);
	lv_obj_set_style_border_width(texts, 0, 0);
	lv_obj_set_style_pad_all(texts, 0, 0);
	lv_obj_set_style_pad_row(texts, bp_pick(2, 6), 0); // breathing room between title and subtitle
	lv_obj_set_scrollable(texts, false);
	lv_obj_set_event_bubble(texts, true);
	lv_obj_set_flex_flow(texts, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(texts, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *label = lv_label_create(texts);
	lv_label_set_text(label, name);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_set_height(label, lv_font_get_line_height(ROW_TITLE_FONT));
	lv_obj_add_style(label, &theme_style_text, 0);
	lv_obj_set_style_text_font(label, ROW_TITLE_FONT, 0);

	// A track the subscription does not cover stays in the list but reads as
	// unplayable: hiding it would leave a gap in the album with no explanation.
	if (dimmed) {
		lv_obj_set_style_text_color(label, theme()->text_secondary, 0);
	}

	if (detail && detail[0]) {
		lv_obj_t *sub = lv_label_create(texts);
		lv_label_set_text(sub, detail);
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(sub, lv_pct(100));
		lv_obj_set_height(sub, lv_font_get_line_height(ROW_DETAIL_FONT));
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(sub, ROW_DETAIL_FONT, 0);
	}

	// The three dots, where the list has something to offer on a single entry.
	if (row_menu_kind(result_kind) != ROW_MENU_NONE) {
		lv_obj_t *menu_btn = lv_btn_create(row);
		lv_obj_set_size(menu_btn, bp_pick(32, 44), bp_pick(32, 44));
		lv_obj_set_style_bg_opa(menu_btn, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(menu_btn, 0, 0);
		lv_obj_set_style_shadow_width(menu_btn, 0, 0);
		lv_obj_set_style_pad_all(menu_btn, 0, 0);
		// A few pixels of grace all round: two dots are a narrow target, and a
		// tap that lands just outside the 32 px square used to be a tap on the
		// row, which opened the album or played the track instead of the menu.
		lv_obj_set_ext_click_area(menu_btn, bp_pick(7, 10));
		if (index >= 0 && index < TIDAL_MAX_HELD) {
			row_menus[index] = menu_btn;
			lv_obj_set_hidden(menu_btn, selecting);
		}
		lv_obj_add_event_cb(menu_btn, row_menu_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

		lv_obj_t *dots = lv_image_create(menu_btn);
		lv_image_set_src(dots, &icon_ellipsis_vertical);
		lv_obj_add_style(dots, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(dots, LV_OPA_COVER, 0);
		// 22 px of glyph in the 32 px target: the source is 36, and unscaled it
		// drew past the button's own edges, so the ends of the dots were not
		// part of the thing they looked like they belonged to.
		theme_icon_fit_scale(dots, &icon_ellipsis_vertical, 22);
		lv_obj_center(dots);
	}

	return row;
}

// `from` is the first row to create: 0 rebuilds everything, a higher value
// appends the new rows at the bottom without touching the others -- which is
// what keeps the scroll position steady when the next page arrives.
static void fill_list(int from) {
	if (from == 0) {
		// The flags describe rows that are about to go: entry 3 of this list is
		// not entry 3 of the next. Ended before the widgets are cleaned, so the
		// ticks it hides are still real objects.
		selection_stop();
		art_forget_rows();
		lv_obj_clean(list_container);
		for (int i = 0; i < TIDAL_MAX_HELD; i++) {
			row_objs[i] = NULL;
			row_checks[i] = NULL;
			row_menus[i] = NULL;
		}
	}
	list_kind = result_kind;

	for (int i = from; i < result_count; i++) {
		char detail[400];

		switch (result_kind) {
		case JOB_SEARCH_TRACKS:
		case JOB_ALBUM_TRACKS:
		case JOB_PLAYLIST_TRACKS:
		case JOB_FAV_PLAYLIST_TRACKS:
		case JOB_FAV_TRACKS: {
			const tidal_track_t *t = &result_tracks[i];
			char length[16];
			format_row_duration(t->duration, length, sizeof(length));
			if (!t->streamable) {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %s", t->artist, tr("not_included"));
			} else if (t->hires && t->sample_rate > 0) {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %d bit %d kHz \xC2\xB7 %s", t->artist, t->bit_depth,
						 t->sample_rate / 1000, length);
			} else {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %s", t->artist, length);
			}
			make_row(t->title, detail, t->cover, !t->streamable, i);
			break;
		}
		case JOB_SEARCH_ALBUMS:
		case JOB_FAV_ALBUMS:
		case JOB_ARTIST_ALBUMS:
		case JOB_FEATURED: {
			const tidal_album_t *a = &result_albums[i];
			snprintf(detail, sizeof(detail), "%s%s%s", a->artist, a->released[0] ? " \xC2\xB7 " : "", a->released);
			make_row(a->title, detail, a->cover, false, i);
			break;
		}
		case JOB_SEARCH_ARTISTS:
		case JOB_FAV_ARTISTS: {
			const tidal_artist_t *a = &result_artists[i];
			snprintf(detail, sizeof(detail), "%d album", a->album_count);
			make_row(a->name, a->album_count > 0 ? detail : "", a->image, false, i);
			break;
		}
		case JOB_FAV_PLAYLISTS:
		case JOB_USER_PLAYLISTS:
		case JOB_SEARCH_PLAYLISTS: {
			const tidal_playlist_t *p = &result_playlists[i];
			// Who made it, where that is known, and how long it is. Among the
			// favourites it is Tidal's editors or an artist; the account's own
			// playlists arrive without a name on them, and so does another
			// user's, and then the length stands alone instead of trailing a
			// separator with nothing in front of it. Said in words, as the
			// playlist picker says it: a bare number under a title is a
			// number of what?
			char length[48];
			snprintf(length, sizeof(length), tr(p->track_count == 1 ? "playlist_track_2" : "playlist_tracks"),
					 p->track_count);
			if (p->owner[0]) {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %s", p->owner, length);
			} else {
				snprintf(detail, sizeof(detail), "%s", length);
			}
			make_row(p->name, detail, p->image, false, i);
			break;
		}
		default:
			break;
		}
	}

	// Covers for the visible rows. Must run once the rows exist and LVGL has
	// computed the layout, because this reads coordinates.
	lv_obj_update_layout(list_container);
	art_request_visible();

	if (result_count == 0) {
		lv_obj_set_hidden(list_empty, false);
	} else {
		lv_obj_set_hidden(list_empty, true);
	}

	lv_label_set_text(list_title, result_title);
	update_corner_buttons();
	settingsrow_title_realign(list_title);
}

// ---------------------------------------------------------------------------
// what comes back from the worker, on the GUI thread
// ---------------------------------------------------------------------------

static void job_result_taken(void) {
	pthread_mutex_lock(&job_lock);
	result_pending = false;
	pthread_cond_broadcast(&result_taken);
	pthread_mutex_unlock(&job_lock);
}

static void job_done_cb(void *user) {
	(void)user;
	// Before reading any result_*: from here on the worker is held and nothing
	// writes underneath. It is released on the way out, in job_result_taken().
	busy_hide();
	if (job_is_download(result_kind)) {
		download_layer_hide();
		bulk_failed = result_error[0] != '\0';
		if (bulk_failed) {
			snprintf(bulk_message, sizeof(bulk_message), "%s", result_error);
		}
		bulk_finish();
		job_result_taken();
		return;
	}

	if (result_error[0]) {
		// Login has its own page to report on. A transient popup would leave
		// the spinner turning on a code that will never arrive, with no way to
		// retry.
		if (result_kind == JOB_LOGIN_BEGIN || result_kind == JOB_LOGIN_POLL) {
			login_failed(result_error);
			job_result_taken();
			return;
		}
		// This returns without fill_list() and without switch_screen(): the
		// previous list stays on screen, so the history must stay as it was.
		// list_nav_commit() pushes the step, and only for a page actually
		// shown.
		if (job_is_list(result_kind)) {
			list_nav_drop();
		}
		gui_notify_popup(result_error);
		page_loading = false;
		job_result_taken();
		return;
	}

	// Which playlist these rows belong to, before the rows exist: the removal
	// menu reads it. Only for one of the account's own -- nothing can be taken
	// out of a favourited playlist, and with this left empty no removal can be
	// sent for one (see do_playlist_track_remove).
	if (result_kind == JOB_PLAYLIST_TRACKS) {
		snprintf(list_playlist_id, sizeof(list_playlist_id), "%s", result_playlist_id);
	} else {
		list_playlist_id[0] = '\0';
	}

	switch (result_kind) {
	case JOB_LOGIN_BEGIN:
		login_code_arrived();
		break;

	case JOB_LOGIN_POLL:
		login_poll_result();
		break;

	case JOB_PLAY:
		// Nothing: the worker already opened the player the moment the music
		// started. This runs much later -- after the next track has also been
		// prefetched, which is minutes -- and reopening it now would tear away
		// whatever page the user has since opened.
		break;

	case JOB_FEATURED:
		// A showcase that does not answer disappears from the main page rather
		// than opening an empty list: see the comment on
		// tidal_featured_albums.
		if (result_featured_gone >= 0) {
			list_nav_drop(); // no list opens: the history does not move
			featured_gone(result_featured_gone);
			job_result_taken();
			return;
		}
		fill_list(result_from);
		page_loading = false;
		page_more = (result_count - result_from == TIDAL_PAGE_LIMIT) && result_count < TIDAL_MAX_HELD;
		// Before switch_screen(): to tell whether the page is being entered
		// from outside, the history looks at which screen is active, and must
		// see it as it was before the change.
		list_nav_commit();
		if (lv_screen_active() != list_screen && result_from == 0) {
			switch_screen(list_screen);
		}
		break;

	default:
		fill_list(result_from);
		// A full last page probably means another one follows; a short one
		// means the list really ended and nothing more is requested.
		page_loading = false;
		page_more = (result_count - result_from == TIDAL_PAGE_LIMIT) && result_count < TIDAL_MAX_HELD;
		list_nav_commit();
		if (lv_screen_active() != list_screen && result_from == 0) {
			switch_screen(list_screen);
		}
		break;
	}
	job_result_taken();
}

// ---------------------------------------------------------------------------
// playback
//
// The tapped track downloads and starts on its own. The ones after it in the
// same list download while it plays and queue up as they arrive, so an album
// plays straight through without waiting for the whole thing before the first
// note.
// ---------------------------------------------------------------------------

// How many tracks to prefetch. Two and not four: a hi-res track runs to about
// a hundred and ninety megabytes, and four ahead fills the cache (and the
// card) for a queue nobody may listen to.
#define PREFETCH_AHEAD 2

// The network is slower than the track and a chunk has to arrive before
// playback starts; say so instead of leaving the screen frozen. A transient
// popup, not a blocking veil.
static void slow_start_async(void *user) {
	int seconds = (int)(intptr_t)user;
	char message[128];
	snprintf(message, sizeof(message), tr("stream_slow_connection"), seconds);
	gui_notify_popup(message);
}

static void on_slow_start(int seconds) { gui_post(slow_start_async, (void *)(intptr_t)seconds); }

// Playback stopped on a track that was not there yet: when the file arrives,
// it resumes from where it stopped.
static bool waiting_for_track;

static bool track_is_playable(const char *path);
static void prefetch_urgent(const char *wanted_path);

static void resume_if_waiting_async(void *user) {
	(void)user;
	if (!waiting_for_track) {
		return;
	}
	// The Wi-Fi transfer is a file server running as root on the card this
	// track was just written to. Nothing starts playing under it.
	if (wifitransfer_get_enabled()) {
		return;
	}
	int index = playlist_current_index();
	char path[512];
	if (index < 0 || !playlist_path_at(index, path, sizeof(path))) {
		return;
	}
	if (tidalcache_owns(path) && !track_is_playable(path)) {
		// A different track arrived, not this one. Logged: when the resume
		// does not fire, this is the place to look.
		fprintf(stderr, "tidal: something arrived but the queue is waiting for '%s', which is not ready\n", path);
		return;
	}
	waiting_for_track = false;
	fprintf(stderr, "tidal: restarting the queue from slot %d ('%s')\n", index, path);
	device_state_play_queue_index(index);
	player_refresh_now_playing();
}

static bool track_is_playable(const char *path) {
	long id = tidalcache_track_id(path);
	// Fully downloaded, under this name or under another container -- which
	// happens more often than on Qobuz: which container arrives is decided by
	// the manifest, only seen at play time.
	if (tidalcache_find(id, NULL, 0)) {
		return true;
	}
	// Or it is downloading right now: the decoder can read a growing file, and
	// that is how the first note plays without waiting for the end.
	//
	// Two questions, not one: growfile compares paths, the cache compares the
	// track id. Both are asked, and a disagreement is logged.
	bool growing = growfile_is_growing(path);
	bool downloading = id != 0 && tidalcache_downloading_id() == id;
	if (growing != downloading) {
		fprintf(stderr, "tidal: '%s' -- growfile says %d, the cache says %d: THEY DISAGREE\n", path, growing,
				downloading);
	}
	return growing || downloading;
}

// The "downloading" notice must go through gui_post.
//
// device_state calls tidalpage_prepare_track when starting a file, and it
// calls it from whatever thread it happens to be on: the UI thread when a
// finger picked the track, but also this page's worker when do_play() started
// the queue. LVGL is not reentrant and has no locks (LV_USE_OS is off), so
// drawing a popup from there is the class of fault that shows up as an
// occasional crash with no pattern.
static void downloading_note_async(void *user) {
	(void)user;
	gui_notify_popup("downloading");
}

bool tidalpage_prepare_track(char *path, size_t path_size) {
	if (!tidalcache_owns(path)) {
		waiting_for_track = false;
		return true; // not a Tidal file
	}
	// If another page (Qobuz) says "not yet" first, this function is not called
	// at all -- device_state stops at the first refusal. So the flag is also
	// cleared in queue_watch_cb, which runs every second regardless; a flag
	// raised here and never lowered keeps the Wi-Fi awake forever.
	if (track_is_playable(path)) {
		// The queue names the container it guessed from the chosen quality. A
		// DASH manifest can deliver another one, and the download then lives
		// under that name while the queued path names nothing: audio_play()
		// opens a file that is not there, the decoder fails, and the player
		// stops on every press of play. Resolve to the file that is actually
		// there -- or being written -- before it reaches the decoder.
		char real[512] = "";
		long id = tidalcache_track_id(path);
		if (id != 0 && !tidalcache_find(id, real, sizeof(real))) {
			tidalcache_downloading_path(id, real, sizeof(real));
		}
		if (real[0] && strcmp(real, path) != 0) {
			if (strlen(real) >= path_size) {
				// The queue's buffer cannot hold the real name. Handing over a
				// truncated path would open something else, so stop here and let
				// the caller take its "not ready" path rather than play a file
				// that is not there.
				fprintf(stderr, "tidal: the real name '%s' does not fit the queue buffer\n", real);
				return false;
			}
			fprintf(stderr, "tidal: the queue calls it '%s', the card holds '%s'\n", path, real);
			snprintf(path, path_size, "%s", real);
		}
		waiting_for_track = false;
		return true;
	}
	// Not there. Log the reason in full: when this decision is wrong the
	// player loops, and a silent log gives no way to see it.
	fprintf(stderr, "tidal: '%s' not ready (id=%ld, downloading=%ld): stopping and requesting it\n", path,
			tidalcache_track_id(path), tidalcache_downloading_id());

	// The network is needed right now: tell the Wi-Fi idle logic before even
	// stopping playback.
	tidalcache_set_network_wanted(true);
	waiting_for_track = true;
	// Stop what was playing first, and not out of politeness: the previous
	// track is reading a file that is still downloading, and it is one of the
	// downloads prefetch_urgent() is about to abandon. Pulling the file out
	// from under the audio thread makes it report "track finished", the queue
	// advances by itself onto another missing track, and the loop starts over.
	// Stopped, there is nothing to pull out from under anyone.
	device_state_stop();
	prefetch_urgent(path);
	gui_post(downloading_note_async, NULL);
	return false;
}

// A track's cover arrives with the track, so it can land an instant after the
// player has already checked for one. If it belongs to the playing track the
// player has to be told, or the grey note stays until the next track.
static void cover_ready_async(void *user) {
	char *path = user;
	device_state_t state;
	device_state_get(&state);
	if (path && strcmp(path, state.current_file) == 0) {
		player_refresh_now_playing();
	}
	free(path);
}

static void play_started_async(void *user) {
	(void)user;
	player_refresh_now_playing();
	switch_screen(player_screen);
}


// ---------------------------------------------------------------------------
// prefetch, on its own thread
//
// Not on the worker that serves taps: prefetching waits its turn among the
// downloads (tidalcache_wait_idle), which on a real network is minutes, and
// for all that time tapping another entry would do nothing. The worker always
// responds, and this thread checks before every step whether the track it is
// fetching is still wanted.
// ---------------------------------------------------------------------------

static pthread_mutex_t prefetch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t prefetch_ready = PTHREAD_COND_INITIALIZER;

// Which queued track to download now, as a Tidal track id; 0 = nothing to do.
// Written by the queue watchdog on the GUI thread, the only one that knows
// where playback is and which files already exist.
//
// An id, not a position: with shuffle on the play queue has its own order, and
// position N of the queue is not position N of the list it came from. An id
// always names the same track in any order.
static long prefetch_want_id;
static bool prefetch_started;

// The last track that failed to download and when it was tried: wait a moment
// before going at the same id again.
static long prefetch_failed_id;
static uint32_t prefetch_failed_ms;
#define PREFETCH_RETRY_MS 4000

static void *prefetch_main(void *arg);

// Whether a download is still worth doing is decided by looking the track up in
// queued_tracks, not by comparing job serials: the serial is bumped by every job
// on this page, browsing included, so it says nothing about what is playing.

static void prefetch_submit(int index) {
	(void)index;
	pthread_mutex_lock(&prefetch_lock);

	if (!prefetch_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, prefetch_main, NULL) == 0) {
			pthread_detach(thread);
			prefetch_started = true;
		}
	}
	pthread_cond_broadcast(&prefetch_ready);
	pthread_mutex_unlock(&prefetch_lock);
}

// The whole queued list: used by the prefetch thread, and used for on-demand
// fetches -- when playback reaches a track that has not downloaded yet, this
// is where to find what to ask Tidal for.
static tidal_track_t queued_tracks[TIDAL_MAX_HELD];
static int queued_count;

// The track needed right now -- prev was pressed, or the queue reached one
// that was never prefetched.
//
// Two things, both of which remove seconds of waiting after a key press: the
// thread is asked immediately instead of waiting for the watchdog tick, and
// the running download is abandoned -- only one downloads at a time, and
// letting it finish means waiting a whole track before this one starts.
//
// Two things not done: never abandon while music is still playing (the caller
// stops first, see tidalpage_prepare_track), and never abandon when the
// download in progress is already the wanted track.
static void prefetch_urgent(const char *wanted_path) {
	long wanted = tidalcache_track_id(wanted_path ? wanted_path : "");
	if (wanted == 0) {
		return; // not a cache track: nothing to download
	}

	// The name stem, without extension: the real container is decided by the
	// manifest, so the file in progress for this track may be named otherwise.
	char stem[512];
	snprintf(stem, sizeof(stem), "%s", wanted_path ? wanted_path : "");
	char *dot = strrchr(stem, '.');
	if (dot) {
		*(dot + 1) = '\0'; // "<dir>/12345678."
	}
	// "Is this exact track already downloading?" asked both ways: by path to
	// growfile and by id to the cache. Abandoning the download of the very
	// track being waited for is the most expensive mistake here -- it restarts
	// from zero every time and never finishes.
	bool already_ours = (stem[0] && growfile_prefix_is_growing(stem)) || tidalcache_downloading_id() == wanted;
	if (!already_ours) {
		streamturn_abandon_all();
	} else {
		fprintf(stderr, "tidal: %ld is already downloading, not dropping it\n", wanted);
	}

	tidalcache_set_network_wanted(true);

	pthread_mutex_lock(&prefetch_lock);
	prefetch_want_id = wanted;
	pthread_cond_broadcast(&prefetch_ready);
	pthread_mutex_unlock(&prefetch_lock);
}

// Prefetch of one list track while another plays: manifest, download, and the
// sidecar files (tags and cover), so everything is ready by the time its turn
// comes.
static bool prepare_track(const tidal_track_t *track, char *path, size_t size) {
	// On the heap, not the stack: the struct carries the signed segment URLs
	// and runs to just under three kilobytes, which is a lot on a service
	// thread's stack (tidal.h says so, and it is that function's only usage
	// rule).
	tidal_stream_t *stream = calloc(1, sizeof(*stream));
	if (!stream) {
		return false;
	}
	if (!tidal_track_stream(track->id, stream)) {
		free(stream);
		return false;
	}

	// Between manifest and download the request may already have changed:
	// fetching the manifest costs hundreds of milliseconds of real network,
	// and inside that window a next abandons everything and asks for another
	// track. A download that starts after that abandon can no longer be
	// stopped: it holds the single slot for a whole file, and the track the
	// user is looking at waits its turn.
	pthread_mutex_lock(&prefetch_lock);
	bool superseded = prefetch_want_id != 0 && prefetch_want_id != track->id;
	pthread_mutex_unlock(&prefetch_lock);
	if (superseded) {
		fprintf(stderr, "tidal: %ld no longer needed, not even starting it\n", track->id);
		free(stream);
		return false;
	}

	if (!tidalcache_start(track->id, stream, track->duration, false, path, size)) {
		free(stream);
		return false;
	}

	// The real name against the one the queue guessed. If they differ, the
	// whole queue points at a file that does not exist -- exactly the kind of
	// thing only this line catches.
	char guessed[512];
	tidalcache_path(track->id, tidal_expected_mime(), guessed, sizeof(guessed));
	if (strcmp(guessed, path) != 0) {
		fprintf(stderr, "tidal: WARNING real name '%s' but the queue expects '%s'\n", path, guessed);
	}

	// The path just downloaded, not one worked out from the MIME type: a FLAC
	// stitched back together from segments carries no tags of its own, and
	// these sidecars are all the player will have to read. The marker is still
	// beside the file here (the rest is still downloading), so the by-id
	// variant would look for ".m4a" -- the container in the manifest -- and
	// write the tags where nothing reads them.
	if (track->title[0]) {
		tidalcache_write_sidecars_at(path, track->title, track->artist, track->album, track->album_id,
										track->track_number, track->duration, track->cover);
	}
	free(stream);

	// Prefetched tracks count too: they occupy the card, which is what the
	// periodic cleanup has to keep in check.
	tidalcache_note_played(path);

	char *owned = strdup(path);
	if (owned) {
		gui_post(cover_ready_async, owned);
	}
	return true;
}

static void do_play(int index) {
	if (index < 0 || index >= result_count) {
		return;
	}

	const tidal_track_t *track = &result_tracks[index];
	if (!track->streamable) {
		snprintf(result_error, sizeof(result_error), "%s", tr("stream_not_in_subscription"));
		return;
	}

	// Whatever was downloading for another track is no longer needed: the
	// bandwidth belongs to this one.
	streamturn_abandon_all();

	tidal_stream_t *stream = calloc(1, sizeof(*stream));
	if (!stream) {
		snprintf(result_error, sizeof(result_error), "%s", tr("download_failed"));
		return;
	}

	if (!tidal_track_stream(track->id, stream)) {
		const char *why = tidal_last_error();
		snprintf(result_error, sizeof(result_error), "%s", why && why[0] ? why : tr("download_failed"));
		free(stream);
		return;
	}

	char path[512];
	if (!tidalcache_start(track->id, stream, track->duration, true, path, sizeof(path))) {
		// The cache says what went wrong: no card, no network, card full. The
		// generic "download failed" is only for when even it does not know.
		const char *why = tidalcache_last_error();
		snprintf(result_error, sizeof(result_error), "%s", why && why[0] ? why : tr("download_failed"));
		free(stream);
		return;
	}

	// Nothing more is needed from the manifest, and everything after this
	// takes a while: holding three kilobytes through the queue build would be
	// three kilobytes wasted.
	free(stream);

	// One more track in the cache; it prunes itself from time to time.
	tidalcache_note_played(path);

	// Tags before starting playback: that is when device_state reads the
	// metadata, and a moment later would be too late. Against the real path:
	// the download is still in progress, so the by-id lookup would fall back
	// to the manifest's ".m4a" while the file is a ".flac".
	tidalcache_write_sidecars_at(path, track->title, track->artist, track->album, track->album_id,
								track->track_number, track->duration, NULL);

	// --- the queue: the whole list, not only what has downloaded ------------
	//
	// Every track's path is known before asking for the manifest: the file
	// name is the id plus the extension, and the extension is guessed from the
	// chosen quality (tidal_expected_mime). So the queue is built in full up
	// front and the files land underneath -- the thread prefetches the ones
	// ahead, and if playback reaches a missing one first, device_state asks for
	// it and it downloads then.
	//
	// The guess is less safe than on Qobuz, because the manifest decides the
	// container: if the track already exists under another name, the real one
	// is used, which tidalcache_find locates by trying the extensions.
	static char paths[TIDAL_MAX_HELD][512];
	static const char *path_ptr[TIDAL_MAX_HELD];
	const char *expected = tidal_expected_mime();

	queued_count = 0;
	int start = 0;
	for (int i = 0; i < result_count && queued_count < TIDAL_MAX_HELD; i++) {
		if (!result_tracks[i].streamable) {
			continue; // unplayable: keep it out of the queue
		}
		if (i == index) {
			start = queued_count;
			// The tapped one has already downloaded: queue its real name.
			snprintf(paths[queued_count], sizeof(paths[0]), "%s", path);
		} else if (!tidalcache_find(result_tracks[i].id, paths[queued_count], sizeof(paths[0]))) {
			tidalcache_path(result_tracks[i].id, expected, paths[queued_count], sizeof(paths[0]));
		}
		path_ptr[queued_count] = paths[queued_count];
		queued_tracks[queued_count] = result_tracks[i];
		queued_count++;
	}

	if (queued_count == 0) {
		return;
	}

	// Tags for the whole queue, right away. They are text files of a few dozen
	// bytes and cost nothing (no covers here: those are downloads and arrive
	// with the track). Without them the Queue page would show the track id
	// instead of the title for everything not yet downloaded.
	for (int i = 0; i < queued_count; i++) {
		if (i == start) {
			continue; // already written, and with the real MIME type
		}
		const tidal_track_t *t = &queued_tracks[i];
		tidalcache_write_sidecars_at(paths[i], t->title, t->artist, t->album, t->album_id, t->track_number,
									t->duration, NULL);
	}

	device_state_play_list(path_ptr, queued_count, start);

	// The cover now, with the music already playing: it is a download and not
	// worth delaying the first note for. It goes before the player opens on
	// purpose, so the image is already there when the page appears.
	tidalcache_write_sidecars_at(path, track->title, track->artist, track->album, track->album_id,
								track->track_number, track->duration, track->cover);

	gui_post(play_started_async, NULL);

	// The following tracks are prefetched on their own thread.
	prefetch_submit(start);
}

// ---------------------------------------------------------------------------

// The queue watchdog, once a second on the GUI thread.
//
// It does two things, both of which need to know where playback is -- which
// cannot be asked from another thread, because the queue belongs to the GUI.
//
//   1. tells the cache which files it must not discard (the ones still to
//      play): a fully downloaded track is no longer protected by growfile, and
//      deleting it while queued stops playback halfway through an album;
//   2. tells the prefetch thread which track to download now: the first
//      missing one between the playing track and the two after it.
static void queue_watch_cb(lv_timer_t *timer) {
	(void)timer;
	// A queue that is a library list holds no cache files, and walking it here
	// would be a database read per entry, once a second, for nothing. The
	// bookkeeping below still has to run: something was very likely being
	// waited for when the user started that list, and the flag keeping Wi-Fi
	// awake is only ever lowered here.
	bool library_queue = playlist_is_library_backed();
	if (library_queue) {
		tidalcache_set_protected(NULL, 0);
		waiting_for_track = false;
	}

	// Nothing further is asked of the network while the Wi-Fi transfer is on:
	// the track would land on a card a server outside this process is writing,
	// and the wait it feeds is a wait to start playing, which is what
	// switching the transfer on put a stop to. The queued files stay protected
	// below either way -- they are still the queue.
	bool transfer_on = wifitransfer_get_enabled();
	if (transfer_on) {
		waiting_for_track = false;
	}

	int count = playlist_count();
	int current = playlist_current_index();

	static char queued[TIDALCACHE_PROTECTED_MAX][512];
	static const char *queued_ptr[TIDALCACHE_PROTECTED_MAX];
	int protect = 0;
	for (int i = current; !library_queue && i >= 0 && i < count && protect < TIDALCACHE_PROTECTED_MAX; i++) {
		if (playlist_path_at(i, queued[protect], sizeof(queued[0]))) {
			queued_ptr[protect] = queued[protect];
			protect++;
		}
	}
	if (!library_queue) {
		tidalcache_set_protected(queued_ptr, protect);
	}

	// The first missing one in the window, `current` included: if that is the
	// missing one, it is what playback is waiting for.
	//
	// The id is read from the path the queue gives for that position -- the
	// queue is what knows its own order, shuffle included. `queued_tracks[i]`
	// for the same `i` can be an entirely different track.
	long want_id = 0;
	if (!library_queue && !transfer_on && current >= 0 && queued_count > 0) {
		for (int i = current; i <= current + PREFETCH_AHEAD && i < count && want_id == 0; i++) {
			char path[512];
			if (!playlist_path_at(i, path, sizeof(path)) || !tidalcache_owns(path)) {
				continue;
			}
			long id = tidalcache_track_id(path);
			if (id != 0 && !tidalcache_find(id, NULL, 0)) {
				want_id = id;
			}
		}
	}

	pthread_mutex_lock(&prefetch_lock);
	if (want_id != prefetch_want_id) {
		prefetch_want_id = want_id;
		pthread_cond_broadcast(&prefetch_ready);
	}
	pthread_mutex_unlock(&prefetch_lock);

	// The flag that keeps the Wi-Fi awake is recomputed here, the only place
	// that reconsiders it in full. Whoever raises it (prefetch_urgent,
	// tidalpage_prepare_track) does so immediately to avoid a gap; lowering it
	// is this pass's job.
	//
	// The waiting flag only holds while the track the queue waits for is a
	// Tidal one. Once the queue moves to another file -- a local track, or a
	// Qobuz one -- "waiting" describes nothing: left raised it keeps the radio
	// awake forever and, when a Tidal download finishes, restarts a track
	// nobody is listening to any more.
	//
	// The queue is what is asked, not device_state_get().current_file:
	// audio_stop() leaves the previous track's path in current_file, so right
	// after device_state_stop() -- exactly when the wait begins -- current_file
	// still names the earlier file. The queue already points at the new track.
	if (waiting_for_track) {
		int index = playlist_current_index();
		char wanted[512];
		if (index >= 0 && playlist_path_at(index, wanted, sizeof(wanted)) && !tidalcache_owns(wanted)) {
			waiting_for_track = false;
		}
	}

	tidalcache_set_network_wanted(want_id != 0 || waiting_for_track);
}

static void *prefetch_main(void *arg) {
	(void)arg;
	thread_be_background("tidal prefetch");

	for (;;) {
		pthread_mutex_lock(&prefetch_lock);
		while (prefetch_want_id == 0) {
			pthread_cond_wait(&prefetch_ready, &prefetch_lock);
		}
		long id = prefetch_want_id;
		pthread_mutex_unlock(&prefetch_lock);

		// A track that just failed is not retried at once: the watchdog would
		// requeue it every second, hammering Tidal sixty times a minute for the
		// same answer.
		if (id == prefetch_failed_id && lv_tick_get() - prefetch_failed_ms < PREFETCH_RETRY_MS) {
			usleep(300 * 1000);
			continue;
		}

		// From id to track: the data (title, duration, cover) is looked up by
		// searching the queued list, never by trusting a position.
		int index = -1;
		for (int i = 0; i < queued_count && index < 0; i++) {
			if (queued_tracks[i].id == id) {
				index = i;
			}
		}

		// The list `queued_tracks` is filled by do_play(). A queue restored at
		// boot, or extended from the player, has paths but no entries here --
		// and an id is all the download itself needs. Falling back to a bare
		// track downloads the exact id requested by tidalpage_prepare_track;
		// sidecars are skipped rather than overwritten with blank metadata.
		tidal_track_t restored = {0};
		tidal_track_t track;
		if (index >= 0) {
			track = queued_tracks[index];
		} else {
			fprintf(stderr, "tidal: %ld has no metadata on this queue; downloading it by id\n", id);
			restored.id = id;
			track = restored;
		}
		tidalcache_wait_idle();

		// The request may have changed while waiting for a turn: prev is
		// pressed and another track is needed. Without this check the one
		// chosen before the wait would download, and whoever pressed would wait
		// a whole extra track.
		pthread_mutex_lock(&prefetch_lock);
		bool moved_on = prefetch_want_id != id;
		pthread_mutex_unlock(&prefetch_lock);
		if (moved_on) {
			continue;
		}

		char next_path[512];
		bool ok = prepare_track(&track, next_path, sizeof(next_path));
		if (!ok) {
			fprintf(stderr, "tidal: %ld does not download: %s\n", track.id, tidalcache_last_error());
			prefetch_failed_id = id;
			prefetch_failed_ms = lv_tick_get();
		} else if (prefetch_failed_id == id) {
			prefetch_failed_id = 0;
		}

		// Either way this request is done: the watchdog recomputes on its next
		// pass. Without this, a track that will not download would keep the
		// thread retrying the same one forever.
		pthread_mutex_lock(&prefetch_lock);
		if (prefetch_want_id == id) {
			prefetch_want_id = 0;
		}
		bool superseded = prefetch_want_id != 0 && prefetch_want_id != id;
		pthread_mutex_unlock(&prefetch_lock);

		// Belt and braces: if the request changed while the download was
		// already starting (the abandon passed an instant earlier and missed
		// it), what was just started is a zombie nobody else will stop. It is
		// stopped here, the only place that knows it exists.
		if (ok && superseded && tidalcache_downloading_id() == id) {
			fprintf(stderr, "tidal: %ld had started but is no longer needed, dropping it\n", id);
			// Only Tidal's, not everyone's: this is not a user request but
			// cleanup of a Tidal download that started and is no longer
			// needed. Abandoning everything here would also discard the
			// track another service is downloading to play right now.
			tidalcache_abandon_all();
		}

		if (ok && !superseded) {
			// If playback was waiting for exactly this, it can resume now.
			gui_post(resume_if_waiting_async, NULL);
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// the worker thread
// ---------------------------------------------------------------------------

// What is shown on screen while waiting for the code, and what the worker saw
// at the last poll. Written by the worker, read by the GUI inside the async:
// the same rule as the result_* buffers.
static tidal_login_t login;
static tidal_login_state_t login_result;

// ---------------------------------------------------------------------------
// the lists kept on the card
//
// Every tab rebuilt its list from the network when it was opened: the first page
// of favourites, of a playlist, of an album's tracks, of the showcases -- a
// request and a spinner for an answer that had not changed since the last visit.
// The page is written to the card when it arrives and read back the next time,
// so a tab opens with its names in place.
//
// A file is trusted for half a day, and every write on these pages drops the one
// it made wrong (favourite added, track taken out of a playlist, playlist
// created or deleted), so what is read is either the list or a list from another
// device that has since moved on -- and neither is worth a request on every
// visit, which is what half an hour meant in practice. A search is never kept:
// every query is its own answer.
// ---------------------------------------------------------------------------

#define TIDAL_CACHE_TTL_SECS (12 * 60 * 60)

static void tidal_cache_key(const job_t *job, char *out, size_t size) {
	out[0] = '\0';
	switch (job->kind) {
	case JOB_FAV_TRACKS:
		snprintf(out, size, LISTCACHE_TIDAL_FAV_TRACKS);
		break;
	case JOB_FAV_ALBUMS:
		snprintf(out, size, LISTCACHE_TIDAL_FAV_ALBUMS);
		break;
	case JOB_FAV_ARTISTS:
		snprintf(out, size, LISTCACHE_TIDAL_FAV_ARTISTS);
		break;
	case JOB_FAV_PLAYLISTS:
		snprintf(out, size, LISTCACHE_TIDAL_FAV_PLAYLISTS);
		break;
	case JOB_USER_PLAYLISTS:
		snprintf(out, size, LISTCACHE_TIDAL_PLAYLISTS);
		break;
	case JOB_ALBUM_TRACKS:
		snprintf(out, size, "tidal_album_%.24s", job->id_text);
		break;
	case JOB_ARTIST_ALBUMS:
		snprintf(out, size, "tidal_artist_%ld", job->id);
		break;
	case JOB_PLAYLIST_TRACKS:
	case JOB_FAV_PLAYLIST_TRACKS:
		// One file per playlist, whoever made it: the rows are the same.
		listcache_tidal_playlist_key(job->id_text, out, size);
		break;
	case JOB_FEATURED:
		snprintf(out, size, "tidal_show_%.8s", job->text2);
		break;
	default:
		break; // a search: not kept
	}
}

// The heading a cached list wears. The network path sets it while fetching; this
// is the same answer without the request.
static void tidal_cache_title(const job_t *job) {
	switch (job->kind) {
	case JOB_FAV_TRACKS:
		snprintf(result_title, sizeof(result_title), "%s", tr("favourite_tracks"));
		break;
	case JOB_FAV_ALBUMS:
		snprintf(result_title, sizeof(result_title), "%s", tr("favourite_albums"));
		break;
	case JOB_FAV_ARTISTS:
		snprintf(result_title, sizeof(result_title), "%s", tr("favourite_artists"));
		break;
	case JOB_FAV_PLAYLISTS:
		snprintf(result_title, sizeof(result_title), "%s", tr("favourite_playlists"));
		break;
	case JOB_USER_PLAYLISTS:
		snprintf(result_title, sizeof(result_title), "%s", tr("my_playlists"));
		break;
	default:
		snprintf(result_title, sizeof(result_title), "%.150s", job->text);
		break;
	}
}

// The array a job's rows live in, as one of the four buffers. Returns false for a
// kind whose answer is not a list of records.
static bool tidal_cache_array(job_kind_t kind, void **out, size_t *item_size) {
	switch (kind) {
	case JOB_FAV_TRACKS:
	case JOB_ALBUM_TRACKS:
	case JOB_PLAYLIST_TRACKS:
	case JOB_FAV_PLAYLIST_TRACKS:
		*out = result_tracks;
		*item_size = sizeof(result_tracks[0]);
		return true;
	case JOB_FAV_ALBUMS:
	case JOB_ARTIST_ALBUMS:
	case JOB_FEATURED:
		*out = result_albums;
		*item_size = sizeof(result_albums[0]);
		return true;
	case JOB_FAV_ARTISTS:
		*out = result_artists;
		*item_size = sizeof(result_artists[0]);
		return true;
	case JOB_FAV_PLAYLISTS:
	case JOB_USER_PLAYLISTS:
		*out = result_playlists;
		*item_size = sizeof(result_playlists[0]);
		return true;
	default:
		return false;
	}
}

static void *worker_main(void *arg) {
	(void)arg;

	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_pending) {
			pthread_cond_wait(&job_ready, &job_lock);
		}

		// The previous result must have been taken, or it would be overwritten.
		// Two seconds of patience and then proceed anyway: see the comment on
		// result_pending.
		if (result_pending) {
			struct timespec until;
			struct timeval now;
			gettimeofday(&now, NULL);
			until.tv_sec = now.tv_sec + 2;
			until.tv_nsec = now.tv_usec * 1000;
			while (result_pending) {
				if (pthread_cond_timedwait(&result_taken, &job_lock, &until) == ETIMEDOUT) {
					break;
				}
			}
		}

		job_t job = pending;
		have_pending = false;
		pthread_mutex_unlock(&job_lock);

		result_error[0] = '\0';
		result_kind = job.kind;
		result_featured_gone = -1;
		result_playlist_id[0] = '\0';

		// The length of the list currently on screen, saved before touching
		// anything.
		//
		// The result_* buffers back the visible list: fill_list() draws the
		// rows from them, and row_clicked_cb() looks up what to do when one is
		// tapped. A failing job never calls fill_list() -- job_done_cb() shows
		// the error and returns -- so the previous rows stay on screen and the
		// count has to be put back, or `index >= result_count` would reject
		// every tap on them. Failing requests do not write into the arrays
		// (they return -1 before touching them, see tidal.c), so restoring the
		// count is enough to leave the list as it was.
		int kept_count = result_count;
		char kept_title[sizeof(result_title)];
		snprintf(kept_title, sizeof(kept_title), "%s", result_title);

		// Where this page starts. 0 is a new list; anything higher continues
		// the existing one, and only the tail of the array is written.
		int off = job.offset;
		if (off < 0 || off >= TIDAL_MAX_HELD) {
			off = 0;
		}
		int want = TIDAL_MAX_HELD - off;
		if (want > TIDAL_PAGE_LIMIT) {
			want = TIDAL_PAGE_LIMIT;
		}

		// Playback does not clear the list: what has to play is exactly the
		// track held in it, plus the ones after it to prefetch. (Clearing here
		// makes do_play() a no-op: it finds an empty list and returns
		// silently.) Nor does an extra page clear it: the old rows stay on
		// screen and usable while the new ones download.
		if (job.kind != JOB_PLAY && !job_is_download(job.kind) && off == 0) {
			result_count = 0;
			result_title[0] = '\0';
		}

		// A list that is already on the card and still young is not asked for
		// again: this is the whole of the caching, and it is why a tab opens
		// without a spinner.
		char cache_key[64];
		tidal_cache_key(&job, cache_key, sizeof(cache_key));
		bool from_cache = false;
		int n = 0;
		if (off == 0 && cache_key[0]) {
			int age = listcache_age(cache_key);
			void *rows = NULL;
			size_t item = 0;
			if (age >= 0 && age <= TIDAL_CACHE_TTL_SECS && tidal_cache_array(job.kind, &rows, &item)) {
				n = listcache_load(cache_key, rows, item, want);
				from_cache = n > 0;
				if (from_cache) {
					tidal_cache_title(&job);
					if (job.kind == JOB_PLAYLIST_TRACKS || job.kind == JOB_FAV_PLAYLIST_TRACKS) {
						snprintf(result_playlist_id, sizeof(result_playlist_id), "%s", job.id_text);
					}
				} else {
					n = 0; // a miss is not an error: the request below decides
				}
			}
		}

		if (!from_cache) {
			switch (job.kind) {
			case JOB_LOGIN_BEGIN:
			memset(&login, 0, sizeof(login));
			if (!tidal_login_begin(&login)) {
				snprintf(result_error, sizeof(result_error), "%s", tidal_last_error());
			}
			break;
		case JOB_LOGIN_POLL:
			login_result = tidal_login_poll(&login);
			// Only this thread knows why: tidal_last_error() is per-thread and
			// would come back empty from the GUI.
			if (login_result == TIDAL_LOGIN_ERROR) {
				snprintf(result_error, sizeof(result_error), "%s", tidal_last_error());
			}
			break;

		case JOB_SEARCH_TRACKS:
			n = tidal_search_tracks(job.text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_SEARCH_ALBUMS:
			n = tidal_search_albums(job.text, off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_SEARCH_ARTISTS:
			n = tidal_search_artists(job.text, off, result_artists + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_SEARCH_PLAYLISTS:
			n = tidal_search_playlists(job.text, off, result_playlists + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_ALBUM_TRACKS:
			n = tidal_album_tracks(job.id_text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_ARTIST_ALBUMS:
			n = tidal_artist_albums(job.id, off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;
		case JOB_PLAYLIST_TRACKS:
		case JOB_FAV_PLAYLIST_TRACKS:
			// The only list requested by text rather than by number: Tidal
			// playlists are named by UUID. One request for both kinds -- it
			// takes any playlist's UUID and does not ask whose it is.
			n = tidal_playlist_tracks(job.id_text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			snprintf(result_playlist_id, sizeof(result_playlist_id), "%s", job.id_text);
			break;

		case JOB_FAV_TRACKS:
			n = tidal_favorite_tracks(off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("favourite_tracks"));
			break;
		case JOB_FAV_ALBUMS:
			n = tidal_favorite_albums(off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("favourite_albums"));
			break;
		case JOB_FAV_ARTISTS:
			n = tidal_favorite_artists(off, result_artists + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("favourite_artists"));
			break;
		case JOB_FAV_PLAYLISTS:
			n = tidal_favorite_playlists(off, result_playlists + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("favourite_playlists"));
			break;
		case JOB_USER_PLAYLISTS:
			n = tidal_user_playlists(off, result_playlists + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("my_playlists"));
			break;
		case JOB_FEATURED:
			n = tidal_featured_albums(job.text2, off, result_albums + off, want);
			// The showcase is the only request that can fail without anything
			// being wrong: the endpoint it needs is no longer confirmed by
			// anyone (tidal.c explains at length). An error here is not shown
			// -- the row is simply removed -- and must not even reach the
			// generic check below.
			if (n <= 0) {
				result_featured_gone = job.index;
				n = 0;
			}
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

			case JOB_PLAY:
				do_play(job.index);
				break;

			case JOB_DOWNLOAD_ALBUM:
			case JOB_DOWNLOAD_PLAYLIST: {
				tidal_track_t *page = calloc(TIDAL_PAGE_LIMIT, sizeof(*page));
				if (!page) {
					snprintf(result_error, sizeof(result_error), "%s", tr("download_failed"));
					break;
				}
				int col_off = 0;
				int seen_tracks = 0;
				while (col_off < TIDAL_DOWNLOAD_MAX && !download_cancelled()) {
					int want_page = TIDAL_DOWNLOAD_MAX - col_off;
					if (want_page > TIDAL_PAGE_LIMIT) {
						want_page = TIDAL_PAGE_LIMIT;
					}
					int got = job.kind == JOB_DOWNLOAD_ALBUM
								  ? tidal_album_tracks(job.id_text, col_off, page, want_page)
								  : tidal_playlist_tracks(job.id_text, col_off, page, want_page);
					if (got < 0) {
						if (!download_cancelled()) {
							const char *why = tidal_last_error();
							snprintf(result_error, sizeof(result_error), "%s",
									 why && why[0] ? why : tr("download_failed"));
						}
						break;
					}
					if (got == 0) {
						break;
					}
					seen_tracks += got;
					for (int i = 0; i < got; i++) {
						if (page[i].id > 0 && page[i].streamable) {
							if (!download_queue_push(&page[i])) {
								snprintf(result_error, sizeof(result_error), "%s", tr("download_failed"));
								break;
							}
						}
					}
					if (result_error[0]) {
						break;
					}
					col_off += got;
					if (got < want_page) {
						break;
					}
				}
				free(page);
				if (result_error[0] || download_cancelled()) {
					break;
				}
				pthread_mutex_lock(&download_ui_lock);
				int qcount = download_queue_count;
				pthread_mutex_unlock(&download_ui_lock);
				if (qcount == 0) {
					snprintf(result_error, sizeof(result_error), "%s",
							 tr(seen_tracks > 0 ? "stream_not_in_subscription" : "no_results"));
					break;
				}
			}
			/* fall through */
			case JOB_BULK_DOWNLOAD:
				for (int i = 0;; i++) {
					pthread_mutex_lock(&download_ui_lock);
					int total_tracks = download_queue_count;
					if (i >= total_tracks || !download_queue) {
						pthread_mutex_unlock(&download_ui_lock);
						break;
					}
					download_ui_at = i;
					tidal_download_track_t track = download_queue[i];
					pthread_mutex_unlock(&download_ui_lock);
					if (download_cancelled()) {
						break;
					}
					if (track.id <= 0 || !track.streamable) {
						continue;
					}
					char path[512];
					if (!tidalcache_find(track.id, path, sizeof(path))) {
						tidal_stream_t *stream = calloc(1, sizeof(*stream));
						if (!stream || !tidal_track_stream(track.id, stream)) {
							const char *why = tidal_last_error();
							if (!download_cancelled()) {
								snprintf(result_error, sizeof(result_error), "%s",
										 why && why[0] ? why : tr("download_failed"));
							}
							free(stream);
							break;
						}
						if (download_cancelled()) {
							free(stream);
							break;
						}
						if (!tidalcache_start(track.id, stream, track.duration, false, path, sizeof(path))) {
							const char *why = tidalcache_last_error();
							if (!download_cancelled()) {
								snprintf(result_error, sizeof(result_error), "%s",
										 why && why[0] ? why : tr("download_failed"));
							}
							free(stream);
							break;
						}
						free(stream);
						tidalcache_write_sidecars_at(path, track.title, track.artist, track.album, track.album_id,
												track.track_number, track.duration, NULL);
						tidalcache_note_played(path);
						tidalcache_wait_idle();
						if (download_cancelled()) {
							break;
						}
						if (!tidalcache_find(track.id, path, sizeof(path))) {
							if (!download_cancelled()) {
								char why[192] = "";
								if (!tidalcache_download_error(track.id, why, sizeof(why))) {
									const char *last = tidalcache_last_error();
									snprintf(why, sizeof(why), "%s", last && last[0] ? last : tr("download_failed"));
								}
								snprintf(result_error, sizeof(result_error), "%s", why);
							}
							break;
						}
					}
					char cover_url[TIDAL_URL_MAX] = "";
					if (track.cover_uuid[0]) {
						tidal_cover_url(track.cover_uuid, tidal_cover_px(), cover_url, sizeof(cover_url));
					}
					tidalcache_write_sidecars_at(path, track.title, track.artist, track.album,
										track.album_id, track.track_number, track.duration, cover_url);
					pthread_mutex_lock(&download_ui_lock);
					download_ui_saving = true;
					pthread_mutex_unlock(&download_ui_lock);
					if (!streamkeep_keep(path, false)) {
						pthread_mutex_lock(&download_ui_lock);
						download_ui_saving = false;
						pthread_mutex_unlock(&download_ui_lock);
						if (!download_cancelled()) {
							char why[192] = "";
							streamkeep_last_error(why, sizeof(why));
							snprintf(result_error, sizeof(result_error), "%s",
									 why[0] ? why : tr("stream_keep_failed"));
						}
						break;
					}
					while (streamkeep_busy()) {
						usleep(100 * 1000);
					}
					pthread_mutex_lock(&download_ui_lock);
					download_ui_saving = false;
					pthread_mutex_unlock(&download_ui_lock);
					char keep_error[192] = "";
					if (streamkeep_last_error(keep_error, sizeof(keep_error))) {
						if (!download_cancelled()) {
							snprintf(result_error, sizeof(result_error), "%s", keep_error);
						}
						break;
					}
				}
				break;

			default:
				break;
			}

			// The first page of a list is written down for the next visit. Only
			// the first: it is the page a tab opens on, and the ones after it
			// are scrolled to on purpose.
			if (n > 0 && off == 0 && cache_key[0]) {
				void *rows = NULL;
				size_t item = 0;
				if (tidal_cache_array(job.kind, &rows, &item)) {
					listcache_save(cache_key, rows, item, n);
				}
			}
		}

		if (n < 0) {
			snprintf(result_error, sizeof(result_error), "%s", tidal_last_error());
			n = 0;
		}
		if (job.kind != JOB_PLAY && !job_is_download(job.kind)) {
			// A job that will draw nothing -- an error, or a vanished showcase
			// -- restores what it saved: the list on screen is still the
			// previous one, and these numbers must keep describing it. Zero
			// results without an error is a real answer ("no results") and
			// stands.
			if (result_error[0] || result_featured_gone >= 0) {
				result_count = kept_count;
				snprintf(result_title, sizeof(result_title), "%s", kept_title);
			} else {
				result_from = off;
				result_count = off + n;
			}
		}

		pthread_mutex_lock(&job_lock);
		result_pending = true;
		pthread_mutex_unlock(&job_lock);
		gui_post(job_done_cb, NULL);
	}
	return NULL;
}

static void start_worker(void) {
	if (worker_started) {
		return;
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, worker_main, NULL) == 0) {
		pthread_detach(thread);
		worker_started = true;
	}
}

// ---------------------------------------------------------------------------
// going back
//
// All Tidal lists live on one reused screen: search results, an album's
// tracks, an artist's albums, favourites. The screen manager always sees the
// same screen and so has nothing to stack -- opening an album from the results
// and going back would return to the search page, skipping the results.
//
// The page keeps its own history: a stack of jobs. The chevron (and the
// gesture, which goes through the same function) consults this first; only
// when it is empty does back actually leave the page.
// ---------------------------------------------------------------------------

#define LIST_HISTORY_DEPTH 8
static job_t list_history[LIST_HISTORY_DEPTH];
static int list_history_len;
static job_t current_list_job;
static bool have_current_list;

// The list job in flight, and which direction it is going.
//
// The history moves when the result arrives, not when the request starts: a
// request that never answers is not a step, since job_done_cb() with an error
// returns without fill_list() and without switch_screen() and the previous list
// stays on screen. Pushing at request time would leave current_list_job naming
// a page nobody ever saw, and the whole stack one step out.
static job_t inflight_job;
static bool inflight_valid;
static bool inflight_is_back; // going back consumes a step instead of adding one

static bool job_is_list(job_kind_t kind) {
	return kind != JOB_PLAY && !job_is_download(kind) && kind != JOB_LOGIN_BEGIN && kind != JOB_LOGIN_POLL &&
		   kind != JOB_NONE;
}

// The job put nothing on screen: navigation stays exactly as it was, and the
// next tap starts from the list currently displayed.
static void list_nav_drop(void) { inflight_valid = false; }

// The list has been drawn: now, and only now, the history moves. Call before
// switch_screen(), because it looks at which screen is active to tell whether
// the page is being entered from outside.
static void list_nav_commit(void) {
	if (!inflight_valid) {
		return;
	}
	inflight_valid = false;

	if (inflight_is_back) {
		// The step had only been peeked at: it is removed now that what it
		// named is really on screen.
		if (list_history_len > 0) {
			list_history_len--;
		}
	} else {
		// Re-reading the same list (after removing a favourite, say) is not a
		// step forward: the whole job is compared, not only the kind, or two
		// albums in a row would not stack.
		bool same = have_current_list && current_list_job.kind == inflight_job.kind &&
					current_list_job.id == inflight_job.id &&
					strcmp(current_list_job.id_text, inflight_job.id_text) == 0 &&
					strcmp(current_list_job.text, inflight_job.text) == 0;
		if (have_current_list && !same && lv_screen_active() == list_screen && list_history_len < LIST_HISTORY_DEPTH) {
			list_history[list_history_len++] = current_list_job;
		} else if (lv_screen_active() != list_screen) {
			list_history_len = 0; // entering from outside: the history restarts
		}
	}

	current_list_job = inflight_job;
	have_current_list = true;
}

// Preview for the back swipe: is there a step to consume inside the page? It
// moves nothing -- it only stops another screen's page being drawn under the
// finger.
static bool list_back_has_step(void) { return list_history_len > 0; }

static bool list_back_guard(void) {
	// A selection is one step of its own: back leaves the mode before it
	// leaves the list.
	if (selecting) {
		selection_stop();
		return true;
	}
	if (list_history_len == 0) {
		have_current_list = false;
		return false; // nothing underneath: leave the page
	}
	// The step below is only peeked at; list_nav_commit() consumes it once
	// that list has actually come back. Removing it here and then failing to
	// reload would lose that step back forever.
	job_t previous = list_history[list_history_len - 1];
	inflight_job = previous;
	inflight_valid = true;
	inflight_is_back = true;
	page_more = false;
	page_loading = false;
	start_worker();
	busy_show("loading");
	submit(&previous);
	return true;
}

static void run(const job_t *job, const char *waiting_text) {
	// A job opening another list while one is already open: the previous one
	// has to be remembered -- but when the new one is visible, not now.
	if (job_is_list(job->kind)) {
		inflight_job = *job;
		inflight_valid = true;
		inflight_is_back = false;
	}

	// A new list is starting: the old one's pagination must not fire while
	// waiting.
	if (job_is_list(job->kind)) {
		page_more = false;
		page_loading = false;
	}

	start_worker();
	// No veil for playback (it starts immediately) or for login, which has its
	// own spinner on the code page.
	if (job->kind != JOB_PLAY && job->kind != JOB_LOGIN_BEGIN && job->kind != JOB_LOGIN_POLL) {
		busy_show(waiting_text);
	}
	submit(job);
}

// Another page when the scroll nears the bottom, like the radio. No veil and
// no history -- it is the same list continuing, not a new one (inflight is
// deliberately left off so list_nav_commit() does not count the continuation
// as a step forward), and the existing rows stay usable meanwhile.
static void maybe_load_more(void) {
	if (page_loading || !page_more) {
		return;
	}
	if (lv_screen_active() != list_screen || !have_current_list || !job_is_list(current_list_job.kind)) {
		return;
	}
	// A sideways drag (back, or pulling in the player) moves this list too:
	// that is not a request for more rows.
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	// Less than one screen from the bottom is enough: the request takes a
	// moment, and reaching the last row only to find the list stops there is
	// exactly what this replaces.
	if (lv_obj_get_scroll_bottom(list_container) > lv_obj_get_height(list_container)) {
		return;
	}
	page_loading = true;
	job_t job = current_list_job;
	job.offset = result_count;
	start_worker();
	submit(&job);
}

// ---------------------------------------------------------------------------
// taps
// ---------------------------------------------------------------------------

static void row_clicked_cb(lv_event_t *e) {
	// A gesture that ends over a row is not a tap on the row: events bubble, so
	// the click that closes a drag arrives here too.
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= result_count) {
		return;
	}

	// In selection mode a tap picks the row and nothing else: playing a track
	// or opening an album is a different thing from what the tick said, and for
	// a moment the list is being used as a set.
	if (selecting) {
		if (!bulk_running) {
			selection_toggle(index);
		}
		return;
	}

	job_t job = {0};

	switch (list_kind) {
	case JOB_SEARCH_TRACKS:
	case JOB_ALBUM_TRACKS:
	case JOB_PLAYLIST_TRACKS:
	case JOB_FAV_PLAYLIST_TRACKS:
	case JOB_FAV_TRACKS:
		job.kind = JOB_PLAY;
		job.index = index;
		run(&job, NULL);
		return;

	case JOB_SEARCH_ALBUMS:
	case JOB_FAV_ALBUMS:
	case JOB_ARTIST_ALBUMS:
	case JOB_FEATURED:
		job.kind = JOB_ALBUM_TRACKS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_albums[index].id_text);
		snprintf(job.text, sizeof(job.text), "%s", result_albums[index].title);
		run(&job, "loading");
		return;

	case JOB_SEARCH_ARTISTS:
	case JOB_FAV_ARTISTS:
		job.kind = JOB_ARTIST_ALBUMS;
		job.id = result_artists[index].id;
		snprintf(job.text, sizeof(job.text), "%s", result_artists[index].name);
		run(&job, "loading");
		return;

	case JOB_USER_PLAYLISTS:
	case JOB_FAV_PLAYLISTS:
	case JOB_SEARCH_PLAYLISTS:
		// The same tracks either way. Only one opened from "My playlists" can
		// have tracks removed from it; favourites and search results open
		// read-only.
		job.kind = list_kind == JOB_USER_PLAYLISTS ? JOB_PLAYLIST_TRACKS : JOB_FAV_PLAYLIST_TRACKS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_playlists[index].id);
		snprintf(job.text, sizeof(job.text), "%s", result_playlists[index].name);
		run(&job, "loading");
		return;

	default:
		return;
	}
}

// ---------------------------------------------------------------------------
// search
// ---------------------------------------------------------------------------

#define SEARCH_PILL_COUNT 4

static lv_obj_t *search_field;
static lv_obj_t *search_clear_btn; // the x that empties it
static keyboard_t *search_keyboard;
static int search_kind_index; // 0 tracks, 1 albums, 2 artists, 3 playlists
static lv_obj_t *search_pills[SEARCH_PILL_COUNT];
static lv_obj_t *search_history_list;
static lv_obj_t *search_history_empty;

// The last few queries, newest first. Eight, because a history is for picking
// up a search from the day before and not for keeping a log; they live in the
// configuration file, which is rewritten as a whole on every change.
#define SEARCH_HISTORY_MAX 8
#define SEARCH_HISTORY_LEN 96
#define SEARCH_HISTORY_FONT (bp_is_tempotec_v1() ? &font_ui_18 : &font_ui_24)

static char history_terms[SEARCH_HISTORY_MAX][SEARCH_HISTORY_LEN];
static int history_count;
static bool history_loaded;

static void search_history_rebuild(void);

// Rebuilding the list deletes the rows in it, and one of those rows may be the
// very widget whose tap asked for the rebuild. The work is queued instead, so
// it happens after the event has returned.
static void search_history_rebuild_async(void *user) {
	(void)user;
	search_history_rebuild();
}

static void history_load(void) {
	if (history_loaded) {
		return;
	}
	history_loaded = true;
	history_count = 0;

	int stored = (int)config_get_int("tidal", "search_history_count", 0);
	if (stored < 0) {
		stored = 0;
	}
	if (stored > SEARCH_HISTORY_MAX) {
		stored = SEARCH_HISTORY_MAX;
	}
	for (int i = 0; i < stored; i++) {
		char key[24];
		snprintf(key, sizeof(key), "search_history_%d", i);
		const char *term = config_get("tidal", key, "");
		if (term && term[0]) {
			snprintf(history_terms[history_count], SEARCH_HISTORY_LEN, "%s", term);
			history_count++;
		}
	}
}

static void history_save(void) {
	config_set_int("tidal", "search_history_count", history_count);
	// Past the end the keys are emptied rather than left where they were: a
	// cleared history that a later read finds again is worse than none.
	for (int i = 0; i < SEARCH_HISTORY_MAX; i++) {
		char key[24];
		snprintf(key, sizeof(key), "search_history_%d", i);
		config_set("tidal", key, i < history_count ? history_terms[i] : "");
	}
	config_save();
}

// Puts the term on top, once. A search already in the list moves up instead of
// filling the list with the same word repeated.
static void history_remember(const char *term) {
	history_load();
	while (term && *term == ' ') {
		term++;
	}
	if (!term || !*term) {
		return;
	}

	char kept[SEARCH_HISTORY_MAX][SEARCH_HISTORY_LEN];
	int kept_count = 0;
	for (int i = 0; i < history_count && kept_count < SEARCH_HISTORY_MAX - 1; i++) {
		if (strcmp(history_terms[i], term) == 0) {
			continue;
		}
		snprintf(kept[kept_count], SEARCH_HISTORY_LEN, "%s", history_terms[i]);
		kept_count++;
	}
	snprintf(history_terms[0], SEARCH_HISTORY_LEN, "%s", term);
	for (int i = 0; i < kept_count; i++) {
		snprintf(history_terms[i + 1], SEARCH_HISTORY_LEN, "%s", kept[i]);
	}
	history_count = kept_count + 1;
	history_save();
}

static void paint_search_pills(void) {
	for (int i = 0; i < SEARCH_PILL_COUNT; i++) {
		if (!search_pills[i]) {
			continue;
		}
		bool on = i == search_kind_index;
		lv_obj_set_style_bg_color(search_pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(search_pills[i], 0), on ? theme_on_accent() : theme()->text_primary,
									0);
	}
}

static void search_pill_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int idx = (int)(intptr_t)lv_event_get_user_data(e);
	if (idx < 0 || idx >= SEARCH_PILL_COUNT) {
		return;
	}
	search_kind_index = idx;
	paint_search_pills();
	if (search_pills[search_kind_index]) {
		lv_obj_scroll_to_view(search_pills[search_kind_index], LV_ANIM_OFF);
	}
}

// The x is only visible when there is something to clear.
static void refresh_search_clear(void) {
	if (!search_clear_btn) {
		return;
	}
	const char *text = lv_textarea_get_text(search_field);
	if (text && text[0]) {
		lv_obj_set_hidden(search_clear_btn, false);
	} else {
		lv_obj_set_hidden(search_clear_btn, true);
	}
}

static void search_field_changed_cb(lv_event_t *e) {
	(void)e;
	refresh_search_clear();
}

// Typing needs the keyboard, and the keyboard and the history cannot both be on
// a 320-px screen: one replaces the other. Tapping the field is what asks for
// the keyboard.
static void search_keyboard_show(bool visible) {
	if (!search_keyboard) {
		return;
	}
	keyboard_set_visible(search_keyboard, visible);
	if (visible) {
		lv_obj_set_hidden(search_history_list, true);
		lv_obj_set_hidden(search_history_empty, true);
	} else {
		search_history_rebuild();
	}
}

static void search_field_clicked_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	search_keyboard_show(true);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
}

// Runs what is in the field, in the kind chosen by the pills, and remembers it.
static void search_run(void) {
	const char *text = lv_textarea_get_text(search_field);
	if (!text || !*text) {
		return;
	}
	history_remember(text);

	static const job_kind_t SEARCH_JOBS[SEARCH_PILL_COUNT] = {
		JOB_SEARCH_TRACKS,
		JOB_SEARCH_ALBUMS,
		JOB_SEARCH_ARTISTS,
		JOB_SEARCH_PLAYLISTS,
	};
	int kind = (search_kind_index >= 0 && search_kind_index < SEARCH_PILL_COUNT) ? search_kind_index : 0;
	job_t job = {0};
	job.kind = SEARCH_JOBS[kind];
	snprintf(job.text, sizeof(job.text), "%s", text);
	// The results get the whole page, as on the local search page: the keyboard
	// stays up for the next query otherwise, over a list nobody asked to see
	// with it.
	search_keyboard_show(false);
	run(&job, "searching");
}

static void search_accept_cb(lv_event_t *e) {
	(void)e;
	search_run();
}

static void search_clear_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	refresh_search_clear();
}

// One row of the history: the query, and an x to forget just that one.
static void history_forget_cb(lv_event_t *e) {
	lv_event_stop_bubbling(e);
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= history_count) {
		return;
	}
	for (int i = index; i + 1 < history_count; i++) {
		snprintf(history_terms[i], SEARCH_HISTORY_LEN, "%s", history_terms[i + 1]);
	}
	history_count--;
	history_save();
	gui_post(search_history_rebuild_async, NULL);
}

static void history_pick_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (index < 0 || index >= history_count) {
		return;
	}
	lv_textarea_set_text(search_field, history_terms[index]);
	refresh_search_clear();
	search_run();
}

// Draws the history. Shown in place of the keyboard when nothing is being typed.
static void search_history_rebuild(void) {
	if (!search_history_list) {
		return;
	}
	history_load();
	lv_obj_clean(search_history_list);

	bool any = history_count > 0;
	lv_obj_set_hidden(search_history_list, !any);
	if (search_history_empty) {
		lv_obj_set_hidden(search_history_empty, any);
	}
	if (!any) {
		return;
	}

	for (int i = 0; i < history_count; i++) {
		lv_obj_t *row = lv_btn_create(search_history_list);
		lv_obj_set_width(row, lv_pct(100));
		lv_obj_set_height(row, bp_pick(40, 68));
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row, bp_pick(10, 12), 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_shadow_width(row, 0, 0);
		lv_obj_set_style_pad_hor(row, bp_pick(8, 20), 0);
		lv_obj_set_style_pad_column(row, bp_pick(4, 10), 0);
		lv_obj_set_scrollable(row, false);
		lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_add_event_cb(row, history_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *label = lv_label_create(row);
		lv_label_set_text(label, history_terms[i]);
		lv_obj_add_style(label, &theme_style_text, 0);
		lv_obj_set_style_text_font(label, SEARCH_HISTORY_FONT, 0);
		lv_obj_set_flex_grow(label, 1);
		lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
		lv_obj_set_height(label, lv_font_get_line_height(SEARCH_HISTORY_FONT));

		lv_obj_t *x = lv_btn_create(row);
		lv_obj_set_size(x, bp_pick(30, 44), bp_pick(30, 44));
		lv_obj_set_style_bg_opa(x, LV_OPA_TRANSP, 0);
		lv_obj_set_style_border_width(x, 0, 0);
		lv_obj_set_style_shadow_width(x, 0, 0);
		lv_obj_set_style_pad_all(x, 0, 0);
		lv_obj_add_event_cb(x, history_forget_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *glyph = lv_image_create(x);
		lv_image_set_src(glyph, &icon_clear);
		lv_obj_add_style(glyph, &theme_style_icon, 0);
		lv_obj_set_style_image_opa(glyph, LV_OPA_60, 0);
		lv_obj_center(glyph);
	}
}

// From Tidal settings: forget every query at once.
static void clear_search_history_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	history_load();
	history_count = 0;
	history_save();
	search_history_rebuild();
	toast_success("search_history_cleared");
}

static void open_search_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	refresh_search_clear();
	if (search_kind_index >= 0 && search_kind_index < SEARCH_PILL_COUNT && search_pills[search_kind_index]) {
		lv_obj_scroll_to_view(search_pills[search_kind_index], LV_ANIM_OFF);
	}
	// The history first, unless there is none to show: then the keyboard is
	// what the page opens on, and the first tap has something to do.
	history_load();
	search_keyboard_show(history_count == 0);
	switch_screen(search_screen);
}

#define TIDAL_SAVED_MAX 512

typedef struct {
	char path[512];
	char title[TIDAL_TITLE_MAX];
	char detail[TIDAL_NAME_MAX + 24]; // artist and the cached duration
} tidal_saved_entry_t;

static int tidal_saved_cmp(const void *a, const void *b) {
	return strcasecmp(((const tidal_saved_entry_t *)a)->title, ((const tidal_saved_entry_t *)b)->title);
}

static bool tidal_saved_tag(const char *path, const char *key, char *out, size_t size) {
	if (!path || !key || !out || size == 0) {
		return false;
	}
	out[0] = '\0';
	char tags[800];
	if ((size_t)snprintf(tags, sizeof(tags), "%.760s.tags", path) >= sizeof(tags)) {
		return false;
	}
	FILE *file = fopen(tags, "r");
	if (!file) {
		return false;
	}
	size_t key_len = strlen(key);
	char line[512];
	bool found = false;
	while (!found && fgets(line, sizeof(line), file)) {
		if (strncmp(line, key, key_len) != 0 || line[key_len] != '=') {
			continue;
		}
		char *value = line + key_len + 1;
		char *end = value + strlen(value);
		while (end > value && (end[-1] == '\n' || end[-1] == '\r')) {
			*--end = '\0';
		}
		snprintf(out, size, "%s", value);
		found = out[0] != '\0';
	}
	fclose(file);
	return found;
}

static void tidal_saved_scan_dir(const char *root, tidal_saved_entry_t **entries, int *count, int *capacity,
								 int depth) {
	if (depth > 16 || *count >= TIDAL_SAVED_MAX) {
		return;
	}
	DIR *dir = opendir(root);
	if (!dir) {
		return;
	}
	struct dirent *de;
	while (*count < TIDAL_SAVED_MAX && (de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.' || strcmp(de->d_name, "..") == 0) {
			continue;
		}
		char path[768];
		int n = snprintf(path, sizeof(path), "%s/%s", root, de->d_name);
		if (n < 0 || (size_t)n >= sizeof(path)) {
			continue;
		}
		struct stat st;
		if (lstat(path, &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			tidal_saved_scan_dir(path, entries, count, capacity, depth + 1);
			continue;
		}
		if (!S_ISREG(st.st_mode) || !playlist_is_playable_file(de->d_name) || growfile_is_growing(path)) {
			continue;
		}
		if (*count == *capacity) {
			int next = *capacity ? *capacity * 2 : 8;
			if (next > TIDAL_SAVED_MAX) {
				next = TIDAL_SAVED_MAX;
			}
			tidal_saved_entry_t *grown = realloc(*entries, (size_t)next * sizeof(**entries));
			if (!grown) {
				break;
			}
			*entries = grown;
			*capacity = next;
		}
		tidal_saved_entry_t *entry = &(*entries)[*count];
		if (snprintf(entry->path, sizeof(entry->path), "%s", path) >= (int)sizeof(entry->path)) {
			continue;
		}
		if (!tidal_saved_tag(path, "title", entry->title, sizeof(entry->title))) {
			snprintf(entry->title, sizeof(entry->title), "%s", de->d_name);
			char *dot = strrchr(entry->title, '.');
			if (dot) {
				*dot = '\0';
			}
		}
		char artist[TIDAL_NAME_MAX] = "";
		char duration[16] = "";
		tidal_saved_tag(path, "artist", artist, sizeof(artist));
		if (tidal_saved_tag(path, "duration", duration, sizeof(duration))) {
			char length[16];
			format_row_duration(atoi(duration), length, sizeof(length));
			snprintf(entry->detail, sizeof(entry->detail), "%s%s%s", artist,
					 artist[0] && length[0] ? " \xC2\xB7 " : "", length);
		} else {
			snprintf(entry->detail, sizeof(entry->detail), "%s", artist);
		}
		(*count)++;
	}
	closedir(dir);
}

static void open_downloads_cb(lv_event_t *e) {
	(void)e;
	const char *sd_root = storage_sd_root();
	if (!sd_root || !sd_root[0]) {
		return;
	}
	char root[512];
	if (snprintf(root, sizeof(root), "%s/Music/Tidal", sd_root) >= (int)sizeof(root)) {
		return;
	}
	tidal_saved_entry_t *entries = NULL;
	int count = 0;
	int capacity = 0;
	tidal_saved_scan_dir(root, &entries, &count, &capacity, 0);
	if (count > 1) {
		qsort(entries, (size_t)count, sizeof(*entries), tidal_saved_cmp);
	}
	const char **paths = calloc(count ? (size_t)count : 1, sizeof(*paths));
	const char **titles = calloc(count ? (size_t)count : 1, sizeof(*titles));
	const char **artists = calloc(count ? (size_t)count : 1, sizeof(*artists));
	if (!paths || !titles || !artists) {
		free(entries);
		free(paths);
		free(titles);
		free(artists);
		return;
	}
	for (int i = 0; i < count; i++) {
		paths[i] = entries[i].path;
		titles[i] = entries[i].title;
		artists[i] = entries[i].detail;
	}
	medialist_open_paths(tr("downloaded"), paths, titles, artists, count, NULL);
	free(entries);
	free(paths);
	free(titles);
	free(artists);
}

static void search_loaded_cb(lv_event_t *e) {
	(void)e;
	refresh_search_clear();
	if (search_kind_index >= 0 && search_kind_index < SEARCH_PILL_COUNT && search_pills[search_kind_index]) {
		lv_obj_t *pill_row = lv_obj_get_parent(search_pills[search_kind_index]);
		if (pill_row) {
			lv_obj_update_layout(pill_row);
		}
		lv_obj_scroll_to_view(search_pills[search_kind_index], LV_ANIM_OFF);
	}
	// Back from the results, the keyboard that was sent away stays away and
	// the history takes the space it left.
	if (!keyboard_is_visible(search_keyboard)) {
		search_history_rebuild();
	}
}

static void build_search_page(gui_config_t *cfg) {
	const bool compact = cfg->screen_width < 320;
	const int field_h = compact ? 44 : 62;
	const int pill_h = compact ? 30 : 52;
	const int clear_side = compact ? 40 : 56;

	search_screen = lv_obj_create(NULL);
	lv_obj_add_style(search_screen, &theme_style_screen, 0);
	// Every return from the results lands here with the history, not the
	// keyboard: the query has already been run.
	lv_obj_add_event_cb(search_screen, search_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);

	settingsrow_title(search_screen, cfg, "tidal_search_tidal");
	int top = settingsrow_content_top(cfg);

	search_field = lv_textarea_create(search_screen);
	lv_textarea_set_one_line(search_field, true);
	lv_textarea_set_placeholder_text(search_field, tr("artist_album_or_track"));
	lv_obj_set_size(search_field, cfg->screen_width - 2 * cfg->padding, field_h);
	lv_obj_set_scrollbar_mode(search_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(search_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(search_field, &theme_style_card, 0);
	lv_obj_set_style_radius(search_field, compact ? 10 : 12, 0);
	lv_obj_set_style_border_width(search_field, 0, 0);
	lv_obj_set_style_shadow_width(search_field, 0, 0);
	lv_obj_set_style_pad_all(search_field, compact ? 8 : 14, 0);
	lv_obj_set_style_text_font(search_field, compact ? &font_ui_18 : &font_ui_24, 0);
	keyboard_style_caret(search_field);
	lv_obj_add_event_cb(search_field, search_field_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
	// Tapping it brings the keyboard, and the history steps aside for it.
	lv_obj_add_event_cb(search_field, search_field_clicked_cb, LV_EVENT_CLICKED, NULL);

	// The x on the right edge of the field, as in local search: clears the
	// query with one tap. Hidden while the field is empty.
	search_clear_btn = lv_btn_create(search_screen);
	lv_obj_set_size(search_clear_btn, clear_side, clear_side);
	lv_obj_align(search_clear_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding - (compact ? 0 : 4),
				 top + (field_h - clear_side) / 2);
	lv_obj_set_style_bg_opa(search_clear_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(search_clear_btn, 0, 0);
	lv_obj_set_style_border_width(search_clear_btn, 0, 0);
	lv_obj_set_style_pad_all(search_clear_btn, 0, 0);
	lv_obj_set_hidden(search_clear_btn, true);
	lv_obj_add_event_cb(search_clear_btn, search_clear_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *search_clear_icon = lv_image_create(search_clear_btn);
	lv_image_set_src(search_clear_icon, &icon_clear);
	lv_obj_add_style(search_clear_icon, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(search_clear_icon, LV_OPA_70, 0);
	lv_obj_center(search_clear_icon);

	// Room for it, so a long query does not run underneath.
	lv_obj_set_style_pad_right(search_field, compact ? 42 : 60, 0);

	// The three kinds, in a row that scrolls sideways.
	//
	// They used to be three 140-px buttons stepping 150 px, which put the third
	// at x=320 on a 240-px panel: the row has to scroll, and each pill has to be
	// as wide as its own word, or "Albums" alone would fill the screen.
	//
	// One gap for both sides of the row, and a tight one: the pair is what the eye
	// compares, and the field's own box, the pill's circle and the history's
	// first card each contribute a little air of their own on top of it. The
	// pills sat low enough beside the field that the two gaps read as different
	// sizes.
	const int pill_gap = compact ? 4 : 8;
	lv_obj_t *pill_row = lv_obj_create(search_screen);
	lv_obj_set_size(pill_row, cfg->screen_width - 2 * cfg->padding, pill_h);
	lv_obj_align(pill_row, LV_ALIGN_TOP_LEFT, cfg->padding, top + field_h + pill_gap);
	lv_obj_set_style_bg_opa(pill_row, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(pill_row, 0, 0);
	lv_obj_set_style_pad_all(pill_row, 0, 0);
	lv_obj_set_style_pad_column(pill_row, compact ? 4 : 10, 0);
	lv_obj_set_scroll_dir(pill_row, LV_DIR_HOR);
	lv_obj_set_scroll_chain_hor(pill_row, false);
	lv_obj_set_scrollbar_mode(pill_row, LV_SCROLLBAR_MODE_OFF);
	lv_obj_set_event_bubble(pill_row, true);
	lv_obj_set_flex_flow(pill_row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(pill_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	// The keys the language files actually carry: "tracks_2" alone was an
	// untranslated tag, and the pill read as one.
	static const char *const KINDS[SEARCH_PILL_COUNT] = {"search_tracks_2", "albums", "artists", "playlists"};
	for (int i = 0; i < SEARCH_PILL_COUNT; i++) {
		lv_obj_t *pill = lv_btn_create(pill_row);
		lv_obj_set_size(pill, LV_SIZE_CONTENT, pill_h);
		lv_obj_set_style_pad_hor(pill, compact ? 10 : 22, 0);
		lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(pill, 0, 0);
		lv_obj_set_style_border_width(pill, 0, 0);
		lv_obj_set_event_bubble(pill, true);
		lv_obj_add_event_cb(pill, search_pill_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *label = lv_label_create(pill);
		lv_label_set_text(label, tr(KINDS[i]));
		lv_obj_set_style_text_font(label, compact ? &font_ui_16 : &font_ui_20, 0);
		lv_obj_center(label);
		search_pills[i] = pill;
	}
	paint_search_pills();

	// What is under the pills: the history while nothing is typed, the keyboard
	// while something is.
	int history_top = top + field_h + pill_gap + pill_h + pill_gap;
	int history_h = cfg->screen_height - history_top - cfg->padding;
	if (history_h < 40) {
		history_h = 40;
	}

	search_history_list = lv_obj_create(search_screen);
	lv_obj_set_size(search_history_list, cfg->screen_width - 2 * cfg->padding, history_h);
	lv_obj_align(search_history_list, LV_ALIGN_TOP_LEFT, cfg->padding, history_top);
	lv_obj_set_style_bg_opa(search_history_list, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(search_history_list, 0, 0);
	lv_obj_set_style_radius(search_history_list, 0, 0);
	lv_obj_set_style_pad_all(search_history_list, 0, 0);
	lv_obj_set_style_pad_gap(search_history_list, compact ? 4 : 8, 0);
	lv_obj_set_style_pad_bottom(search_history_list, cfg->padding, 0);
	lv_obj_set_scroll_dir(search_history_list, LV_DIR_VER);
	lv_obj_set_scrollbar_mode(search_history_list, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_event_bubble(search_history_list, true);
	lv_obj_set_flex_flow(search_history_list, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(search_history_list, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	search_history_empty = lv_label_create(search_screen);
	lv_label_set_text(search_history_empty, tr("no_searches_yet"));
	lv_obj_add_style(search_history_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(search_history_empty, &font_ui_18, 0);
	lv_obj_set_width(search_history_empty, cfg->screen_width - 2 * cfg->padding);
	lv_label_set_long_mode(search_history_empty, LV_LABEL_LONG_WRAP);
	// Level with where the first history row would be, not ten pixels under the
	// pills: with nothing searched yet this label is the whole history, and the
	// gap above it is the one the eye measures.
	lv_obj_align(search_history_empty, LV_ALIGN_TOP_LEFT, cfg->padding, history_top + 2);
	lv_obj_set_hidden(search_history_empty, true);

	search_keyboard = keyboard_create(search_screen, cfg->screen_width, compact ? 144 : 316, search_field, NULL, "ok",
									  search_accept_cb, NULL);

	// The history is what the page opens on; the keyboard arrives with the
	// first tap in the field.
	search_keyboard_show(false);

	switcher_attach_back_gesture(search_screen);
	theme_register_refresh(paint_search_pills);
}

// ---------------------------------------------------------------------------
// login
//
// Nothing is typed here: Tidal closed direct login for third-party programs,
// and what remains is the device-code flow (see tidal.h). The player asks for
// a code, shows it in large type, and the user enters it on a phone; meanwhile
// Tidal is polled every few seconds to see whether anyone has.
//
// The polls are made by the worker, one at a time, and paced by an LVGL timer
// on the GUI thread: a sleep-and-retry loop inside a single job would hold the
// worker for the whole life of the code, which is minutes.
//
// The polling stops when the page is left, or it would be one request every two
// seconds forever, and sooner or later a login succeeding by itself on a page
// nobody is looking at.
// ---------------------------------------------------------------------------

static lv_obj_t *login_hint;
// The login QR. Sized to the panel, not to a phantom 480-px screen: 200 px on
// the large display, where there is room for it, and a smaller target on the
// 240-px TempoTec V1. A 200-px code with its quiet zone alone fills the V1's
// 320-px height and runs straight into the code label, the spinner and the
// privacy note below it.
#define LOGIN_QR_SIZE_LARGE 200
#define LOGIN_QR_SIZE_V1 64
// The quiet zone, the white border around it. The standard asks for four
// modules; here it is a fixed border, which works better at this size.
#define LOGIN_QR_QUIET_LARGE 10
#define LOGIN_QR_QUIET_V1 5

static lv_obj_t *login_qr;
static lv_obj_t *login_url;
static lv_obj_t *login_code;
static lv_obj_t *login_spin;
static lv_obj_t *login_message;
static lv_obj_t *login_retry;

static lv_timer_t *login_timer;
static int login_elapsed;	// seconds since the code arrived
static bool login_active;	// the page is open and the flow is running
static bool login_polling;	// a poll is in flight: never two at once

static void login_set_visible(lv_obj_t *widget, bool visible) {
	if (!widget) {
		return;
	}
	if (visible) {
		lv_obj_set_hidden(widget, false);
	} else {
		lv_obj_set_hidden(widget, true);
	}
}

static void login_stop(void) {
	login_active = false;
	login_polling = false;
	if (login_timer) {
		lv_timer_delete(login_timer);
		login_timer = NULL;
	}
}

// The flow ended without signing in: say what happened and leave a way to
// retry. Without the button the only way out would be to go back and re-enter,
// which on an expired code is what nine users in ten want to do.
static void login_ended(const char *message) {
	login_stop();
	lv_label_set_text(login_hint, "");
	lv_label_set_text(login_message, message && message[0] ? message : tr("tidal_sign_in_failed"));
	login_set_visible(login_qr, false);
	login_set_visible(login_url, false);
	login_set_visible(login_code, false);
	login_set_visible(login_spin, false);
	login_set_visible(login_message, true);
	login_set_visible(login_retry, true);
}

static void login_failed(const char *why) {
	if (!login_active) {
		return; // the page is gone: nobody left here to tell
	}
	login_ended(why);
}

static void login_poll_result(void) {
	login_polling = false;
	// A successful answer counts even if the page stopped waiting meanwhile:
	// the tokens are already written and the user is signed in, and ignoring it
	// would show "code expired" to someone who typed the code in time.
	if (!login_active && login_result != TIDAL_LOGIN_OK) {
		return;
	}
	switch (login_result) {
	case TIDAL_LOGIN_PENDING:
		break; // nobody has typed it yet: keep polling
	case TIDAL_LOGIN_OK:
		login_stop();
		rebuild_home();
		if (lv_screen_active() == login_screen) {
			switch_screen(tidal_screen);
		}
		toast_success("signed_in");
		break;
	case TIDAL_LOGIN_EXPIRED:
		login_ended(tr("tidal_the_code_has_expired"));
		break;
	case TIDAL_LOGIN_ERROR:
	default:
		// Only reached when the worker could not say why: when it can, the
		// answer goes through result_error and login_failed().
		login_ended(NULL);
		break;
	}
}

static void login_tick_cb(lv_timer_t *timer) {
	(void)timer;
	if (!login_active) {
		return;
	}
	login_elapsed++;

	// The code has a lifetime after which Tidal stops recognising it; polling
	// past that point is pure traffic.
	if (login.expires_secs > 0 && login_elapsed >= login.expires_secs) {
		login_ended(tr("tidal_the_code_has_expired"));
		return;
	}

	int interval = login.interval_secs > 0 ? login.interval_secs : 2;
	if (login_elapsed % interval != 0) {
		return;
	}
	if (login_polling) {
		return; // the previous poll has not come back yet
	}

	login_polling = true;
	job_t job = {0};
	job.kind = JOB_LOGIN_POLL;
	run(&job, NULL);
}

// The code arrived: show it, and start the countdown from here.
static void login_code_arrived(void) {
	if (!login_active) {
		return;
	}
	lv_label_set_text(login_code, login.user_code);
	login_set_visible(login_code, true);

	// The QR first: if it generates, the written URL is unnecessary and the
	// wording changes accordingly -- scan, not type.
	bool qr_ok = login_qr && login.verification_url[0] &&
				 lv_qrcode_update(login_qr, login.verification_url, (uint32_t)strlen(login.verification_url)) ==
					 LV_RESULT_OK;

	login_set_visible(login_qr, qr_ok);
	login_set_visible(login_url, !qr_ok);
	if (qr_ok) {
		lv_label_set_text(login_hint, tr("tidal_login_qr_note"));
	} else {
		lv_label_set_text(login_hint, tr("tidal_login_address_note"));
		lv_label_set_text(login_url, login.verification_url);
	}
	login_set_visible(login_spin, true);
	login_set_visible(login_message, false);
	login_set_visible(login_retry, false);

	login_elapsed = 0;
	if (!login_timer) {
		login_timer = lv_timer_create(login_tick_cb, 1000, NULL);
	}
}

static void login_start(void) {
	login_stop();
	login_active = true;
	login_elapsed = 0;

	lv_label_set_text(login_hint, tr("tidal_asking_code"));
	lv_label_set_text(login_url, "");
	lv_label_set_text(login_code, "");
	login_set_visible(login_url, false);
	login_set_visible(login_code, false);
	login_set_visible(login_spin, true);
	login_set_visible(login_message, false);
	login_set_visible(login_retry, false);

	job_t job = {0};
	job.kind = JOB_LOGIN_BEGIN;
	run(&job, NULL);
}

static void login_retry_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active()) {
		return;
	}
	login_start();
}

// The page is leaving: the polling stops here, however it was left (chevron,
// gesture, or a successful login).
static void login_unloaded_cb(lv_event_t *e) {
	(void)e;
	login_stop();
}

static void paint_login(void) {
	if (!login_url) {
		return;
	}
	lv_obj_set_style_text_color(login_url, theme()->accent, 0);
	lv_obj_set_style_text_color(login_code, theme()->text_primary, 0);
	lv_obj_set_style_bg_color(login_retry, theme()->accent, 0);
	lv_obj_set_style_text_color(lv_obj_get_child(login_retry, 0), theme_on_accent(), 0);
}

static void build_login_page(gui_config_t *cfg) {
	login_screen = lv_obj_create(NULL);
	lv_obj_add_style(login_screen, &theme_style_screen, 0);

	settingsrow_title(login_screen, cfg, "tidal_sign_in_to_tidal");
	int top = settingsrow_content_top(cfg);

	// The QR is sized to the panel: the V1's 240x320 leaves room for a
	// 64-px code with its quiet zone, the written code and the spinner below
	// it, and the privacy note at the foot of the page -- all of which a
	// 200-px code (sized for a 480-px screen) would run into.
	bool compact = cfg->screen_width < 320;
	int qr_size = compact ? LOGIN_QR_SIZE_V1 : LOGIN_QR_SIZE_LARGE;
	int qr_quiet = compact ? LOGIN_QR_QUIET_V1 : LOGIN_QR_QUIET_LARGE;

	// A single centred column: there is nothing to touch here except the retry
	// button, and everything on it has to be readable from a distance with a
	// phone in hand. The row gap is tight so the stack fits the small panel.
	lv_obj_t *box = lv_obj_create(login_screen);
	lv_obj_set_size(box, cfg->screen_width - 2 * cfg->padding, LV_SIZE_CONTENT);
	lv_obj_align(box, LV_ALIGN_TOP_MID, 0, top);
	lv_obj_set_style_bg_opa(box, 0, 0);
	lv_obj_set_style_border_width(box, 0, 0);
	lv_obj_set_style_pad_all(box, 0, 0);
	lv_obj_set_style_pad_row(box, compact ? 6 : 22, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	login_hint = lv_label_create(box);
	lv_label_set_long_mode(login_hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(login_hint, lv_pct(100));
	lv_obj_set_style_text_align(login_hint, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(login_hint, &theme_style_text, 0);
	lv_obj_set_style_text_font(login_hint, compact ? &font_ui_14 : &font_ui_20, 0);
	lv_label_set_text(login_hint, "");

	// The QR, which is the URL. It encodes verificationUriComplete, the one
	// that already carries the code, so the phone lands on the filled-in page
	// without anything being typed.
	//
	// Fixed black and white, not theme colours: a QR is an optical target, and
	// drawing it in the accent colour on a dark background gives a contrast a
	// camera may not resolve. The white border is not decoration: the quiet
	// zone is part of the standard, and without it many readers will not lock
	// onto the code.
	login_qr = lv_qrcode_create(box);
	lv_qrcode_set_size(login_qr, qr_size);
	lv_qrcode_set_dark_color(login_qr, lv_color_black());
	lv_qrcode_set_light_color(login_qr, lv_color_white());
	lv_obj_set_style_border_color(login_qr, lv_color_white(), 0);
	lv_obj_set_style_border_width(login_qr, qr_quiet, 0);
	lv_obj_set_style_bg_color(login_qr, lv_color_white(), 0);
	lv_obj_set_style_bg_opa(login_qr, LV_OPA_COVER, 0);

	// The written URL stays as a fallback, shown only when the QR could not be
	// generated. A login flow that cannot start because a library refused,
	// with no other way in, would be a dead end.
	login_url = lv_label_create(box);
	lv_label_set_long_mode(login_url, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(login_url, lv_pct(100));
	lv_obj_set_style_text_align(login_url, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(login_url, compact ? &font_ui_16 : &font_ui_26, 0);
	lv_label_set_text(login_url, "");

	// The code below, bold and on one line: the fallback for anyone who cannot
	// scan the QR, read from a distance while typing on a phone. LONG_CLIP and
	// not WRAP -- five letters broken in half are worse than five small
	// letters -- and the extra letter spacing keeps adjacent characters from
	// being confused while copying.
	login_code = lv_label_create(box);
	lv_label_set_long_mode(login_code, LV_LABEL_LONG_CLIP);
	lv_obj_set_style_text_font(login_code, compact ? &font_ui_24_bold : &font_ui_36_bold, 0);
	lv_obj_set_style_text_letter_space(login_code, compact ? 3 : 5, 0);
	lv_label_set_text(login_code, "");

	login_spin = spinner_create(box, compact ? &icon_loader_small : &icon_loader_big);

	login_message = lv_label_create(box);
	lv_label_set_long_mode(login_message, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(login_message, lv_pct(100));
	lv_obj_set_style_text_align(login_message, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(login_message, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(login_message, compact ? &font_ui_14 : &font_ui_20, 0);
	lv_label_set_text(login_message, "");

	login_retry = lv_btn_create(box);
	lv_obj_set_size(login_retry, LV_SIZE_CONTENT, compact ? 44 : 56);
	lv_obj_set_style_pad_hor(login_retry, compact ? 16 : 22, 0);
	lv_obj_set_style_radius(login_retry, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(login_retry, 0, 0);
	lv_obj_set_style_border_width(login_retry, 0, 0);
	lv_obj_add_event_cb(login_retry, login_retry_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *retry_label = lv_label_create(login_retry);
	lv_label_set_text(retry_label, tr("tidal_ask_for_a_new_code"));
	lv_obj_set_style_text_font(retry_label, compact ? &font_ui_14 : &font_ui_20, 0);
	lv_obj_center(retry_label);

	login_set_visible(login_url, false);
	login_set_visible(login_code, false);
	login_set_visible(login_spin, false);
	login_set_visible(login_message, false);
	login_set_visible(login_retry, false);

	lv_obj_t *note = lv_label_create(login_screen);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, cfg->screen_width - 2 * cfg->padding);
	lv_obj_align(note, LV_ALIGN_BOTTOM_MID, 0, -cfg->padding - (compact ? 4 : 10));
	lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, compact ? &font_ui_14 : &font_ui_18, 0);
	lv_label_set_text(note, tr("tidal_login_privacy_note"));

	paint_login();
	theme_register_refresh(paint_login);
	lv_obj_add_event_cb(login_screen, login_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(login_screen);
}

static void open_login_cb(lv_event_t *e) {
	(void)e;
	switch_screen(login_screen);
	login_start();
}

// ---------------------------------------------------------------------------
// the main page
// ---------------------------------------------------------------------------

static lv_obj_t *home_container;
static lv_obj_t *settings_btn;
static lv_obj_t *search_btn;
static lv_obj_t *downloads_btn;
static gui_config_t *tidal_cfg;

// The showcases Tidal offers, with the short name tidal.c expects.
static const char *const FEATURED_TYPES[3] = {"new", "top", "recommended"};
static const char *const FEATURED_NAMES[3] = {"new_releases", "tidal_most_streamed", "tidal_recommended_for_you"};

// The showcases this session found empty. A showcase that answered with
// nothing is not offered again: the endpoint behind it is the only one in all
// of tidal.c that no other program still uses, and a row that leads to the
// same nothing every time is worse than no row.
//
// Not permanent, though: this is cleared on every return to the main page. From
// here the difference between "Tidal retired this showcase" and "the Wi-Fi
// dropped a packet" is invisible, so a single bad moment must not cost a row
// until the player is restarted.
static bool featured_hidden[3];

// ---------------------------------------------------------------------------
// the rows of the main page
//
// Eight of them, and the user decides which are there and in what order. Someone
// who never opens the showcases wants them gone; someone who plays the favourite
// tracks every evening wants them on top. Stored in the configuration as a
// comma-separated order and a bit mask of the hidden ones.
// ---------------------------------------------------------------------------

enum {
	HOME_FAV_TRACKS = 0,
	HOME_FAV_ALBUMS,
	HOME_FAV_ARTISTS,
	HOME_PLAYLISTS,
	HOME_NEW,
	HOME_TOP,
	HOME_RECOMMENDED,
	// These numbers are what a saved order and the hidden mask are written in,
	// so a row the page gains later takes the next one, whatever its place on
	// the page: that is HOME_DEFAULT_ORDER's to say.
	HOME_FAV_PLAYLISTS,
	HOME_ROWS,
};

// The page as it is before anyone has arranged it. The favourite playlists sit
// under the account's own: four rows are what the 320-px panel shows before the
// page is scrolled, "My playlists" is the fourth, and a new row above it would
// have pushed it out of sight for everyone who is used to finding it there.
static const int HOME_DEFAULT_ORDER[] = {
	HOME_FAV_TRACKS, HOME_FAV_ALBUMS, HOME_FAV_ARTISTS, HOME_PLAYLISTS,
	HOME_FAV_PLAYLISTS, HOME_NEW, HOME_TOP, HOME_RECOMMENDED,
};
_Static_assert(sizeof(HOME_DEFAULT_ORDER) / sizeof(HOME_DEFAULT_ORDER[0]) == HOME_ROWS,
			   "every row of the main page has a place in the default order");

static int home_order[HOME_ROWS];
static bool home_hidden[HOME_ROWS];
static bool home_layout_loaded;

static const char *home_row_name(int row) {
	switch (row) {
	case HOME_FAV_TRACKS:
		return "favourite_tracks";
	case HOME_FAV_ALBUMS:
		return "favourite_albums";
	case HOME_FAV_ARTISTS:
		return "favourite_artists";
	case HOME_PLAYLISTS:
		return "my_playlists";
	case HOME_FAV_PLAYLISTS:
		return "favourite_playlists";
	case HOME_NEW:
		return FEATURED_NAMES[0];
	case HOME_TOP:
		return FEATURED_NAMES[1];
	case HOME_RECOMMENDED:
		return FEATURED_NAMES[2];
	default:
		return "";
	}
}

static void home_layout_load(void) {
	if (home_layout_loaded) {
		return;
	}
	home_layout_loaded = true;

	// A comma-separated order, as saved. Anything unreadable falls back to the
	// default order, and a row named by no number is put in: a configuration
	// written by an older build (or edited by hand) must not lose a row that
	// the page has since gained.
	const char *saved = config_get("tidal", "home_order", "");
	bool seen[HOME_ROWS] = {false};
	int count = 0;
	for (const char *p = saved; p && *p && count < HOME_ROWS; p++) {
		if (*p < '0' || *p >= '0' + HOME_ROWS) {
			continue;
		}
		int row = *p - '0';
		if (seen[row]) {
			continue;
		}
		seen[row] = true;
		home_order[count++] = row;
	}
	// Where a row that was not named goes: straight under the row it follows
	// on the untouched page, wherever the saved order has put that one (and at
	// the top, for the row that follows none). Appended instead, it would be
	// the eighth row, a whole screen down on the V1 and below rows the user
	// had arranged without it. Walked in the default order, so the row to go
	// under is always placed by the time it is looked for, and with nothing
	// saved at all what comes out is the default order itself.
	for (int at = 0; at < HOME_ROWS; at++) {
		int row = HOME_DEFAULT_ORDER[at];
		if (seen[row]) {
			continue;
		}
		int slot = 0;
		for (int i = 0; at > 0 && i < count; i++) {
			if (home_order[i] == HOME_DEFAULT_ORDER[at - 1]) {
				slot = i + 1;
				break;
			}
		}
		memmove(&home_order[slot + 1], &home_order[slot], (size_t)(count - slot) * sizeof(home_order[0]));
		home_order[slot] = row;
		seen[row] = true;
		count++;
	}

	long mask = config_get_int("tidal", "home_hidden", 0);
	for (int row = 0; row < HOME_ROWS; row++) {
		home_hidden[row] = ((mask >> row) & 1) != 0;
	}
}

static void home_layout_save(void) {
	char order[32];
	size_t used = 0;
	for (int slot = 0; slot < HOME_ROWS && used < sizeof(order); slot++) {
		used += (size_t)snprintf(order + used, sizeof(order) - used, "%s%d", slot ? "," : "",
								 home_order[slot]);
	}
	config_set("tidal", "home_order", order);

	long mask = 0;
	for (int row = 0; row < HOME_ROWS; row++) {
		if (home_hidden[row]) {
			mask |= 1L << row;
		}
	}
	config_set_int("tidal", "home_hidden", mask);
	config_save();
}

static const int QUALITY_VALUES[4] = {TIDAL_QUALITY_LOW, TIDAL_QUALITY_HIGH, TIDAL_QUALITY_LOSSLESS,
									  TIDAL_QUALITY_HIRES};

// The perceived quality first, then the format underneath: "High" alone is not
// distinguishable from "Hi-res", and "AAC 320" alone tells nobody it is lossy.
static const char *const QUALITY_NAMES[4] = {"tidal_low_aac_96", "tidal_high_aac_320", "tidal_cd_flac_16_44",
											 "tidal_hi_res_flac_24"};

// The SD cache ceiling presets, the same set SoundCloud and Jellyfin offer.
// The last is 0: unlimited, held back only by free card space.
#define TIDAL_CACHE_PRESET_COUNT 6
static const int TIDAL_CACHE_PRESET_MB[TIDAL_CACHE_PRESET_COUNT] = {512, 1024, 2048, 4096, 8192, 0};

// The two corner buttons: the gear (Tidal settings) and the magnifier. Shown
// only when signed in, because otherwise there is nothing to configure and
// nothing to search.
static bool tidal_network_up(void) {
	if (!wifi_get_enabled()) {
		return false;
	}
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED;
}

static bool tidal_last_network_up;

static void tidal_network_watch_cb(lv_timer_t *timer) {
	(void)timer;
	if (lv_screen_active() != tidal_screen) {
		return;
	}
	bool up = tidal_network_up();
	if (up != tidal_last_network_up) {
		tidal_last_network_up = up;
		update_corner_buttons();
	}
}

static void update_corner_buttons(void) {
	bool configured = tidal_configured() && tidal_logged_in() && !selecting;
	bool search = configured && tidal_network_up();
	bool downloads = tidalcache_ready() && !selecting;
	int slot = 0;
	if (settings_btn) {
		lv_obj_set_hidden(settings_btn, !configured);
		if (configured) {
			settingsrow_place_corner_button(settings_btn, tidal_cfg, slot++);
		}
	}
	if (downloads_btn) {
		lv_obj_set_hidden(downloads_btn, !downloads);
		if (downloads) {
			settingsrow_place_corner_button(downloads_btn, tidal_cfg, slot++);
		}
	}
	if (search_btn) {
		lv_obj_set_hidden(search_btn, !search);
		if (search) {
			settingsrow_place_corner_button(search_btn, tidal_cfg, slot++);
		}
	}
	if (tidal_screen && tidal_cfg) {
		settingsrow_title_corner_slots(settingsrow_page_title(tidal_screen), tidal_cfg, slot);
	}
	tidal_last_network_up = tidal_network_up();

	// The list's own corner: when not selecting, an album or playlist track
	// view holds a download button in slot 0; while rows are being chosen it
	// trades it for the tick that asks what to do and the way out, and its
	// heading gets the width those buttons are not using.
	bool show_list_download = !selecting && result_count > 0 &&
							  (list_kind == JOB_ALBUM_TRACKS || list_kind == JOB_PLAYLIST_TRACKS ||
							   list_kind == JOB_FAV_PLAYLIST_TRACKS);
	if (list_download_btn) {
		lv_obj_set_hidden(list_download_btn, !show_list_download);
	}
	if (sel_action_btn) {
		lv_obj_set_hidden(sel_action_btn, !selecting);
	}
	if (sel_close_btn) {
		lv_obj_set_hidden(sel_close_btn, !selecting);
	}
	if (list_title && page_cfg) {
		settingsrow_title_corner_slots(list_title, page_cfg, selecting ? 2 : (show_list_download ? 1 : 0));
	}
}

// Same shape as the Music page corner buttons: transparent, aligned top right
// and stepped leftwards through the shared regular/compact slots.
static lv_obj_t *corner_button_on(lv_obj_t *parent, gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph,
								 lv_event_cb_t cb) {
	lv_obj_t *button = lv_btn_create(parent);
	settingsrow_place_corner_button(button, cfg, slot);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(icon, cfg);
	lv_obj_center(icon);

	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
	return button;
}

static lv_obj_t *corner_button(gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_event_cb_t cb) {
	return corner_button_on(tidal_screen, cfg, slot, glyph, cb);
}

// ---------------------------------------------------------------------------
// which rows the main page has, and in what order
//
// A page of its own rather than a menu: eight rows, each with a switch and two
// arrows, is more than a popover can say. The arrows move a row one step up or
// down the list; the switch decides whether the main page shows it at all.
// ---------------------------------------------------------------------------

static lv_obj_t *home_settings_screen;
static lv_obj_t *home_settings_container;

static void home_settings_rebuild(void);

// The chevron the corner buttons use, turned over for "down": there is one
// chevron glyph in the icon set, and rotating it beats a second file.
static lv_obj_t *home_arrow_button(lv_obj_t *parent, bool down, bool dim, lv_event_cb_t cb, int row) {
	int side = bp_pick(30, 52);
	lv_obj_t *button = lv_btn_create(parent);
	lv_obj_set_size(button, side, side);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);
	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, (void *)(intptr_t)row);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, &icon_chevron_up);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	if (down) {
		lv_image_set_rotation(icon, 1800);
	}
	if (dim) {
		lv_obj_set_style_image_opa(icon, LV_OPA_30, 0);
	}
	lv_obj_center(icon);
	return button;
}

// The switch and the arrows change the list they are drawn in, so the page is
// rebuilt after the event has returned: deleting the widget whose callback is
// running is the one thing an event handler must not do.
static void home_settings_deferred_rebuild(void *user) {
	(void)user;
	home_settings_rebuild();
}

static int home_slot_of(int row) {
	for (int slot = 0; slot < HOME_ROWS; slot++) {
		if (home_order[slot] == row) {
			return slot;
		}
	}
	return -1;
}

static void home_row_up_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int row = (int)(intptr_t)lv_event_get_user_data(e);
	int slot = home_slot_of(row);
	if (slot <= 0) {
		return;
	}
	home_order[slot] = home_order[slot - 1];
	home_order[slot - 1] = row;
	home_layout_save();
	rebuild_home();
	gui_post(home_settings_deferred_rebuild, NULL);
}

static void home_row_down_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int row = (int)(intptr_t)lv_event_get_user_data(e);
	int slot = home_slot_of(row);
	if (slot < 0 || slot >= HOME_ROWS - 1) {
		return;
	}
	home_order[slot] = home_order[slot + 1];
	home_order[slot + 1] = row;
	home_layout_save();
	rebuild_home();
	gui_post(home_settings_deferred_rebuild, NULL);
}

// On means "shown on the Tidal page", which is the way round that reads
// without a caption explaining it.
static void home_row_switch_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int row = (int)(intptr_t)lv_event_get_user_data(e);
	lv_obj_t *toggle = lv_event_get_target(e);
	home_hidden[row] = !lv_obj_has_state(toggle, LV_STATE_CHECKED);
	home_layout_save();
	rebuild_home();
}

static lv_obj_t *home_setting_row(lv_obj_t *parent, int row, int slot) {
	const bool compact = bp_is_tempotec_v1();
	const lv_font_t *name_font = compact ? &font_ui_18 : &font_ui_24;

	lv_obj_t *card = lv_obj_create(parent);
	lv_obj_set_width(card, lv_pct(100));
	// Two lines: the name across the top and the controls under it. Side by
	// side does not fit a translated name and three controls even on 480 px.
	lv_obj_set_height(card, compact ? 66 : 120);
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, compact ? bp_tile_radius() : 12, 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_hor(card, compact ? 8 : 20, 0);
	lv_obj_set_style_pad_ver(card, compact ? 4 : 12, 0);
	lv_obj_set_scrollable(card, false);
	lv_obj_set_event_bubble(card, true);

	lv_obj_t *name = lv_label_create(card);
	lv_label_set_text(name, tr(home_row_name(row)));
	lv_obj_add_style(name, &theme_style_text, 0);
	lv_obj_set_style_text_font(name, name_font, 0);
	lv_obj_set_width(name, lv_pct(100));
	lv_label_set_long_mode(name, LV_LABEL_LONG_DOT);
	lv_obj_set_height(name, lv_font_get_line_height(name_font));
	lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 0);

	lv_obj_t *controls = lv_obj_create(card);
	lv_obj_set_size(controls, lv_pct(100), compact ? 30 : 52);
	lv_obj_align(controls, LV_ALIGN_BOTTOM_LEFT, 0, 0);
	lv_obj_set_style_bg_opa(controls, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(controls, 0, 0);
	lv_obj_set_style_pad_all(controls, 0, 0);
	lv_obj_set_style_pad_gap(controls, compact ? 4 : 12, 0);
	lv_obj_set_scrollable(controls, false);
	lv_obj_set_event_bubble(controls, true);
	lv_obj_set_flex_flow(controls, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(controls, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	home_arrow_button(controls, false, slot == 0, home_row_up_cb, row);
	home_arrow_button(controls, true, slot == HOME_ROWS - 1, home_row_down_cb, row);

	// Pushes the switch to the far right, whatever the name above is.
	lv_obj_t *spacer = lv_obj_create(controls);
	lv_obj_set_size(spacer, 1, 1);
	lv_obj_set_flex_grow(spacer, 1);
	lv_obj_set_style_bg_opa(spacer, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(spacer, 0, 0);
	lv_obj_set_style_pad_all(spacer, 0, 0);
	lv_obj_set_clickable(spacer, false);
	lv_obj_set_scrollable(spacer, false);

	lv_obj_t *toggle = lv_switch_create(controls);
	lv_obj_set_size(toggle, compact ? 48 : 68, compact ? 28 : 36);
	theme_apply_switch(toggle);
	lv_obj_add_event_cb(toggle, home_row_switch_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)row);
	if (!home_hidden[row]) {
		lv_obj_add_state(toggle, LV_STATE_CHECKED);
	}

	return card;
}

static void home_settings_rebuild(void) {
	if (!home_settings_container) {
		return;
	}
	home_layout_load();
	// Where the page was scrolled to. Cleaning the container takes its content
	// height to nothing for an instant, and LVGL clamps the offset to that: the
	// page jumped to the top every time an arrow or a switch was touched, which
	// on a 320-px panel is most of the list. It is put back once the rows exist
	// again.
	int keep_scroll = (int)lv_obj_get_scroll_y(home_settings_container);
	lv_obj_clean(home_settings_container);

	lv_obj_t *note = lv_label_create(home_settings_container);
	lv_label_set_text(note, tr("tidal_home_note"));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_obj_set_width(note, lv_pct(100));
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_style_pad_bottom(note, 4, 0);

	for (int slot = 0; slot < HOME_ROWS; slot++) {
		home_setting_row(home_settings_container, home_order[slot], slot);
	}

	lv_obj_update_layout(home_settings_container);
	lv_obj_scroll_to_y(home_settings_container, keep_scroll, LV_ANIM_OFF);
}

static void home_settings_loaded_cb(lv_event_t *e) {
	(void)e;
	home_settings_rebuild();
}

static void open_home_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(home_settings_screen);
}

static void build_home_settings_page(gui_config_t *cfg) {
	home_settings_screen = lv_obj_create(NULL);
	home_settings_container = settingsrow_page(home_settings_screen, cfg, "tidal_home");
	lv_obj_add_event_cb(home_settings_screen, home_settings_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(home_settings_screen);
}

// ---------------------------------------------------------------------------
// Tidal settings
//
// The corner holds the gear (as on the Music page) and the magnifier; this
// page holds what is done once a year: quality as pills, like every other
// choice between alternatives in this interface, and sign-out as a row.
// ---------------------------------------------------------------------------

static lv_obj_t *tsettings_screen;
static lv_obj_t *quality_pills[4];
static lv_obj_t *cache_limit_pills[TIDAL_CACHE_PRESET_COUNT];
static lv_obj_t *cache_value;

static void quality_refresh(void) {
	int current = tidal_get_quality();
	for (int i = 0; i < 4; i++) {
		if (!quality_pills[i]) {
			continue;
		}
		settingsrow_pill_active(quality_pills[i], QUALITY_VALUES[i] == current);
	}
}

static void quality_pick_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	tidal_set_quality((int)(intptr_t)lv_event_get_user_data(e));
	quality_refresh();
}

// The SD cache ceiling: the same pill card SoundCloud and Jellyfin use, and a
// clear-cache row that shows how much of the ceiling the cached tracks take.
static void cache_limit_refresh(void) {
	int cur_mb = tidalcache_get_max_mb();
	for (int i = 0; i < TIDAL_CACHE_PRESET_COUNT; i++) {
		if (cache_limit_pills[i]) {
			settingsrow_pill_active(cache_limit_pills[i], TIDAL_CACHE_PRESET_MB[i] == cur_mb);
		}
	}
}

static void cache_label_refresh(void) {
	if (!cache_value) {
		return;
	}
	long long bytes = tidalcache_bytes();
	int max_mb = tidalcache_get_max_mb();

	char used_str[32];
	if (bytes >= 1024LL * 1024LL * 1024LL) {
		snprintf(used_str, sizeof(used_str), "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
	} else {
		snprintf(used_str, sizeof(used_str), "%.1f MB", (double)bytes / (1024.0 * 1024.0));
	}

	char cap_str[64];
	if (max_mb <= 0) {
		snprintf(cap_str, sizeof(cap_str), "%s", tr("tidal_cache_unlimited"));
	} else if (max_mb >= 1024 && (max_mb % 1024) == 0) {
		snprintf(cap_str, sizeof(cap_str), "%d GB", max_mb / 1024);
	} else {
		snprintf(cap_str, sizeof(cap_str), "%d MB", max_mb);
	}

	char buf[128];
	snprintf(buf, sizeof(buf), "%s / %s", used_str, cap_str);
	lv_label_set_text(cache_value, buf);
}

static void cache_limit_pill_cb(lv_event_t *e) {
	if (switcher_back_drag_active()) {
		return;
	}
	int mb = (int)(intptr_t)lv_event_get_user_data(e);
	tidalcache_set_max_mb(mb);
	cache_limit_refresh();
	cache_label_refresh();
}

static void clear_cache_confirmed(void *user) {
	(void)user;
	char active[512];
	audio_get_current_file(active, sizeof(active));
	if (tidalcache_owns(active)) {
		device_state_stop();
	}
	tidalcache_clear();
	cache_label_refresh();
	toast_success("tidal_cache_cleared");
}

static void clear_cache_cb(lv_event_t *e) {
	(void)e;
	confirm_show("tidal_clear_cache", tr("tidal_clear_cache_note"), "tidal_clear", clear_cache_confirmed, NULL);
}

static void settings_refresh(void) {
	quality_refresh();
	cache_limit_refresh();
	cache_label_refresh();
}

static void do_logout(void *user) {
	(void)user;
	tidal_logout();
	// The remembered favourites and playlists belonged to that account; under
	// another user they would be lies.
	tidalsync_forget();
	// So would its lists on the card: the favourites and the playlists are read
	// back for half a day before Tidal is asked again, which is long enough for
	// the next account to be shown this one's.
	listcache_drop(LISTCACHE_TIDAL_FAV_TRACKS);
	listcache_drop(LISTCACHE_TIDAL_FAV_ALBUMS);
	listcache_drop(LISTCACHE_TIDAL_FAV_ARTISTS);
	listcache_drop(LISTCACHE_TIDAL_FAV_PLAYLISTS);
	listcache_drop(LISTCACHE_TIDAL_PLAYLISTS);
	// And the tracks downloaded for that account are of no use to anyone.
	tidalcache_clear();
	// Not the covers: that directory is shared with Qobuz (see qobuzart.h),
	// and clearing it here would force a service unrelated to this sign-out to
	// download its own again.
	rebuild_home();
	toast_success("signed_out");
}

static void logout_cb(lv_event_t *e) {
	(void)e;
	// Just the question. The downloaded tracks do go, but they are transient
	// files the user never put there and does not know they have: mentioning
	// it here would make them weigh a decision over something that is not
	// theirs.
	char message[160];
	snprintf(message, sizeof(message), tr("sign_out_confirm_note"), tidal_display_name());
	confirm_show("tidal_sign_out_of_tidal", message, "sign_out", do_logout, NULL);
}

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	settings_refresh();
	switch_screen(tsettings_screen);
}

static void build_settings_page(gui_config_t *cfg) {
	tsettings_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(tsettings_screen, cfg, "tidal_settings");

	// Quality: the shared pill card, the same one "DSD output" and "Replay
	// gain" use. The pills were hand-built here before, at the 480-px size
	// (56 px tall, 22 px of side padding) regardless of the panel, so on the V1
	// they were nearly twice the height of every other pill in the interface
	// and spilled off the card.
	lv_obj_t *pills = NULL;
	settingsrow_pills(container, "audio_quality", &pills);
	for (int i = 0; i < 4; i++) {
		// These names go through tr(): half of each is a translatable word,
		// not an acronym.
		quality_pills[i] = settingsrow_pill(pills, QUALITY_NAMES[i], QUALITY_VALUES[i], quality_pick_cb);
	}

	// SD cache limit: the same pill card SoundCloud and Jellyfin use. The
	// ceiling was a fixed 1 GiB before; these pills let it be raised (or set
	// unlimited) without a rebuild, persisted as [tidal] cache_max_mb.
	lv_obj_t *cache_pills = NULL;
	settingsrow_pills(container, "tidal_cache_limit", &cache_pills);
	cache_limit_pills[0] = settingsrow_pill_text(cache_pills, "512 MB", 512, cache_limit_pill_cb);
	cache_limit_pills[1] = settingsrow_pill_text(cache_pills, "1 GB", 1024, cache_limit_pill_cb);
	cache_limit_pills[2] = settingsrow_pill_text(cache_pills, "2 GB", 2048, cache_limit_pill_cb);
	cache_limit_pills[3] = settingsrow_pill_text(cache_pills, "4 GB", 4096, cache_limit_pill_cb);
	cache_limit_pills[4] = settingsrow_pill_text(cache_pills, "8 GB", 8192, cache_limit_pill_cb);
	cache_limit_pills[5] = settingsrow_pill(cache_pills, "tidal_cache_unlimited", 0, cache_limit_pill_cb);

	// The cache's size and ceiling, on the right of the row that empties it.
	settingsrow_add(container, "tidal_clear_cache", &cache_value, clear_cache_cb, NULL);

	settingsrow_add(container, "tidal_home", NULL, open_home_settings_cb, NULL);

	settingsrow_action(container, "clear_search_history", clear_search_history_cb, NULL);

	// "Leave" said nothing about what would be left: this row signs the
	// account out. The confirmation follows the same word.
	settingsrow_action(container, "sign_out_of_tidal", logout_cb, NULL);

	settings_refresh();
	theme_register_refresh(settings_refresh);
	switcher_attach_back_gesture(tsettings_screen);
}

static void simple_job_cb(lv_event_t *e) {
	job_t job = {0};
	job.kind = (job_kind_t)(intptr_t)lv_event_get_user_data(e);
	run(&job, "loading");
}

static void featured_job_cb(lv_event_t *e) {
	int slot = (int)(intptr_t)lv_event_get_user_data(e);
	if (slot < 0 || slot >= 3) {
		return;
	}
	job_t job = {0};
	job.kind = JOB_FEATURED;
	job.index = slot;
	snprintf(job.text2, sizeof(job.text2), "%s", FEATURED_TYPES[slot]);
	snprintf(job.text, sizeof(job.text), "%s", tr(FEATURED_NAMES[slot]));
	run(&job, "loading");
}

// Called on returning to the main page: every showcase is tried again. It
// costs three requests that almost always succeed, and removes the case where
// a row disappears forever because of a one-second disconnection.
static void featured_reset(void) {
	for (int i = 0; i < 3; i++) {
		featured_hidden[i] = false;
	}
}

static void featured_gone(int slot) {
	if (slot < 0 || slot >= 3) {
		return;
	}
	featured_hidden[slot] = true;
	rebuild_home();
	// The row disappears and nothing else happens: no warning, because the
	// showcases are a bonus and an apology screen where a row of covers should
	// be is worse than one row fewer. The next entry to the page retries; see
	// the comment on featured_hidden.
}

// The "Wi-Fi settings" row of the no-network notice, as on the transfer page:
// it leads where the problem is fixed.
static void open_wifi_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

// Whether the network is really there. Tidal has nothing to show without it:
// every list comes from the server, and with no IP address each request ends
// in a generic error that does not tell the user what they need to know.
static bool wifi_is_connected(void) {
#ifdef HOST_BUILD
	// The simulator runs on a machine that has a network but no wlan0; without
	// this the page could not be tested.
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

static void rebuild_home(void) {
	lv_obj_clean(home_container);

	if (!tidal_configured()) {
		update_corner_buttons();
		stockkeys_ui_populate_missing(home_container, rebuild_home);
		return;
	}

	// The network comes before the login, and not the other way round: signing
	// in is a conversation with Tidal's servers, so with no network the "Sign
	// in" row could only fail. The notice says what is actually missing.
	if (!wifi_is_connected()) {
		update_corner_buttons();
		// The same notice as the Wi-Fi transfer page: centred message, with a
		// "Wi-Fi settings" row below that leads where it is fixed.
		lv_obj_t *note = lv_label_create(home_container);
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(note, lv_pct(100));
		lv_obj_add_style(note, &theme_style_text, 0); // normal colour: it is an instruction
		lv_obj_set_style_text_font(note, &font_ui_22, 0);
		lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_pad_hor(note, 4, 0);
		lv_obj_set_style_pad_top(note, 14, 0);
		lv_label_set_text(note, tr("enable_wi_fi_first"));
		lv_obj_t *row = settingsrow_add(home_container, "wi_fi_settings", NULL, open_wifi_settings_cb, NULL);
		lv_obj_set_style_margin_top(row, 16, 0);
		return;
	}

	if (!tidal_logged_in()) {
		update_corner_buttons();
		settingsrow_add(home_container, "sign_in", NULL, open_login_cb, NULL);
		return;
	}

	// No "Search" row: it is the magnifier in the corner, where it sits on
	// every other searchable page.
	//
	// The rows come in the order the user chose, minus the ones they hid (and
	// minus a showcase that answered with nothing this session).
	home_layout_load();
	for (int slot = 0; slot < HOME_ROWS; slot++) {
		int row = home_order[slot];
		if (home_hidden[row]) {
			continue;
		}
		switch (row) {
		case HOME_FAV_TRACKS:
			settingsrow_add(home_container, "favourite_tracks", NULL, simple_job_cb,
							(void *)(intptr_t)JOB_FAV_TRACKS);
			break;
		case HOME_FAV_ALBUMS:
			settingsrow_add(home_container, "favourite_albums", NULL, simple_job_cb,
							(void *)(intptr_t)JOB_FAV_ALBUMS);
			break;
		case HOME_FAV_ARTISTS:
			settingsrow_add(home_container, "favourite_artists", NULL, simple_job_cb,
							(void *)(intptr_t)JOB_FAV_ARTISTS);
			break;
		case HOME_PLAYLISTS:
			settingsrow_add(home_container, "my_playlists", NULL, simple_job_cb,
							(void *)(intptr_t)JOB_USER_PLAYLISTS);
			break;
		case HOME_FAV_PLAYLISTS:
			settingsrow_add(home_container, "favourite_playlists", NULL, simple_job_cb,
							(void *)(intptr_t)JOB_FAV_PLAYLISTS);
			break;
		case HOME_NEW:
		case HOME_TOP:
		case HOME_RECOMMENDED: {
			int showcase = row - HOME_NEW;
			if (featured_hidden[showcase]) {
				break;
			}
			settingsrow_add(home_container, FEATURED_NAMES[showcase], NULL, featured_job_cb,
							(void *)(intptr_t)showcase);
			break;
		}
		default:
			break;
		}
	}

	update_corner_buttons();
}

// "Show album" in the player, for a Tidal track: opens the album's track list
// as if reached from search. The job is the usual JOB_ALBUM_TRACKS.
bool tidalpage_open_album(const char *album_id, const char *title) {
	if (!album_id || !album_id[0] || !tidal_logged_in()) {
		return false;
	}
	job_t job = {0};
	job.kind = JOB_ALBUM_TRACKS;
	snprintf(job.id_text, sizeof(job.id_text), "%s", album_id);
	snprintf(job.text, sizeof(job.text), "%s", title && title[0] ? title : tr("tidal"));
	run(&job, "loading");
	return true;
}

bool tidalpage_search_artist(const char *artist) {
	if (!artist || !artist[0] || !tidal_logged_in()) {
		return false;
	}
	job_t job = {0};
	job.kind = JOB_SEARCH_ARTISTS;
	snprintf(job.text, sizeof(job.text), "%s", artist);
	run(&job, "loading");
	return true;
}

static void home_loaded_cb(lv_event_t *e) {
	(void)e;
	// The playback cache is on the card, like Qobuz's: a hi-res track is far
	// too large for the internal data partition. Explicit downloads are copied
	// from it to Music/Tidal when kept.
	tidalcache_set_root(storage_sd_root());
	qobuzart_set_root(storage_sd_root());
	listcache_set_root(storage_sd_root());

	// Every showcase is tried again: the one that did not answer last time may
	// well have been a one-second disconnection.
	featured_reset();

	// And the album and artist mirrors are read once, so a row's menu can say
	// Remove for something already in the favourites: the same answer the track
	// mirror has always given. Cheap after the first visit -- both return at
	// once when they are known.
	tidalsync_albums_refresh(NULL);
	tidalsync_artists_refresh(NULL);

	// The page is rebuilt on every open, not once at startup. Everything it
	// depends on can have changed while elsewhere: the network, the keys, and
	// -- more so than on Qobuz -- the login, because a Tidal token lasts a
	// week and the automatic refresh may have failed.
	rebuild_home();
}

// ---------------------------------------------------------------------------

static void list_download_cb(lv_event_t *e) {
	(void)e;
	if (switcher_back_drag_active() || player_sheet_drag_active() || bulk_running || !have_current_list) {
		return;
	}
	if (list_kind == JOB_ALBUM_TRACKS) {
		download_collection(JOB_DOWNLOAD_ALBUM, current_list_job.id_text, current_list_job.text);
	} else if (list_kind == JOB_PLAYLIST_TRACKS || list_kind == JOB_FAV_PLAYLIST_TRACKS) {
		download_collection(JOB_DOWNLOAD_PLAYLIST, current_list_job.id_text, current_list_job.text);
	}
}

static void build_list_page(gui_config_t *cfg) {
	page_cfg = cfg;
	list_screen = lv_obj_create(NULL);
	lv_obj_add_event_cb(list_screen, list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(list_screen, list_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	list_container = settingsrow_page(list_screen, cfg, "tidal");
	list_title = settingsrow_page_title(list_screen);

	// The list's corner: whole-collection download on open albums/playlists,
	// traded for the selection tick and close button while choosing rows.
	list_download_btn = corner_button_on(list_screen, cfg, 0, &icon_download, list_download_cb);
	sel_action_btn = corner_button_on(list_screen, cfg, 0, &icon_check, bulk_sheet_cb);
	sel_close_btn = corner_button_on(list_screen, cfg, 1, &icon_close, bulk_cancel_cb);
	lv_obj_set_hidden(list_download_btn, true);
	lv_obj_set_hidden(sel_action_btn, true);
	lv_obj_set_hidden(sel_close_btn, true);

	list_empty = lv_label_create(list_screen);
	lv_label_set_text(list_empty, tr("no_results"));
	lv_obj_set_style_text_align(list_empty, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(list_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(list_empty, &font_ui_24, 0);
	lv_obj_align(list_empty, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg) + 100);
	lv_obj_set_hidden(list_empty, true);

	lv_obj_add_event_cb(list_container, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	switcher_attach_back_gesture(list_screen);
	switcher_set_back_guard(list_screen, list_back_guard);
	switcher_set_back_guard_peek(list_screen, list_back_has_step);
	// The leftward drag that pulls in the player, as on every other browsable
	// page.
	player_sheet_attach_drag(list_screen, true);
	player_sheet_attach_drag(list_container, true);
}

void tidalpage_init(gui_config_t *cfg) {
	tidal_screen = lv_obj_create(NULL);
	home_container = settingsrow_page(tidal_screen, cfg, "tidal");

	// Two buttons top right, like the Music page gear. The title has to be
	// told the corner is taken, or its text runs underneath them.
	settingsrow_title_corner_slots(settingsrow_page_title(tidal_screen), cfg, 2);
	tidal_cfg = cfg;
	settings_btn = corner_button(cfg, 0, &icon_music_settings, open_settings_cb);
	search_btn = corner_button(cfg, 1, &icon_search, open_search_cb);
	downloads_btn = corner_button(cfg, 2, &icon_podcast_downloaded, open_downloads_cb);

	build_list_page(cfg);
	build_search_page(cfg);
	build_settings_page(cfg);
	build_home_settings_page(cfg);
	build_login_page(cfg);
	build_busy_layer();
	build_download_layer(cfg);
	tidalcache_set_slow_start_cb(on_slow_start);
	lv_timer_create(tidal_network_watch_cb, 1000, NULL);

	// "Can this file play right now?". Added, not set: device_state keeps a
	// list of these precisely because there are two services, so the Qobuz one
	// sits alongside without either overriding the other. A path that is not
	// a Tidal one returns true immediately.
	device_state_add_prepare_cb(tidalpage_prepare_track);

	// Start the worker while this page is initialised. It waits on its
	// condition until do_play() or the queue watchdog names a track; restored
	// queues can also submit their current track through tidalpage_prepare_track.
	prefetch_submit(0);

	// The queue watchdog: tells the prefetch thread how far the ready tracks
	// reach. One second is enough -- these are tracks, not frames.
	lv_timer_create(queue_watch_cb, 1000, NULL);
	// Created paused: the first cover request resumes it.
	art_timer = lv_timer_create(art_poll_cb, 120, NULL);
	lv_timer_pause(art_timer);
	art_drop_timer = lv_timer_create(art_drop_cb, ART_DROP_DELAY_MS, NULL);
	lv_timer_pause(art_drop_timer);
	qobuzart_set_root(storage_sd_root());
	listcache_set_root(storage_sd_root());

	// The card, which is the only storage with room for a hi-res track. NULL
	// when there is none, and then Tidal says so instead of downloading.
	tidalcache_set_root(storage_sd_root());
	rebuild_home();

	lv_obj_add_event_cb(tidal_screen, home_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(tidal_screen);
	player_sheet_attach_drag(tidal_screen, true);
	player_sheet_attach_drag(home_container, true);
}
