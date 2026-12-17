#ifndef AMPSTREAM_H
#define AMPSTREAM_H

#include <stdbool.h>
#include <stddef.h>

#include "ampapi.h"
#include "streambridge.h"
#include "src/system/library/metadata.h"

// The Apple Music streaming source: the Apple twin of subsonicstream. Tracks
// are named by pseudo-paths -- "amp://<generation>/<index>.aac" -- that name
// slots, not URLs, so the audio side never does I/O by accident; the producer
// behind the bridge fetches the track's HLS, decrypts it natively
// and re-emits plain ADTS AAC into the ring, where the existing ADTS decoder
// plays it. No spool file, a bounded ring, nothing on the card.

#define AMP_PATH_PREFIX "amp://"
#define AMP_PATH_MAX 96
#define AMP_QUEUE_MAX 200

bool ampstream_owns(const char *path);

// Queues a page of catalog songs for playback, the subsonic way: paths and
// pointers come back filled for the player's queue, `selected` is the index
// the user touched. `error` carries a translation tag on refusal.
bool ampstream_queue(const ampapi_song_t *tracks, int count, int start, char paths[][AMP_PATH_MAX],
					 const char **pointers, int *queued, int *selected, char *error, size_t size);

// The device_state prepare callback: pins the playing track's slot. Always
// true: the decoder is allowed to wait for LOCAL bytes at open, and failure
// surfaces through the stream error state or the GUI error timer, not here.
bool ampstream_prepare(char *path, size_t path_size);
// The 90%-progress prefetch, from the GUI tick.
void ampstream_prefetch(const char *path);
void ampstream_cancel(void);
void ampstream_reset(void); // also drops the queued ids: a new page owns them
bool ampstream_network_wanted(void);

// The decoder's lease on the playing track's bridge.
streambridge_t *ampstream_acquire(const char *path, int *duration, int *bitrate);
void ampstream_release(streambridge_t *bridge);

// The codec the producer settled on, known once the init segment is parsed.
// The ring carries AAC as ADTS frames and ALAC as [u32 length][access unit]
// records; the decoder asks here which one to build.
typedef struct {
	bool alac;
	bool ec3;
	int eac3;
	int channels;
	int sample_rate;
	int frame_samples;
	int bit_depth;
	int cookie_len;
	unsigned char cookie[24];
} ampstream_info_t;

bool ampstream_info(const char *path, ampstream_info_t *out);

// The fragment ceiling the variant pick plans against: the shared scratch
// budget cut down by what MemAvailable reports right now. The download uses
// it too, so a card short on room steps a kept track down the same ladder
// playback walks.
size_t ampstream_pick_budget(void);

// Display metadata for the queue entry the path names.
bool ampstream_metadata(const char *path, song_metadata_t *out);

// The Apple Music lyrics of the queued song the path names, as the TTML
// document the catalog serves. `*ttml` is malloc'd and owned by the caller.
bool ampstream_lyrics_ttml(const char *path, char **ttml, char *error, size_t error_size);

// The queued catalog song a path names, for the track menu's download action.
bool ampstream_song_for(const char *path, ampapi_song_t *out);

// One GUI error, then silence until something new fails.
bool ampstream_take_error(char *out, size_t size);

// The storefront is resolved per request by ampapi: an [applemusic]
// storefront override when the config carries one, the player's language
// otherwise. The decrypt port is ampmocal's own fixed 10020.

#endif // AMPSTREAM_H
