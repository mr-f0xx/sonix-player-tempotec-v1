#ifndef AUDIOBOOKSHELF_H
#define AUDIOBOOKSHELF_H

#include <stdbool.h>
#include <stddef.h>

// Audiobookshelf self-hosted audiobook server client.
//
// Every network call blocks and belongs on a worker thread, never on the GUI
// or audio thread. No third-party application API key is required.
//
// Authentication is username + password (`POST /login`), which exchanges the
// password once for a revocable Audiobookshelf API token (a JWT the server
// also accepts as a `?token=` query parameter on GET requests). The password
// is never written to disk; only the server address, username, user id and
// token are persisted, atomically (`.tmp` + `fsync` + `rename`) with mode
// 0600. On later boots the saved token is validated with `GET /api/authorize`
// instead of asking for the password again.
//
// Playback opens a server playback session (`POST /api/items/<id>/play`),
// which returns the book's audio tracks (direct-play `contentUrl`s), chapters
// and the saved resume position. The session is kept in sync while listening
// (`POST /api/session/<id>/sync`) and closed when playback stops
// (`POST /api/session/<id>/close`), so progress follows the book across
// devices. Streaming itself is done by audiobookshelfstream.c over the shared
// streambridge RAM ring; this file only speaks the REST API.

#define ABS_SERVER_MAX 512
#define ABS_USER_MAX 128
#define ABS_PASSWORD_MAX 256
#define ABS_TOKEN_MAX 1024
#define ABS_ID_MAX 128
#define ABS_URL_MAX 2048
#define ABS_PAGE_SIZE 50
#define ABS_MAX_TRACKS 128
#define ABS_MAX_CHAPTERS 256

typedef struct {
	char server[ABS_SERVER_MAX]; // base URL, including any reverse-proxy prefix
	char username[ABS_USER_MAX];
	char password[ABS_PASSWORD_MAX]; // transient only, never persisted to disk
} abs_credentials_t;

typedef struct {
	char server[ABS_SERVER_MAX];
	char user_id[ABS_ID_MAX];
	char username[ABS_USER_MAX];
	char library_id[ABS_ID_MAX]; // default/selected library, "" when none
	char library_name[200];
	bool logged_in;
	bool remembered;
} abs_account_info_t;

typedef enum {
	ABS_ITEM_LIBRARY = 0,
	ABS_ITEM_BOOK = 1,
} abs_item_kind_t;

// One row of a browse list. For libraries `title` is the library name; for
// books it is the book title with author/narrator/series alongside.
typedef struct {
	abs_item_kind_t kind;
	char id[ABS_ID_MAX];
	char title[200];
	char author[128]; // authorName (books) or "" (libraries)
	char narrator[128];
	char series[128];
	char series_sequence[32];
	char media_type[16]; // "book" / "podcast" (libraries); "" for books
	int duration; // book duration in seconds (0 for libraries)
	int num_files;
	double progress; // 0..1 from media progress, -1 when unknown
	double current_time; // resume position in seconds
	bool is_finished;
	bool has_cover;
} abs_entry_t;

typedef enum {
	ABS_BROWSE_LIBRARIES = 0,
	ABS_BROWSE_ITEMS = 1, // id = library id, paginated
	ABS_BROWSE_CONTINUE = 2, // items in progress (all libraries)
	ABS_BROWSE_SEARCH = 3, // id = library id, query in `query`
	ABS_BROWSE_RECENT = 4, // id = library id, newest first
} abs_browse_t;

// One audio file of a book, as the play session reports it. `content_url` is
// the server-relative direct-play URL (e.g. "/s/item/<id>/<file>"); the full
// streaming URL is built with abs_track_stream_url().
typedef struct {
	int index;
	char title[200];
	char content_url[1024]; // server-relative, may contain spaces
	char mime[64];
	char ext[16]; // lowercase extension, e.g. "mp3"
	double duration; // seconds
	double start_offset; // seconds into the book
} abs_track_t;

typedef struct {
	int id;
	char title[200];
	double start;
	double end;
} abs_chapter_t;

// The book's full metadata, as shown on the detail page.
typedef struct {
	char id[ABS_ID_MAX];
	char title[200];
	char author[128];
	char narrator[128];
	char series[128];
	char series_sequence[32];
	char description[1024];
	char publisher[128];
	char published_year[16];
	char language[32];
	double duration; // seconds
	int num_files;
	bool has_cover;
	bool explicit_content;
	double progress; // 0..1, -1 when unknown
	double current_time; // resume position in seconds
	bool is_finished;
} abs_book_t;

// An opened playback session: tracks, chapters and the resume position.
typedef struct {
	char session_id[ABS_ID_MAX];
	char item_id[ABS_ID_MAX];
	double duration; // book duration in seconds
	double current_time; // resume position in seconds
	abs_book_t book;
	int track_count;
	abs_track_t tracks[ABS_MAX_TRACKS];
	int chapter_count;
	abs_chapter_t chapters[ABS_MAX_CHAPTERS];
} abs_session_t;

