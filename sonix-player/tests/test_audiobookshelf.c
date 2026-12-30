// The Audiobookshelf client, end to end against a fake transport and a real
// temporary card. What is checked is what a listener notices: the server URL
// is accepted only when it is one, the password buys a token that survives a
// reboot, the library and the book pages read the server's JSON, a playback
// session carries its tracks, chapters and resume point, progress is reported
// back with the position that was actually heard, a downloaded book appears on
// the card as ordinary files, and a queue entry streams its bytes out of RAM.
//
// No sockets: http_request() and http_stream_open_ex() are replaced by a table
// of canned responses, so the suite runs anywhere and tests the parsing and the
// state machine rather than the network layer, which other suites cover.
#define _GNU_SOURCE 1

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"
#include "src/system/streaming/audiobookshelf.h"
#include "src/system/streaming/audiobookshelfdl.h"
#include "src/system/streaming/audiobookshelfstream.h"
#include "src/system/streaming/streambridge.h"

#include <assert.h>
#include <dirent.h>
#include <ftw.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- host stubs -------------------------------------------------------- */

const char *tr(const char *key) { return key ? key : ""; }
void thread_be_low_priority(const char *name) { (void)name; }

static char card[512];
const char *storage_sd_root(void) { return card; }
bool storage_card_attached(void) { return true; }
bool storage_sd_writable(void) { return true; }
bool usb_storage_active(void) { return false; }

/* ---- the fake transport ------------------------------------------------ */

// One canned REST answer. `path` is matched as a prefix of the request path.
typedef struct {
	const char *method;
	const char *path;
	int status;
	const char *body;
} route_t;

static const route_t routes[] = {
	{"POST", "/login", 200,
	 "{\"user\":{\"id\":\"usr_1\",\"username\":\"listener\",\"token\":\"tok_secret_123\"},"
	 "\"userDefaultLibraryId\":\"lib_books\"}"},
	{"GET", "/api/authorize", 200, "{\"id\":\"usr_1\",\"username\":\"listener\",\"token\":\"tok_secret_123\"}"},
	{"GET", "/api/me/items-in-progress", 200,
	 "{\"libraryItems\":[{\"id\":\"book_1\",\"media\":{\"metadata\":{\"title\":\"Dune\",\"authorName\":\"Frank "
	 "Herbert\"},\"duration\":72000,\"numAudioFiles\":2,\"coverPath\":\"/metadata/items/book_1/cover.jpg\"},"
	 "\"mediaProgress\":{\"progress\":0.25,\"currentTime\":18000,\"isFinished\":false}}]}"},
	{"GET", "/api/libraries/lib_books/items", 200,
	 "{\"results\":[{\"id\":\"book_1\",\"media\":{\"metadata\":{\"title\":\"Dune\",\"authorName\":\"Frank "
	 "Herbert\",\"narratorName\":\"Simon Vance\",\"seriesName\":\"Dune\",\"seriesSequence\":\"1\"},"
	 "\"duration\":72000,\"numAudioFiles\":2,\"coverPath\":\"/metadata/items/book_1/cover.jpg\"},"
	 "\"mediaProgress\":{\"progress\":0.25,\"currentTime\":18000,\"isFinished\":false}}],\"total\":120}"},
	{"GET", "/api/libraries/lib_books/search", 200,
	 "{\"book\":[{\"libraryItem\":{\"id\":\"book_2\",\"media\":{\"metadata\":{\"title\":\"Children of "
	 "Dune\",\"authorName\":\"Frank Herbert\"},\"duration\":36000,\"numAudioFiles\":1}}}]}"},
	{"GET", "/api/libraries", 200,
	 "{\"libraries\":[{\"id\":\"lib_books\",\"name\":\"Books\",\"mediaType\":\"book\"},"
	 "{\"id\":\"lib_pods\",\"name\":\"Podcasts\",\"mediaType\":\"podcast\"}]}"},
	{"GET", "/api/items/book_1", 200,
	 "{\"id\":\"book_1\",\"media\":{\"metadata\":{\"title\":\"Dune\",\"authorName\":\"Frank Herbert\","
	 "\"narratorName\":\"Simon Vance\",\"seriesName\":\"Dune\",\"seriesSequence\":\"1\","
	 "\"description\":\"A desert planet.\",\"publisher\":\"Chilton\",\"publishedYear\":\"1965\","
	 "\"language\":\"en\",\"explicit\":false},\"duration\":72000,\"numAudioFiles\":2,"
	 "\"coverPath\":\"/metadata/items/book_1/cover.jpg\","
	 "\"audioFiles\":[{\"ino\":\"7421\",\"metadata\":{\"filename\":\"01 - Dune.mp3\",\"ext\":\".mp3\"},"
	 "\"duration\":36000},{\"ino\":\"7422\",\"metadata\":{\"filename\":\"02 - Dune.mp3\",\"ext\":\".mp3\"},"
	 "\"duration\":36000}]},"
	 "\"mediaProgress\":{\"progress\":0.25,\"currentTime\":18000,\"isFinished\":false}}"},
	{"POST", "/api/items/book_1/play", 200,
	 "{\"id\":\"sess_9\",\"itemId\":\"book_1\",\"duration\":72000,\"currentTime\":18000,"
	 "\"mediaMetadata\":{\"title\":\"Dune\",\"authorName\":\"Frank Herbert\",\"narratorName\":\"Simon Vance\"},"
	 "\"audioTracks\":[{\"index\":1,\"duration\":36000,\"startOffset\":0,\"mimeType\":\"audio/mpeg\","
	 "\"contentUrl\":\"/s/item/book_1/01 - Dune.mp3\"},"
	 "{\"index\":2,\"duration\":36000,\"startOffset\":36000,\"mimeType\":\"audio/mpeg\","
	 "\"contentUrl\":\"/s/item/book_1/02 - Dune.mp3\"}],"
	 "\"chapters\":[{\"id\":1,\"title\":\"Chapter One\",\"start\":0,\"end\":36000},"
	 "{\"id\":2,\"title\":\"Chapter Two\",\"start\":36000,\"end\":72000}]}"},
	{"POST", "/api/session/sess_9/sync", 200, "{}"},
	{"POST", "/api/session/sess_9/close", 200, "{}"},
	{"GET", "/api/me/progress/book_1", 200,
	 "{\"duration\":72000,\"progress\":0.25,\"currentTime\":18000,\"isFinished\":false,"
	 "\"hideFromContinueListening\":false}"},
};

