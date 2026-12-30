#include "audiobookshelfdl.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/device/usb.h"
#include "src/system/net/http.h"

#define CHUNK 32768
// The card is FAT/exFAT. A file name is capped like podcastdl.c caps one, and
// the whole path stays inside what the browser and the player already accept
// (511 bytes), so a downloaded file opens like any other.
#define NAME_MAX_BYTES 150
#define PATH_MAX_BYTES 511
#define BOOK_MARKER ".audiobookshelf-book"

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static absdl_state_t state = ABSDL_IDLE;
static absdl_progress_t progress;
static volatile bool cancel_asked;
static http_stream_t *active_stream; // guarded by `lock`; NULL outside the body loop

typedef struct {
	abs_book_t book;
} job_t;

static void reason(char *out, size_t size, const char *text) {
	if (out && size) {
		snprintf(out, size, "%s", text);
	}
}

const char *absdl_root(void) {
	static char root[512];
	const char *sd = storage_sd_root();
	if (!sd || !sd[0]) {
		root[0] = '\0';
	} else if (snprintf(root, sizeof(root), "%s/Music/Audiobookshelf", sd) >= (int)sizeof(root)) {
		root[0] = '\0'; // a card path with no room left for the folder
	}
	return root;
}

bool absdl_owns(const char *path) {
	const char *base = absdl_root();
	size_t n = strlen(base);
	return n > 0 && path && strncmp(path, base, n) == 0 && (path[n] == '/' || path[n] == '\0');
}

void absdl_safe_name(const char *title, const char *fallback, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	size_t cap = size - 1 < NAME_MAX_BYTES ? size - 1 : NAME_MAX_BYTES;
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)(title ? title : ""); *p && n < cap; p++) {
		unsigned char c = *p;
		if (c < 0x20 || strchr("/\\*?\"<>|", c)) {
			continue;
		}
		// "Part 1: The start" becomes "Part 1 - The start".
		if (c == ':') {
			if (p[1] == ' ' && n + 2 <= cap) {
				out[n++] = ' ';
			}
			c = '-';
		}
		out[n++] = (char)c;
	}
	// A cut inside a multi-byte character leaves its lead bytes behind.
	if (n == cap) {
		while (n > 0 && ((unsigned char)out[n - 1] & 0xC0) == 0x80) {
			n--;
		}
		if (n > 0 && ((unsigned char)out[n - 1] & 0x80)) {
			n--;
		}
	}
	out[n] = '\0';
	// FAT drops trailing dots and spaces by itself, which would make the name
	// on the card differ from the one asked for.
	while (n > 0 && (out[n - 1] == ' ' || out[n - 1] == '.')) {
		out[--n] = '\0';
	}
	size_t lead = 0;
	while (out[lead] == ' ' || out[lead] == '.') {
		lead++;
	}
	if (lead) {
		memmove(out, out + lead, n - lead + 1);
	}
	if (!out[0]) {
		snprintf(out, size, "%s", fallback ? fallback : "Audiobookshelf");
	}
}

bool absdl_folder(const abs_book_t *book, char *out, size_t size) {
	if (!book || !out || size == 0) {
		return false;
	}
	const char *base = absdl_root();
	if (!base[0]) {
		return false;
	}
	char author[128], title[200];
	absdl_safe_name(book->author, "Unknown author", author, sizeof(author));
	absdl_safe_name(book->title, "Unknown title", title, sizeof(title));
	int n = snprintf(out, size, "%s/%s/%s", base, author, title);
	return n > 0 && n <= PATH_MAX_BYTES && n < (int)size;
}

// Whether the card is still the one the job started on, mounted and writable.
// Checked between reads so an ejected card or a USB export stops the download
// instead of writing into a path that no longer means anything.
static bool card_ok(const char *card) {
	return storage_card_attached() && storage_sd_writable() && !usb_storage_active() && storage_sd_root() &&
		   card[0] && strcmp(storage_sd_root(), card) == 0;
}

