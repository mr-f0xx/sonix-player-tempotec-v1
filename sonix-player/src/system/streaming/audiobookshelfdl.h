#ifndef AUDIOBOOKSHELFDL_H
#define AUDIOBOOKSHELFDL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "audiobookshelf.h"

// Audiobooks from an Audiobookshelf server kept on the card as ordinary files:
//
//     <card>/Music/Audiobookshelf/<Author>/<Title>/<original filename>
//
// with the book's artwork beside the files as cover.jpg (or cover.png) and a
// "<file>.tags" sidecar in the format metadata.c already reads, so the player,
// the browser and the library scan treat a download as the book it is. Nothing
// here is ever pruned: a download stays until its folder is deleted from the
// Saved page.
//
// One book at a time, on a thread of its own. Every file is written under a
// hidden ".part" name and renamed when complete, so a cut transfer never
// shows up in the browser as a track, and a completed file is never replaced
// by a failed re-download. Files already on the card are counted as done and
// not fetched again.

// Where downloads go: "<card>/Music/Audiobookshelf". An empty string when
// there is no card. The folder itself is created by the worker, not by asking.
const char *absdl_root(void);

// The folder `book` is saved to. False when there is no card. Says nothing
// about whether the folder exists or holds this book.
bool absdl_folder(const abs_book_t *book, char *out, size_t size);

// Whether `book` is already on the card (its folder carries this book's
// marker and at least one audio file).
bool absdl_present(const abs_book_t *book);

// A name the card accepts: the characters FAT forbids go, leading and trailing
// dots and spaces go, the length is capped on a UTF-8 boundary. `fallback`
// when nothing is left.
void absdl_safe_name(const char *title, const char *fallback, char *out, size_t size);

// Starts the background download of one whole book. The book metadata is
// copied before this returns. False, starting nothing, when: a download is
// already running, the account is not configured, or there is no writable
// card.
bool absdl_start(const abs_book_t *book);

// Stops the running download and deletes the file it was writing. Returns at
// once; the state becomes ABSDL_CANCELLED when the thread has wound up.
// Files already completed stay on the card.
void absdl_cancel(void);

typedef enum {
	ABSDL_IDLE,
	ABSDL_RUNNING,
	ABSDL_DONE,
	ABSDL_FAILED,
	ABSDL_CANCELLED,
} absdl_state_t;

// A snapshot, protected against concurrent updates by the worker. `bytes_done`
// and `bytes_total` are the current file's (total 0 when the server did not
// announce one); `completed` and `failed` count finished files, and
// `total_files` is the book's file count.
typedef struct {
	absdl_state_t state;
	bool running;
	int completed;
	int failed;
	int total_files;
	uint64_t bytes_done;
	uint64_t bytes_total;
	char title[200];
	char error[192]; // why a file failed, "" when the last one did not
} absdl_progress_t;

void absdl_progress(absdl_progress_t *out);

// True while a download runs. power.c keeps Wi-Fi up on this.
bool absdl_busy(void);

// Back to ABSDL_IDLE after a finished, failed or cancelled download has been
// reported.
void absdl_acknowledge(void);

// What is already on the card under the download folder, newest first. An
// entry is one book folder.
#define ABSDL_HISTORY_MAX 200
typedef struct {
	char folder[768];
	char title[200];
	char author[128];
	int files;
	long long modified;
} absdl_entry_t;
int absdl_history(absdl_entry_t *entries, int max);

// Deletes a downloaded book folder (only when its marker is present, so a
// folder somebody made by hand is never removed). False when the folder could
// not be removed.
bool absdl_delete(const char *folder);

// True when `path` is the download folder or inside it. Playback of a
// downloaded book is ordinary local playback and nothing in the player needs
// this; the Saved page uses it to decide what it may delete.
bool absdl_owns(const char *path);

#endif /* AUDIOBOOKSHELFDL_H */