static int auth_fail; // when set, every call answers 401
static char last_request_url[ABS_URL_MAX];
static char last_request_method[8];
static char last_request_body[2048];
static int sync_calls, close_calls;

bool http_request(const char *url, const http_req_t *req, char **out, size_t *out_len, size_t limit, int timeout_secs,
				  int *status_out) {
	(void)limit;
	(void)timeout_secs;
	const char *method = req && req->method ? req->method : "GET";
	snprintf(last_request_url, sizeof(last_request_url), "%s", url ? url : "");
	snprintf(last_request_method, sizeof(last_request_method), "%s", method);
	snprintf(last_request_body, sizeof(last_request_body), "%s", req && req->body ? req->body : "");
	if (status_out) {
		*status_out = 0;
	}
	// The path is what follows the server's scheme and authority.
	const char *path = strstr(url ? url : "", "://");
	path = path ? strchr(path + 3, '/') : NULL;
	if (!path) {
		return false;
	}
	if (auth_fail || (strstr(path, "/api/") && strstr(req && req->extra_headers ? req->extra_headers : "",
													   "Bearer tok_secret_123") == NULL)) {
		if (status_out) {
			*status_out = 401;
		}
		*out = strdup("");
		if (out_len) {
			*out_len = 0;
		}
		return true;
	}
	if (strstr(path, "/sync")) {
		sync_calls++;
	}
	if (strstr(path, "/close")) {
		close_calls++;
	}
	for (size_t i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
		if (strcmp(routes[i].method, method) != 0) {
			continue;
		}
		if (strncmp(path, routes[i].path, strlen(routes[i].path)) != 0) {
			continue;
		}
		if (status_out) {
			*status_out = routes[i].status;
		}
		*out = strdup(routes[i].body);
		if (out_len) {
			*out_len = strlen(routes[i].body);
		}
		return true;
	}
	if (status_out) {
		*status_out = 404;
	}
	*out = strdup("{}");
	if (out_len) {
		*out_len = 2;
	}
	return true;
}

// The real one lives in http.c, which this suite deliberately does not link.
char *http_url_encode(const char *in, char *out, size_t out_size) {
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && n + 3 < out_size; p++) {
		if ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == '-' ||
			*p == '_' || *p == '.' || *p == '~') {
			out[n++] = (char)*p;
		} else {
			n += (size_t)snprintf(out + n, out_size - n, "%%%02X", *p);
		}
	}
	out[n] = '\0';
	return out;
}