static bool folder_ready(const char *folder) {
	struct stat st;
	if (mkdir(folder, 0755) == 0) {
		return true;
	}
	return stat(folder, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool marker_matches(const char *folder, const char *identity) {
	char marker[800], saved[ABS_ID_MAX + 2];
	snprintf(marker, sizeof(marker), "%s/%s", folder, BOOK_MARKER);
	FILE *f = fopen(marker, "r");
	if (!f) {
		return false; // not a folder this module made for this book
	}
	bool read = fgets(saved, sizeof(saved), f) != NULL;
	fclose(f);
	if (!read) {
		return false;
	}
	saved[strcspn(saved, "\r\n")] = '\0';
	return strcmp(saved, identity) == 0;
}

static bool write_marker(const char *folder, const char *identity) {
	char marker[800], tmp[832];
	snprintf(marker, sizeof(marker), "%s/%s", folder, BOOK_MARKER);
	snprintf(tmp, sizeof(tmp), "%s.part", marker);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return false;
	}
	bool ok = fprintf(f, "%s\n", identity) > 0;
	if (fclose(f) != 0) {
		ok = false;
	}
	if (!ok || rename(tmp, marker) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

// Makes (or finds) the book folder for `book` and returns it in `out`. False
// when the card went away or nothing could be made: there is nowhere to save
// the download then.
//
// `<root>/<author>/<title>`. A folder that already exists is used only when
// its marker names this same book; otherwise the next numbered name is tried,
// so two books never mix and a folder somebody made by hand is not written
// into.
static bool book_folder(const abs_book_t *book, const char *card, char *out, size_t size) {
	const char *base = absdl_root();
	if (!base[0] || !card_ok(card)) {
		return false;
	}
	// `<card>/Music` is where every service's downloads live. It may already
	// be there for the library's own reasons; making it is only about the
	// first download on a fresh card.
	char music[560];
	if (snprintf(music, sizeof(music), "%.500s/Music", storage_sd_root()) >= (int)sizeof(music) ||
		!folder_ready(music) || !folder_ready(base)) {
		return false;
	}
	char author[128], title[200];
	absdl_safe_name(book->author, "Unknown author", author, sizeof(author));
	absdl_safe_name(book->title, "Unknown title", title, sizeof(title));
	if (snprintf(out, size, "%s/%s", base, author) >= (int)size || !folder_ready(out)) {
		return false;
	}
	size_t author_len = strlen(out);
	for (int n = 1; n <= 20; n++) {
		int written = n == 1 ? snprintf(out + author_len, size - author_len, "/%s", title)
							 : snprintf(out + author_len, size - author_len, "/%s (%d)", title, n);
		if (written < 0 || written >= (int)(size - author_len)) {
			return false;
		}
		struct stat st;
		if (mkdir(out, 0755) == 0) {
			return write_marker(out, book->id);
		}
		if (stat(out, &st) != 0 || !S_ISDIR(st.st_mode)) {
			return false; // a file is in the way: not ours to move
		}
		if (marker_matches(out, book->id)) {
			return true;
		}
	}
	return false;
}

// The book's artwork, once per folder: cover.jpg or cover.png by what the
// bytes are, which is what the player and the thumbnails look for. Bounded and
// written atomically; an HTML error page must never be left as a sleeve. A
// missing cover is not a failed download.
static void fetch_cover(const char *folder, const abs_book_t *book, const char *root) {
	char jpg[800], png[800], part[816];
	snprintf(jpg, sizeof(jpg), "%s/cover.jpg", folder);
	snprintf(png, sizeof(png), "%s/cover.png", folder);
	struct stat st;
	if ((stat(jpg, &st) == 0 && st.st_size > 0) || (stat(png, &st) == 0 && st.st_size > 0)) {
		return;
	}
	char url[ABS_URL_MAX];
	if (!abs_cover_url(book->id, url, sizeof(url))) {
		return;
	}
	snprintf(part, sizeof(part), "%s/.cover.part", folder);
	http_stream_t *stream = calloc(1, sizeof(*stream));
	if (!stream) {
		memset(url, 0, sizeof(url));
		return;
	}
	http_stream_options_t opts = {.no_icy = true, .no_https_downgrade = true};
	bool opened = http_stream_open_ex(stream, url, 30, &opts);
	memset(url, 0, sizeof(url)); // the URL carries a token; it is not kept
	FILE *f = opened ? fopen(part, "wb") : NULL;
	unsigned char buf[8192], head[8] = {0};
	size_t head_len = 0;
	uint64_t done = 0;
	bool ok = f != NULL;
	while (ok) {
		if (!card_ok(root)) {
			ok = false;
			break;
		}
		int n = http_stream_read(stream, buf, sizeof(buf));
		if (n < 0) {
			ok = false;
			break;
		}
		if (!n) {
			break;
		}
		if (done + (uint64_t)n > 4u * 1024 * 1024) {
			ok = false; // a cover is a picture, not an album of them
			break;
		}
		if (head_len < sizeof(head)) {
			size_t take = (size_t)n < sizeof(head) - head_len ? (size_t)n : sizeof(head) - head_len;
			memcpy(head + head_len, buf, take);
			head_len += take;
		}
		if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
			ok = false;
			break;
		}
		done += (unsigned)n;
	}
	if (f && fclose(f) != 0) {
		ok = false;
	}
	if (!done || (stream->content_length64 && done != stream->content_length64)) {
		ok = false;
	}
	if (opened) {
		http_stream_close(stream);
	}
	free(stream);
	bool is_jpg = head_len >= 3 && head[0] == 0xff && head[1] == 0xd8 && head[2] == 0xff;
	bool is_png = head_len >= 8 && !memcmp(head, "\x89PNG\r\n\x1a\n", 8);
	if (!is_jpg && !is_png) {
		ok = false;
	}
	if (ok && rename(part, is_jpg ? jpg : png) != 0) {
		ok = false;
	}
	if (!ok) {
		remove(part);
	}
}

static void tag_value(FILE *f, const char *key, const char *value) {
	fprintf(f, "%s=", key);
	for (const char *p = value; *p; ++p) {
		fputc(*p == '\n' || *p == '\r' ? ' ' : *p, f);
	}
	fputc('\n', f);
}

// One file: headers, body, rename, sidecar. Runs on the download thread only.
static bool download_file(const abs_book_t *book, const abs_file_t *file, const char *folder, const char *root) {
	if (!file->ino[0] || !file->filename[0]) {
		reason(progress.error, sizeof(progress.error), "audiobookshelf_invalid_id");
		return false;
	}
	if (!card_ok(root)) {
		reason(progress.error, sizeof(progress.error), "audiobookshelf_no_card");
		return false;
	}
	char safe[200];
	absdl_safe_name(file->filename, "track", safe, sizeof(safe));
	char path[768], part[800], tags[792], tagpart[816];
	int written = snprintf(path, sizeof(path), "%s/%s", folder, safe);
	if (written < 0 || written >= (int)sizeof(path) || written > PATH_MAX_BYTES) {
		reason(progress.error, sizeof(progress.error), "audiobookshelf_invalid_response");
		return false;
	}
	struct stat existing;
	if (stat(path, &existing) == 0 && existing.st_size > 0) {
		// Already there. A re-download must not replace a finished file with
		// one that fails halfway, and the book loop counts it as done.
		return true;
	}
	snprintf(part, sizeof(part), "%s.part", path);
	snprintf(tags, sizeof(tags), "%s.tags", path);
	snprintf(tagpart, sizeof(tagpart), "%s.part", tags);
	remove(part); // a leftover from a run that was cut short
	remove(tagpart);

	char url[ABS_URL_MAX], error[192] = "";
	if (!abs_file_download_url(book->id, file->ino, url, sizeof(url), error, sizeof(error))) {
		reason(progress.error, sizeof(progress.error), error[0] ? error : "audiobookshelf_stream_failed");
		return false;
	}
	http_stream_t *stream = calloc(1, sizeof(*stream));
	if (!stream) {
		reason(progress.error, sizeof(progress.error), "audiobookshelf_out_of_memory");
		memset(url, 0, sizeof(url));
		return false;
	}
	http_stream_options_t opts = {.no_icy = true, .no_https_downgrade = true};
	bool opened = http_stream_open_ex(stream, url, 30, &opts);
	memset(url, 0, sizeof(url)); // never keep the token-bearing URL around
	bool ok = opened;
	if (!ok) {
		reason(progress.error, sizeof(progress.error), "audiobookshelf_stream_refused");
	}
	pthread_mutex_lock(&lock);
	progress.bytes_total = opened ? stream->content_length64 : 0;
	progress.bytes_done = 0;
	active_stream = stream;
	pthread_mutex_unlock(&lock);
	FILE *f = ok ? fopen(part, "wb") : NULL;
	uint64_t done = 0;
	char *buf = f ? malloc(CHUNK) : NULL;
	if (ok && (!f || !buf)) {
		ok = false;
		reason(progress.error, sizeof(progress.error), "audiobookshelf_download_write_failed");
	}
	while (ok) {
		if (cancel_asked) {
			ok = false;
			reason(progress.error, sizeof(progress.error), "audiobookshelf_download_cancelled");
			break;
		}
		if (!card_ok(root)) {
			ok = false;
			reason(progress.error, sizeof(progress.error), "audiobookshelf_no_card");
			break;
		}
		int n = http_stream_read(stream, buf, CHUNK);
		if (n < 0) {
			ok = false;
			reason(progress.error, sizeof(progress.error), "audiobookshelf_stream_failed");
			break;
		}
		if (!n) {
			break;
		}
		if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
			ok = false;
			reason(progress.error, sizeof(progress.error), "audiobookshelf_download_write_failed");
			break;
		}
		done += (uint64_t)n;
		pthread_mutex_lock(&lock);
		progress.bytes_done = done;
		pthread_mutex_unlock(&lock);
	}
	free(buf);
	if (f && fclose(f) != 0) {
		ok = false;
	}
	if (!done) {
		ok = false;
	} else if (stream->content_length64 && done != stream->content_length64) {
		ok = false;
		reason(progress.error, sizeof(progress.error), "audiobookshelf_stream_failed");
	}
	pthread_mutex_lock(&lock);
	active_stream = NULL;
	pthread_mutex_unlock(&lock);
	if (opened) {
		http_stream_close(stream);
	}
	free(stream);
	if (!ok) {
		remove(part);
		remove(tagpart);
		return false;
	}
	// The sidecar wins over the file's own tags (metadata.c reads it after
	// them), which is what makes a downloaded file with no tags at all read
	// correctly in the player, the browser and the details page.
	f = fopen(tagpart, "w");
	if (!f) {
		remove(part);
		reason(progress.error, sizeof(progress.error), "audiobookshelf_download_write_failed");
		return false;
	}
	tag_value(f, "title", book->title);
	tag_value(f, "artist", book->author);
	tag_value(f, "album", book->title);
	fprintf(f, "duration=%d\n", file->duration > 0 && file->duration < 2147483647.0 ? (int)file->duration : 0);
	fprintf(f, "audiobookshelf_id=%s\n", book->id);
	bool tags_ok = fclose(f) == 0;
	if (!tags_ok || rename(tagpart, tags) != 0 || rename(part, path) != 0) {
		remove(part);
		remove(tagpart);
		remove(tags);
		reason(progress.error, sizeof(progress.error), "audiobookshelf_download_write_failed");
		return false;
	}
	return true;
}

static void *worker(void *arg) {
	job_t *job = arg;
	thread_be_low_priority("abs save");
	char root[512];
	snprintf(root, sizeof(root), "%s", storage_sd_root() ? storage_sd_root() : "");
	int completed = 0, failed = 0;
	abs_file_t files[ABS_MAX_TRACKS];
	char error[192] = "";
	int count = abs_get_files(job->book.id, files, ABS_MAX_TRACKS, error, sizeof(error));
	if (count <= 0) {
		reason(progress.error, sizeof(progress.error), error[0] ? error : "audiobookshelf_invalid_response");
		failed = 1;
		pthread_mutex_lock(&lock);
		progress.total_files = 0;
		pthread_mutex_unlock(&lock);
	} else {
		pthread_mutex_lock(&lock);
		progress.total_files = count;
		pthread_mutex_unlock(&lock);
		char folder[768];
		if (!book_folder(&job->book, root, folder, sizeof(folder))) {
			reason(progress.error, sizeof(progress.error), "audiobookshelf_no_card");
			failed = count;
		} else {
			fetch_cover(folder, &job->book, root); // once per folder, and never fatal
			for (int i = 0; i < count && !cancel_asked; i++) {
				pthread_mutex_lock(&lock);
				snprintf(progress.title, sizeof(progress.title), "%s", files[i].filename);
				progress.bytes_done = progress.bytes_total = 0;
				progress.completed = completed;
				progress.failed = failed;
				pthread_mutex_unlock(&lock);
				if (download_file(&job->book, &files[i], folder, root)) {
					completed++;
				} else {
					failed++;
				}
				pthread_mutex_lock(&lock);
				progress.completed = completed;
				progress.failed = failed;
				pthread_mutex_unlock(&lock);
			}
		}
	}
	// The last file's reason is what the toast says. A job that ended well
	// still counts a file that failed earlier, so the reason may come from a
	// file other than the one now in progress and is never cleared between
	// them.
	absdl_state_t final = cancel_asked ? ABSDL_CANCELLED : failed ? ABSDL_FAILED : ABSDL_DONE;
	pthread_mutex_lock(&lock);
	state = final;
	progress.state = final;
	progress.running = false;
	progress.bytes_done = progress.bytes_total = 0;
	pthread_mutex_unlock(&lock);
	fprintf(stderr, "absdl: %d saved, %d failed%s\n", completed, failed, cancel_asked ? ", cancelled" : "");
	free(job);
	return NULL;
}

bool absdl_start(const abs_book_t *book) {
	if (!book || !book->id[0] || !abs_logged_in()) {
		return false;
	}
	if (!storage_card_attached() || !storage_sd_writable() || usb_storage_active() || !absdl_root()[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool busy = state == ABSDL_RUNNING;
	pthread_mutex_unlock(&lock);
	if (busy) {
		return false;
	}
	job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return false;
	}
	job->book = *book;
	pthread_mutex_lock(&lock);
	if (state == ABSDL_RUNNING) {
		pthread_mutex_unlock(&lock);
		free(job);
		return false;
	}
	state = ABSDL_RUNNING;
	memset(&progress, 0, sizeof(progress));
	progress.state = ABSDL_RUNNING;
	progress.running = true;
	snprintf(progress.title, sizeof(progress.title), "%s", book->title);
	cancel_asked = false;
	pthread_mutex_unlock(&lock);
	pthread_t thread;
	pthread_attr_t attr;
	pthread_attr_init(&attr);
	pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&attr, 256 * 1024);
	int rc = pthread_create(&thread, &attr, worker, job);
	pthread_attr_destroy(&attr);
	if (rc) {
		free(job);
		pthread_mutex_lock(&lock);
		state = ABSDL_IDLE;
		progress.state = ABSDL_IDLE;
		progress.running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	return true;
}

void absdl_cancel(void) {
	cancel_asked = true;
	// A read blocked on a stalled socket returns only at the receive timeout
	// unless the socket is shut under it, as podcastdl_cancel() does.
	pthread_mutex_lock(&lock);
	if (active_stream) {
		http_stream_wake(active_stream);
	}
	pthread_mutex_unlock(&lock);
}

void absdl_progress(absdl_progress_t *out) {
	if (!out) {
		return;
	}
	pthread_mutex_lock(&lock);
	*out = progress;
	pthread_mutex_unlock(&lock);
}

bool absdl_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = state == ABSDL_RUNNING;
	pthread_mutex_unlock(&lock);
	return busy;
}

void absdl_acknowledge(void) {
	pthread_mutex_lock(&lock);
	if (state != ABSDL_RUNNING) {
		state = ABSDL_IDLE;
		progress.state = ABSDL_IDLE;
	}
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// what is on the card
// ---------------------------------------------------------------------------

static int compare_entries(const void *a, const void *b) {
	const absdl_entry_t *x = a, *y = b;
	return x->modified < y->modified ? 1 : x->modified > y->modified ? -1 : strcmp(x->folder, y->folder);
}

static bool is_audio(const char *name) {
	const char *ext = strrchr(name, '.');
	if (!ext) {
		return false;
	}
	return !strcasecmp(ext, ".mp3") || !strcasecmp(ext, ".flac") || !strcasecmp(ext, ".opus") || !strcasecmp(ext, ".m4b") ||
		   !strcasecmp(ext, ".m4a") || !strcasecmp(ext, ".ogg") || !strcasecmp(ext, ".wav") || !strcasecmp(ext, ".dsf") ||
		   !strcasecmp(ext, ".dff");
}

// Walks <root>/<author>/<title>. Only two levels are read, which is the layout
// this module writes; a deeper tree is somebody else's.
static void scan(const char *dir, int depth, absdl_entry_t *entries, int max, int *count) {
	DIR *d = opendir(dir);
	if (!d) {
		return;
	}
	struct dirent *de;
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.') {
			continue;
		}
		char full[768];
		if (snprintf(full, sizeof(full), "%s/%s", dir, de->d_name) >= (int)sizeof(full)) {
			continue;
		}
		struct stat st;
		if (lstat(full, &st) != 0) {
			continue;
		}
		if (S_ISDIR(st.st_mode)) {
			if (depth < 2) {
				scan(full, depth + 1, entries, max, count);
			}
			continue;
		}
		if (depth != 2 || !S_ISREG(st.st_mode) || !st.st_size || !is_audio(de->d_name)) {
			continue;
		}
		// The book folder is the parent; count its files once per folder.
		char folder[768];
		snprintf(folder, sizeof(folder), "%s", full);
		char *slash = strrchr(folder, '/');
		if (!slash) {
			continue;
		}
		*slash = '\0';
		// Find or add the folder entry.
		absdl_entry_t *entry = NULL;
		for (int i = 0; i < *count; i++) {
			if (strcmp(entries[i].folder, folder) == 0) {
				entry = &entries[i];
				break;
			}
		}
		if (!entry) {
			if (*count >= max) {
				continue;
			}
			entry = &entries[*count];
			memset(entry, 0, sizeof(*entry));
			snprintf(entry->folder, sizeof(entry->folder), "%s", folder);
			entry->modified = (long long)st.st_mtime;
			// Title/author from the folder names.
			char copy[768];
			snprintf(copy, sizeof(copy), "%s", folder);
			char *title = strrchr(copy, '/');
			if (title) {
				*title++ = '\0';
				char *author = strrchr(copy, '/');
				snprintf(entry->title, sizeof(entry->title), "%s", title);
				snprintf(entry->author, sizeof(entry->author), "%s", author ? author + 1 : "");
			}
			(*count)++;
		}
		entry->files++;
		if ((long long)st.st_mtime > entry->modified) {
			entry->modified = (long long)st.st_mtime;
		}
	}
	closedir(d);
}

