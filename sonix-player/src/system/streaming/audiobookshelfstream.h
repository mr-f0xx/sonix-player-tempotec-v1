#ifndef AUDIOBOOKSHELFSTREAM_H
#define AUDIOBOOKSHELFSTREAM_H

#include "audiobookshelf.h"
#include "streambridge.h"
#include "src/system/library/metadata.h"

#include <stdbool.h>
#include <stddef.h>

// Two fixed 1 MiB slots, allocated lazily. The next slot holds only its first
// 512 KiB until promoted. Queues contain credential-free, ephemeral local
// source names, NOT HTTP URLs; the audio side cannot accidentally do I/O.
//
// One queue is one book: its audio files in order, each streamed direct-play
// from the server. The queue remembers the opened playback session so the GUI
// can keep its progress in sync (see abs_sync_session/abs_close_session).

bool absstream_owns(const char *path);

// Queues `count` tracks of an opened session, starting at `start` (the file
// the resume position falls in). `paths`/`pointers` receive the queue names.
// Only streamable codecs (MP3/FLAC/Opus/DSF/DFF) are queued; other files are
// skipped, and the queue fails when the selected file cannot be streamed.
bool absstream_queue(const abs_session_t *session, int start, char paths[][96], const char **pointers, int *queued,
					 int *selected, char *error, size_t error_size);

// The session behind the current queue ("" when none). The GUI copies it out
// before queueing; the stream module keeps its own copy for sync bookkeeping.
void absstream_session(abs_session_t *out);

// Book position (seconds) of queue entry `index` plus `within` seconds into
// that file. False when `index` is not in the queue.
bool absstream_book_position(const char *path, double within, double *out);

// GUI thread, registered as a device_state prepare callback. Starts/promotes
// a producer without waiting. Paths from other services cancel our fetches.
bool absstream_prepare(char *path, size_t path_size);
void absstream_prefetch(const char *path); // GUI thread, at 90% progress
bool absstream_ready_for_crossfade(const char *path); // GUI thread: promote prefetched next slot once warm
void absstream_cancel(void); // any thread; no join or socket read
void absstream_reset(void); // account change: also invalidate old queue IDs
bool absstream_network_wanted(void);

// Decoder lease: the slot cannot be reused/reset until released. Acquisition
// never opens an HTTP connection; all bytes come from its producer's RAM ring.
streambridge_t *absstream_acquire(const char *path, int *duration, int *bitrate);
void absstream_release(streambridge_t *bridge);
bool absstream_metadata(const char *path, song_metadata_t *out);
// Reports the current slot's error once to the GUI, including a failed open.
bool absstream_take_error(char *out, size_t size);

#endif