const char *http_last_error(void) { return NULL; }
const char *http_last_final_url(void) { return ""; }
uint64_t http_last_content_range_total(void) { return 0; }

// Streams are served from a small table of byte buffers. http_stream_t has no
// user pointer, so the slot number rides in its fd field.
#define FAKE_SLOTS 8
typedef struct {
	unsigned char *data;
	size_t len;
	size_t pos;
} fake_slot_t;

static fake_slot_t fake[FAKE_SLOTS];
static int fake_used;

static int fake_open(const void *data, size_t len) {
	if (fake_used >= FAKE_SLOTS) {
		return -1;
	}
	int slot = fake_used++;
	fake[slot].data = malloc(len ? len : 1);
	memcpy(fake[slot].data, data, len);
	fake[slot].len = len;
	fake[slot].pos = 0;
	return slot;
}

static void fake_reset(void) {
	for (int i = 0; i < fake_used; i++) {
		free(fake[i].data);
	}
	memset(fake, 0, sizeof(fake));
	fake_used = 0;
}

static const unsigned char mp3_bytes[] = "ID3fake-mp3-payload-for-the-stream-test-0123456789";
static const unsigned char mp3b_bytes[] = "ID3second-file-payload-abcdefghijklmnopqrstuvwxyz";
static const unsigned char cover_bytes[] = {0xff, 0xd8, 0xff, 0xe0, 'c', 'o', 'v', 'e', 'r'};

bool http_stream_open_ex(http_stream_t *st, const char *url, int timeout_secs, const http_stream_options_t *options) {
	(void)timeout_secs;
	(void)options;
	memset(st, 0, sizeof(*st));
	int slot = -1;
	if (strstr(url, "/cover")) {
		slot = fake_open(cover_bytes, sizeof(cover_bytes));
		st->content_type[0] = '\0';
		snprintf(st->content_type, sizeof(st->content_type), "%s", "image/jpeg");
	} else if (strstr(url, "/file/7422/")) {
		slot = fake_open(mp3b_bytes, sizeof(mp3b_bytes) - 1);
	} else if (strstr(url, "/file/7421/")) {
		slot = fake_open(mp3_bytes, sizeof(mp3_bytes) - 1);
	} else if (strstr(url, "02%20-%20Dune.mp3") || strstr(url, "02 - Dune.mp3")) {
		slot = fake_open(mp3b_bytes, sizeof(mp3b_bytes) - 1);
	} else if (strstr(url, "/s/item/")) {
		slot = fake_open(mp3_bytes, sizeof(mp3_bytes) - 1);
	}
	if (slot < 0) {
		return false;
	}
	st->fd = 100 + slot;
	st->content_length64 = fake[slot].len;
	return true;
}

int http_stream_read(http_stream_t *st, void *buf, int len) {
	int slot = st->fd - 100;
	if (slot < 0 || slot >= fake_used || !fake[slot].data) {
		return -1;
	}
	size_t left = fake[slot].len - fake[slot].pos;
	size_t take = left < (size_t)len ? left : (size_t)len;
	if (take) {
		memcpy(buf, fake[slot].data + fake[slot].pos, take);
		fake[slot].pos += take;
	}
	return (int)take;
}

void http_stream_close(http_stream_t *st) { (void)st; }
void http_stream_wake(http_stream_t *st) { (void)st; }

/* ---- helpers ----------------------------------------------------------- */

static int rm_cb(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftwbuf) {
	(void)sb;
	(void)typeflag;
	(void)ftwbuf;
	return remove(fpath);
}

static void rm_rf(const char *path) {
	if (path && path[0]) {
		nftw(path, rm_cb, 32, FTW_DEPTH | FTW_PHYS);
	}
}