int absdl_history(absdl_entry_t *entries, int max) {
	if (!entries || max <= 0) {
		return 0;
	}
	const char *root = absdl_root();
	if (!root[0] || !storage_card_attached()) {
		return 0;
	}
	int count = 0;
	scan(root, 0, entries, max, &count);
	qsort(entries, (size_t)count, sizeof(*entries), compare_entries);
	return count;
}

bool absdl_present(const abs_book_t *book) {
	char folder[768];
	if (!absdl_folder(book, folder, sizeof(folder))) {
		return false;
	}
	if (!marker_matches(folder, book->id)) {
		return false;
	}
	// At least one audio file must be there; an empty folder is not a download.
	DIR *d = opendir(folder);
	if (!d) {
		return false;
	}
	struct dirent *de;
	bool found = false;
	while ((de = readdir(d)) && !found) {
		if (de->d_name[0] == '.') {
			continue;
		}
		char full[768];
		if (snprintf(full, sizeof(full), "%s/%s", folder, de->d_name) >= (int)sizeof(full)) {
			continue;
		}
		struct stat st;
		if (lstat(full, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && is_audio(de->d_name)) {
			found = true;
		}
	}
	closedir(d);
	return found;
}

bool absdl_delete(const char *folder) {
	const char *root = absdl_root();
	if (!folder || !root[0] || !absdl_owns(folder) || !strcmp(folder, root) || !storage_card_attached() ||
		!storage_sd_writable() || usb_storage_active()) {
		return false;
	}
	// Only the two-level book layout this module writes, and only when its
	// marker is present: a folder somebody made by hand is left where it is.
	struct stat st;
	if (stat(folder, &st) != 0 || !S_ISDIR(st.st_mode)) {
		return false;
	}
	char marker[800];
	snprintf(marker, sizeof(marker), "%s/%s", folder, BOOK_MARKER);
	if (stat(marker, &st) != 0) {
		return false;
	}
	DIR *d = opendir(folder);
	if (!d) {
		return false;
	}
	struct dirent *de;
	while ((de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
			continue;
		}
		char full[800];
		if (snprintf(full, sizeof(full), "%s/%s", folder, de->d_name) >= (int)sizeof(full)) {
			continue;
		}
		if (lstat(full, &st) == 0 && S_ISREG(st.st_mode)) {
			unlink(full);
		}
	}
	closedir(d);
	if (rmdir(folder) != 0) {
		return false;
	}
	// The author folder goes when it held only this book.
	char author[768];
	snprintf(author, sizeof(author), "%s", folder);
	char *slash = strrchr(author, '/');
	if (slash) {
		*slash = '\0';
		d = opendir(author);
		if (d) {
			bool empty = true;
			while ((de = readdir(d))) {
				if (strcmp(de->d_name, ".") && strcmp(de->d_name, "..")) {
					empty = false;
					break;
				}
			}
			closedir(d);
			if (empty) {
				rmdir(author);
			}
		}
	}
	return true;
}