typedef struct {
	double duration;
	double progress; // 0..1
	double current_time;
	bool is_finished;
	bool hide_from_continue;
} abs_progress_t;

// Startup initialisation (call once after config_init()). Loads the optional
// 0600 `audiobookshelf-credentials.json` (token + user id, never a password).
void abs_init(void);

// Normalizes and validates a server base URL (http:// or https://, IPv4/DNS
// host, optional port and reverse-proxy path prefix; strips trailing slashes).
bool abs_normalize_server(const char *raw, char *out, size_t out_size, char *error, size_t error_size);

// Authenticates with username + password against `credentials->server`.
// If `remember` is true, persists the revocable API token (mode 0600) but
// NEVER writes the password to disk.
bool abs_authenticate(const abs_credentials_t *credentials, bool remember, char *error, size_t error_size);

// Updates the remember-on-disk preference for the current session (writes or
// deletes `audiobookshelf-credentials.json`).
bool abs_set_remember(bool remember, char *error, size_t error_size);

// Active account snapshot & configuration helpers.
void abs_account_info(abs_account_info_t *out);
bool abs_logged_in(void);
bool abs_set_library(const char *library_id, const char *library_name);
bool abs_forget(void);
// Best-effort network logout + local forget (call from worker thread).
bool abs_logout_and_forget(void);

// Validates the current session against `/api/authorize`.
bool abs_ping(char *error, size_t error_size);

bool abs_api_busy(void);
const char *abs_last_error(void);

// Builds the `Authorization: Bearer <token>` header value (without the
// "Authorization: " prefix is NOT included; the full line is returned) ONLY
// when `for_url` matches the configured server's scheme, host and port.
// Writes an empty string otherwise (strict host isolation).
void abs_headers_for_url(const char *for_url, char *out, size_t out_size);

// Server-paginated browsing and search. Returns entry count >= 0, or -1 on
// error (`error` receives a translation key or server message). `more` is
// set when additional pages exist. `query` is used only by ABS_BROWSE_SEARCH.
int abs_browse(abs_browse_t browse, const char *id, const char *query, int offset, abs_entry_t *entries, int limit,
			   bool *more, char *error, size_t error_size);

// Full metadata for one book.
bool abs_get_book(const char *item_id, abs_book_t *out, char *error, size_t error_size);

// One audio file of a book, for offline downloads.
typedef struct {
	char ino[ABS_ID_MAX];
	char filename[200];
	char ext[16]; // lowercase, without the dot
	double duration; // seconds
} abs_file_t;

// The book's audio files in order. Returns count >= 0, or -1 on error.
int abs_get_files(const char *item_id, abs_file_t *files, int max, char *error, size_t error_size);

// Opens a playback session for a book: tracks, chapters and resume position.
// Blocks; call from a worker thread.
bool abs_open_session(const char *item_id, abs_session_t *out, char *error, size_t error_size);

// Session progress sync/close. `time_listened` is seconds listened since the
// last sync (the server counts listening time from it). Blocks; call from a
// worker thread.
bool abs_sync_session(const char *session_id, double current_time, double time_listened, double duration,
					  char *error, size_t error_size);
bool abs_close_session(const char *session_id, double current_time, double time_listened, double duration,
					   char *error, size_t error_size);

// Direct media-progress read/update (used when no session is open, e.g. after
// an offline download finishes). Blocks; call from a worker thread.
bool abs_get_progress(const char *item_id, abs_progress_t *out, char *error, size_t error_size);
bool abs_update_progress(const char *item_id, double current_time, double duration, bool is_finished,
						 char *error, size_t error_size);

// Full streaming URL for one session track (server base + content URL +
// `?token=`). Percent-encodes the content path. False when the track is an
// HLS/transcoded stream the player cannot decode (see abs_track_is_hls).
bool abs_track_stream_url(const abs_track_t *track, char *out, size_t size, char *error, size_t error_size);

// True when the track's content URL is an HLS manifest rather than a direct
// audio file.
bool abs_track_is_hls(const abs_track_t *track);

// Full download URL for one audio file of a book (`/api/items/<id>/file/<ino>/download?token=`).
bool abs_file_download_url(const char *item_id, const char *ino, char *out, size_t size, char *error,
						   size_t error_size);

// Cover image URL (`/api/items/<id>/cover?token=`).
bool abs_cover_url(const char *item_id, char *out, size_t size);

// True if the lowercase extension can be streamed natively by the player
// over the RAM ring (MP3, FLAC, Opus, DSF, DFF). Other codecs (M4B/M4A, WAV,
// ... ) are still downloadable for offline listening.
bool abs_ext_streamable(const char *ext);

#endif /* AUDIOBOOKSHELF_H */