static void sleep_ms(int ms) {
	struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

static char *slurp(const char *path, size_t *len) {
	FILE *f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *buf = malloc((size_t)size + 1);
	if (!buf || fread(buf, 1, (size_t)size, f) != (size_t)size) {
		free(buf);
		fclose(f);
		return NULL;
	}
	buf[size] = '\0';
	fclose(f);
	if (len) {
		*len = (size_t)size;
	}
	return buf;
}

static bool file_exists(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

/* ---- tests ------------------------------------------------------------- */

static void test_server_url(void) {
	char out[ABS_SERVER_MAX], error[192];
	assert(abs_normalize_server("https://abs.example.com/", out, sizeof(out), error, sizeof(error)));
	assert(strcmp(out, "https://abs.example.com") == 0);
	assert(abs_normalize_server("http://192.168.1.10:13378", out, sizeof(out), error, sizeof(error)));
	assert(strcmp(out, "http://192.168.1.10:13378") == 0);
	// A pasted API URL is still the same server.
	assert(abs_normalize_server("https://abs.example.com/api/", out, sizeof(out), error, sizeof(error)));
	assert(strcmp(out, "https://abs.example.com") == 0);
	// A reverse-proxy prefix stays.
	assert(abs_normalize_server("https://example.com/abs/", out, sizeof(out), error, sizeof(error)));
	assert(strcmp(out, "https://example.com/abs") == 0);
	assert(!abs_normalize_server("abs.example.com", out, sizeof(out), error, sizeof(error)));
	assert(strcmp(error, "audiobookshelf_invalid_url") == 0);
	assert(!abs_normalize_server("ftp://abs.example.com", out, sizeof(out), error, sizeof(error)));
	assert(!abs_normalize_server("https://user@abs.example.com", out, sizeof(out), error, sizeof(error)));
	assert(!abs_normalize_server("https://abs.example.com:0", out, sizeof(out), error, sizeof(error)));
	assert(!abs_normalize_server("https://abs.example.com:99999", out, sizeof(out), error, sizeof(error)));
	assert(!abs_normalize_server("", out, sizeof(out), error, sizeof(error)));
	puts("server URL: ok");
}

static void test_login_and_credentials_file(const char *config_dir) {
	char credentials[700];
	snprintf(credentials, sizeof(credentials), "%s/audiobookshelf-credentials.json", config_dir);
	remove(credentials);

	abs_credentials_t credentials_in;
	memset(&credentials_in, 0, sizeof(credentials_in));
	snprintf(credentials_in.server, sizeof(credentials_in.server), "%s", "https://abs.example.com/");
	snprintf(credentials_in.username, sizeof(credentials_in.username), "%s", "listener");
	snprintf(credentials_in.password, sizeof(credentials_in.password), "%s", "hunter2-with-quotes\"");
	char error[192] = "";
	assert(abs_authenticate(&credentials_in, true, error, sizeof(error)));
	assert(abs_logged_in());
	assert(strcmp(last_request_method, "POST") == 0);
	assert(strstr(last_request_url, "https://abs.example.com/login"));
	assert(strstr(last_request_body, "\"username\":\"listener\""));
	assert(strstr(last_request_body, "hunter2-with-quotes\\\"")); // escaped, not raw

	abs_account_info_t info;
	abs_account_info(&info);
	assert(strcmp(info.user_id, "usr_1") == 0);
	assert(strcmp(info.username, "listener") == 0);
	assert(strcmp(info.library_id, "lib_books") == 0);
	assert(info.remembered);

	// Only the token is on the card, with 0600, and never the password.
	struct stat st;
	assert(stat(credentials, &st) == 0);
	assert((st.st_mode & 0777) == 0600);
	size_t len = 0;
	char *saved = slurp(credentials, &len);
	assert(saved && len > 0);
	assert(strstr(saved, "tok_secret_123"));
	assert(strstr(saved, "hunter2") == NULL);
	free(saved);

	// The token survives a restart: abs_init() reads the file back.
	abs_init();
	assert(abs_logged_in());
	abs_account_info(&info);
	assert(strcmp(info.server, "https://abs.example.com") == 0);
	assert(strcmp(info.user_id, "usr_1") == 0);

	// And a forget removes the file again.
	assert(abs_forget());
	assert(stat(credentials, &st) != 0);
	assert(!abs_logged_in());
	puts("login + credentials file: ok");
}

static void login(void) {
	abs_credentials_t credentials_in;
	memset(&credentials_in, 0, sizeof(credentials_in));
	snprintf(credentials_in.server, sizeof(credentials_in.server), "%s", "https://abs.example.com");
	snprintf(credentials_in.username, sizeof(credentials_in.username), "%s", "listener");
	snprintf(credentials_in.password, sizeof(credentials_in.password), "%s", "hunter2");
	char error[192] = "";
	assert(abs_authenticate(&credentials_in, false, error, sizeof(error)));
}

static void test_headers_isolation(void) {
	char header[ABS_TOKEN_MAX + 32];
	abs_headers_for_url("https://abs.example.com/api/libraries", header, sizeof(header));
	assert(strstr(header, "Authorization: Bearer tok_secret_123") != NULL);
	// Another host, another scheme, and a look-alike host get nothing.
	abs_headers_for_url("https://evil.test/api/libraries", header, sizeof(header));
	assert(header[0] == '\0');
	abs_headers_for_url("http://abs.example.com/api/libraries", header, sizeof(header));
	assert(header[0] == '\0');
	abs_headers_for_url("https://abs.example.com.evil.test/", header, sizeof(header));
	assert(header[0] == '\0');
	puts("header isolation: ok");
}

static void test_ping(void) {
	char error[192] = "";
	assert(abs_ping(error, sizeof(error)));
	auth_fail = 1;
	assert(!abs_ping(error, sizeof(error)));
	assert(strcmp(error, "audiobookshelf_auth_failed") == 0);
	auth_fail = 0;
	assert(strcmp(abs_last_error(), "audiobookshelf_auth_failed") == 0); // kept for the page
	puts("ping: ok");
}

static void test_browse(void) {
	abs_entry_t entries[ABS_PAGE_SIZE];
	char error[192] = "";
	bool more = true;

	// Libraries: the podcast library is not a book library and is left out.
	int n = abs_browse(ABS_BROWSE_LIBRARIES, NULL, NULL, 0, entries, ABS_PAGE_SIZE, &more, error, sizeof(error));
	assert(n == 1);
	assert(entries[0].kind == ABS_ITEM_LIBRARY);
	assert(strcmp(entries[0].id, "lib_books") == 0);
	assert(strcmp(entries[0].title, "Books") == 0);

	// Items: metadata, duration, resume progress and a second page.
	n = abs_browse(ABS_BROWSE_ITEMS, "lib_books", NULL, 0, entries, ABS_PAGE_SIZE, &more, error, sizeof(error));
	assert(n == 1);
	assert(entries[0].kind == ABS_ITEM_BOOK);
	assert(strcmp(entries[0].title, "Dune") == 0);
	assert(strcmp(entries[0].author, "Frank Herbert") == 0);
	assert(strcmp(entries[0].narrator, "Simon Vance") == 0);
	assert(strcmp(entries[0].series, "Dune") == 0);
	assert(entries[0].duration == 72000);
	assert(entries[0].num_files == 2);
	assert(entries[0].has_cover);
	assert(entries[0].current_time == 18000);
	assert(entries[0].progress > 0.24 && entries[0].progress < 0.26);
	assert(more); // 120 of them behind a page of 50

	// Continue listening.
	n = abs_browse(ABS_BROWSE_CONTINUE, NULL, NULL, 0, entries, ABS_PAGE_SIZE, &more, error, sizeof(error));
	assert(n == 1 && strcmp(entries[0].id, "book_1") == 0);

	// Search reads book[].libraryItem.
	n = abs_browse(ABS_BROWSE_SEARCH, "lib_books", "dune", 0, entries, ABS_PAGE_SIZE, &more, error, sizeof(error));
	assert(n == 1);
	assert(strcmp(entries[0].id, "book_2") == 0);
	assert(strcmp(entries[0].title, "Children of Dune") == 0);

	// A missing id is refused without a request.
	char before[ABS_URL_MAX];
	snprintf(before, sizeof(before), "%s", last_request_url);
	assert(abs_browse(ABS_BROWSE_ITEMS, "", NULL, 0, entries, ABS_PAGE_SIZE, &more, error, sizeof(error)) < 0);
	assert(strcmp(error, "audiobookshelf_invalid_id") == 0);
	assert(strcmp(before, last_request_url) == 0);
	puts("browse: ok");
}

static void test_book_and_files(void) {
	abs_book_t book;
	char error[192] = "";
	assert(abs_get_book("book_1", &book, error, sizeof(error)));
	assert(strcmp(book.title, "Dune") == 0);
	assert(strcmp(book.author, "Frank Herbert") == 0);
	assert(strcmp(book.narrator, "Simon Vance") == 0);
	assert(strcmp(book.description, "A desert planet.") == 0);
	assert(strcmp(book.publisher, "Chilton") == 0);
	assert(strcmp(book.published_year, "1965") == 0);
	assert(book.duration == 72000);
	assert(book.current_time == 18000);
	assert(book.has_cover);

	abs_file_t files[8];
	int n = abs_get_files("book_1", files, 8, error, sizeof(error));
	assert(n == 2);
	assert(strcmp(files[0].ino, "7421") == 0); // a Numeric ino is read as digits
	assert(strcmp(files[0].filename, "01 - Dune.mp3") == 0);
	assert(strcmp(files[0].ext, "mp3") == 0);
	assert(files[0].duration == 36000);

	// URLs carry the token, and the content path is percent-encoded.
	char url[ABS_URL_MAX];
	assert(abs_file_download_url("book_1", "7421", url, sizeof(url), error, sizeof(error)));
	assert(strstr(url, "/api/items/book_1/file/7421/download?token=tok_secret_123"));
	assert(abs_cover_url("book_1", url, sizeof(url)));
	assert(strstr(url, "/api/items/book_1/cover?token=tok_secret_123"));

	abs_progress_t progress;
	assert(abs_get_progress("book_1", &progress, error, sizeof(error)));
	assert(progress.current_time == 18000);
	assert(progress.duration == 72000);
	puts("book + files: ok");
}

static void test_session_and_sync(void) {
	abs_session_t session;
	char error[192] = "";
	assert(abs_open_session("book_1", &session, error, sizeof(error)));
	assert(strcmp(session.session_id, "sess_9") == 0);
	assert(strcmp(session.item_id, "book_1") == 0);
	assert(session.track_count == 2);
	assert(session.chapter_count == 2);
	assert(strcmp(session.chapters[1].title, "Chapter Two") == 0);
	assert(session.current_time == 18000);
	assert(strcmp(session.book.title, "Dune") == 0);
	assert(strcmp(session.book.narrator, "Simon Vance") == 0);
	assert(strcmp(session.tracks[0].ext, "mp3") == 0);
	assert(session.tracks[1].start_offset == 36000);
	assert(!abs_track_is_hls(&session.tracks[0]));
	assert(abs_ext_streamable(session.tracks[0].ext));

	char url[ABS_URL_MAX];
	assert(abs_track_stream_url(&session.tracks[0], url, sizeof(url), error, sizeof(error)));
	assert(strstr(url, "https://abs.example.com/s/item/book_1/01%20-%20Dune.mp3"));
	assert(strstr(url, "?token=tok_secret_123"));

	// An HLS manifest is not decodable here and says so.
	abs_track_t hls;
	memset(&hls, 0, sizeof(hls));
	snprintf(hls.content_url, sizeof(hls.content_url), "/hls/item/book_1/out.m3u8");
	snprintf(hls.mime, sizeof(hls.mime), "application/vnd.apple.mpegurl");
	assert(abs_track_is_hls(&hls));
	assert(!abs_track_stream_url(&hls, url, sizeof(url), error, sizeof(error)));
	assert(strcmp(error, "audiobookshelf_hls_unsupported") == 0);

	// Sync reports the position and the listening time as numbers.
	sync_calls = 0;
	assert(abs_sync_session("sess_9", 1812.5, 30.25, 72000, error, sizeof(error)));
	assert(sync_calls == 1);
	assert(strstr(last_request_url, "/api/session/sess_9/sync"));
	assert(strstr(last_request_body, "\"currentTime\":1812.500"));
	assert(strstr(last_request_body, "\"timeListened\":30.250"));
	assert(strstr(last_request_body, "\"duration\":72000.000"));
	assert(strstr(last_request_url, "/api/session/") && strstr(last_request_url, "/sync"));

	close_calls = 0;
	assert(abs_close_session("sess_9", 1900, 42.5, 72000, error, sizeof(error)));
	assert(close_calls == 1);
	assert(strstr(last_request_body, "\"currentTime\":1900.000"));
	puts("session + sync: ok");
}

static void test_download(void) {
	abs_book_t book;
	char error[192] = "";
	assert(abs_get_book("book_1", &book, error, sizeof(error)));
	assert(!absdl_present(&book));

	char folder[768];
	assert(absdl_folder(&book, folder, sizeof(folder)));
	assert(strstr(folder, "Music/Audiobookshelf/Frank Herbert/Dune") != NULL);

	fake_reset();
	assert(absdl_start(&book));
	assert(absdl_busy());
	// The worker finishes on its own; a bounded wait keeps a hang a failure.
	for (int i = 0; i < 200; i++) {
		absdl_progress_t progress;
		absdl_progress(&progress);
		if (progress.state != ABSDL_RUNNING) {
			break;
		}
		sleep_ms(20);
	}
	absdl_progress_t progress;
	absdl_progress(&progress);
	assert(progress.state == ABSDL_DONE);
	assert(progress.completed == 2);
	assert(progress.failed == 0);
	absdl_acknowledge();
	assert(!absdl_busy());

	// Ordinary files, in the book's folder, with the original names.
	char path[900];
	snprintf(path, sizeof(path), "%s/01 - Dune.mp3", folder);
	assert(file_exists(path));
	size_t len = 0;
	char *bytes = slurp(path, &len);
	assert(bytes && len == sizeof(mp3_bytes) - 1);
	assert(memcmp(bytes, mp3_bytes, len) == 0);
	free(bytes);
	snprintf(path, sizeof(path), "%s/02 - Dune.mp3", folder);
	assert(file_exists(path));
	// The sidecar carries what the tags would, and the sleeve was written once
	// as a JPEG because that is what the bytes are.
	snprintf(path, sizeof(path), "%s/01 - Dune.mp3.tags", folder);
	char *tags = slurp(path, NULL);
	assert(tags && strstr(tags, "title=Dune") && strstr(tags, "artist=Frank Herbert"));
	free(tags);
	snprintf(path, sizeof(path), "%s/cover.jpg", folder);
	assert(file_exists(path));
	snprintf(path, sizeof(path), "%s/.audiobookshelf-book", folder);
	assert(file_exists(path));
	// Nothing half-written is left behind.
	snprintf(path, sizeof(path), "%s/.cover.part", folder);
	assert(!file_exists(path));

	assert(absdl_present(&book));
	assert(absdl_owns(folder));

	absdl_entry_t entries[8];
	int n = absdl_history(entries, 8);
	assert(n == 1);
	assert(strcmp(entries[0].title, "Dune") == 0);
	assert(strcmp(entries[0].author, "Frank Herbert") == 0);
	assert(entries[0].files == 2);

	// Deleting takes the folder and nothing else with it.
	assert(absdl_delete(folder));
	assert(!file_exists(folder));
	assert(absdl_history(entries, 8) == 0);
	puts("download: ok");
}

static void test_stream(void) {
	abs_session_t session;
	char error[192] = "";
	assert(abs_open_session("book_1", &session, error, sizeof(error)));

	static char paths[ABS_MAX_TRACKS][96];
	const char *pointers[ABS_MAX_TRACKS];
	int queued = 0, selected = 0;
	char e2[192] = "";
	assert(absstream_queue(&session, 0, paths, pointers, &queued, &selected, e2, sizeof(e2)));
	assert(queued == 2);
	assert(selected == 0);
	assert(absstream_owns(paths[0]));
	assert(strncmp(paths[0], "audiobookshelf://", 16) == 0);
	assert(strcmp(pointers[1], paths[1]) == 0);

	// The queue remembers the session the GUI syncs against.
	abs_session_t held;
	absstream_session(&held);
	assert(strcmp(held.session_id, "sess_9") == 0);

	// The book position of the second file, 5 s in, is 36005 s into the book.
	double position = 0;
	assert(absstream_book_position(paths[1], 5.0, &position));
	assert(position > 36004.9 && position < 36005.1);
	assert(!absstream_book_position("audiobookshelf://1/99.mp3", 0, &position));

	// Prepare, acquire and read: the bytes come out of the RAM ring.
	fake_reset();
	assert(absstream_prepare(paths[0], 96));
	streambridge_t *bridge = absstream_acquire(paths[0], NULL, NULL);
	assert(bridge);
	assert(streambridge_prime(bridge));
	// Let the producer fill the ring.
	unsigned char head[16];
	size_t got = 0;
	for (int i = 0; i < 200 && got < sizeof(head); i++) {
		size_t n = streambridge_read(bridge, head + got, sizeof(head) - got);
		got += n;
		if (n == 0) {
			sleep_ms(10);
		}
	}
	assert(got == sizeof(head));
	assert(memcmp(head, mp3_bytes, sizeof(head)) == 0);
	absstream_release(bridge);
	absstream_cancel();

	// A path from another service cancels ours rather than starting a fetch.
	assert(absstream_prepare("/music/a.mp3", 96));
	assert(!absstream_network_wanted());
	puts("stream: ok");
}

/* ---- every key the pages ask for, in every language -------------------- */

static int check_language_dir(const char *dir) {
	// The keys audiobookshelfpage.c and audiobookshelfdl.c pass to tr().
	static const char *const keys[] = {
		"audiobookshelf", "audiobookshelf_continue", "audiobookshelf_continue_tile", "audiobookshelf_libraries",
		"audiobookshelf_search",
		"audiobookshelf_saved", "audiobookshelf_server_settings", "audiobookshelf_server_url",
		"audiobookshelf_username", "audiobookshelf_remember", "audiobookshelf_allow_self_signed",
		"audiobookshelf_allow_self_signed_note", "audiobookshelf_connect_save", "audiobookshelf_test_connection",
		"audiobookshelf_forget_server", "audiobookshelf_forget_note", "audiobookshelf_settings_note",
		"audiobookshelf_settings_busy", "audiobookshelf_previous_page", "audiobookshelf_next_page",
		"audiobookshelf_empty", "audiobookshelf_not_set", "audiobookshelf_connected", "audiobookshelf_forgotten",
		"audiobookshelf_not_configured", "audiobookshelf_invalid_url", "audiobookshelf_invalid_credentials",
		"audiobookshelf_invalid_id", "audiobookshelf_auth_failed", "audiobookshelf_cannot_save_credentials",
		"audiobookshelf_connection_failed", "audiobookshelf_invalid_response",
		"audiobookshelf_response_too_large", "audiobookshelf_out_of_memory", "audiobookshelf_stream_refused",
		"audiobookshelf_stream_failed", "audiobookshelf_codec_unsupported", "audiobookshelf_hls_unsupported",
		"audiobookshelf_play", "audiobookshelf_resume", "audiobookshelf_narrator", "audiobookshelf_on_card",
		"audiobookshelf_download_book", "audiobookshelf_downloads_empty", "audiobookshelf_no_card",
		"audiobookshelf_downloading", "audiobookshelf_download_already_running",
		"audiobookshelf_download_cannot_start", "audiobookshelf_download_write_failed",
		"audiobookshelf_download_cancelled", "audiobookshelf_download_delete",
		"audiobookshelf_download_delete_note", "audiobookshelf_download_deleted",
		"audiobookshelf_download_delete_failed", "addon_audiobookshelf_note",
	};
	DIR *d = opendir(dir);
	if (!d) {
		printf("language keys: skipped (%s is not a directory)\n", dir);
		return 0;
	}
	int files = 0;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		const char *dot = strrchr(de->d_name, '.');
		if (!dot || strcmp(dot, ".ini") != 0) {
			continue;
		}
		char path[1024];
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		char *text = slurp(path, NULL);
		assert(text);
		for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
			char needle[128];
			snprintf(needle, sizeof(needle), "\n%s = ", keys[i]);
			if (!strstr(text, needle)) {
				printf("%s is missing %s\n", de->d_name, keys[i]);
				assert(0);
			}
			// A key with an empty value shows nothing on the device.
			const char *at = strstr(text, needle);
			const char *value = at + strlen(needle);
			assert(*value != '\n' && *value != '\r' && *value != '\0');
		}
		free(text);
		files++;
	}
	closedir(d);
	assert(files >= 12);
	printf("language keys: ok (%d files)\n", files);
	return 0;
}

int main(int argc, char **argv) {
	char tmproot[] = "/tmp/abs-test-XXXXXX";
	assert(mkdtemp(tmproot));
	snprintf(card, sizeof(card), "%s", tmproot);
	char config_dir[600], config_file[700];
	snprintf(config_dir, sizeof(config_dir), "%s/data", tmproot);
	mkdir(config_dir, 0700);
	snprintf(config_file, sizeof(config_file), "%s/sonix.ini", config_dir);
	// Returns false for a settings file that does not exist yet, which is the
	// normal first-run case; the path is set either way.
	FILE *empty = fopen(config_file, "w");
	assert(empty);
	fclose(empty);
	assert(config_init(config_file));

	abs_init();
	test_server_url();
	test_login_and_credentials_file(config_dir);
	login();
	test_headers_isolation();
	test_ping();
	test_browse();
	test_book_and_files();
	test_session_and_sync();
	test_download();
	test_stream();

	fake_reset();
	rm_rf(tmproot);
	if (argc > 1) {
		check_language_dir(argv[1]);
	}
	puts("all audiobookshelf tests passed");
	return 0;
}
