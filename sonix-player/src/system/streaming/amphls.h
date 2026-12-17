#ifndef AMPHLS_H
#define AMPHLS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The HLS half of Apple Music playback: the playback dispatch hands over a
// master playlist URL, and everything this player needs afterwards is read out
// of the playlists themselves -- which variant carries the codec the device
// can play, which FairPlay key URI guards which segment, and where the
// fragments live. Parsing only; the fetching and decryption belong to
// ampstream.c.

typedef enum {
	AMPHLS_CODEC_AAC = 0,	 // audio-stereo-<rate>: AAC-LC, the device's default
	AMPHLS_CODEC_HE_AAC,	 // audio-HE-stereo-<rate>: the fallback that fits
	AMPHLS_CODEC_ALAC,		 // audio-alac-...: the lossless rendition
	AMPHLS_CODEC_EC3,		 // audio-atmos/audio-ec3/audio-ac3: E-AC-3 or AC-3
	AMPHLS_CODEC_COUNT,
} amphls_codec_t;

// One FairPlay content key, in playlist order. A track's variant may rotate
// keys; every segment carries the index of the key that guards it.
typedef struct {
	char uri[512];
} amphls_key_t;

typedef struct {
	char url[640]; // absolute, resolved against the variant URL
	double duration; // seconds, from EXTINF
	int key_index;	 // index into keys[] at this segment's position
	// Apple's music renditions keep the whole track in one `_m.mp4` and
	// address each fragment with EXT-X-BYTERANGE. Zero length means the
	// whole resource after `offset` is implied (no range tag).
	int has_range;
	uint64_t range_offset;
	uint64_t range_length;
} amphls_segment_t;

typedef struct {
	char init_url[640]; // EXT-X-MAP, the fMP4 init segment; empty when absent
	int init_has_range;
	uint64_t init_range_offset;
	uint64_t init_range_length;
	amphls_key_t keys[8];
	int key_count;
	amphls_segment_t *segments; // malloc'd, count entries
	int count;
	double total_duration; // the sum of the segment durations
} amphls_playlist_t;

// Picks a variant out of a master playlist: the one whose AUDIO group matches
// `codec` (enhanced HLS) or whose CODECS attribute matches it (the plain
// kind), taking the highest bandwidth inside the group -- the top rate of a
// codec, not a surprise one. Writes the absolute variant URL. False when the
// master has no such variant.
// Picks the variant of `codec` with the highest bandwidth -- for ALAC that
// is the hi-res one, Apple listing 24/96 above 24/48. `max_fragment_bytes`
// drops variants whose fragments cannot fit the player's scratch budget:
// a 15-second slice at the variant's bandwidth is what one fragment weighs.
// Zero means no limit.
// The ALAC tier a rendition belongs to, read out of the AUDIO group name
// ("audio-alac-stereo-96000-24" -> 96000). 0 when the group does not say.
int amphls_alac_rate(const char *audio_group);

bool amphls_pick_variant(const char *master_text, const char *master_url, amphls_codec_t codec,
						 char *variant_url, size_t variant_size, size_t max_fragment_bytes,
						 int alac_rate_cap, int alac_rate_floor);

// The codec the [applemusic] settings ask for. Sound quality picks AAC 256,
// HE-AAC 64 or the lossless ALAC rendition; the separate Dolby Atmos toggle
// prefers the E-AC-3 Atmos rendition when it is on, falling back to the
// selected sound quality when a track has no Atmos variant.
amphls_codec_t amphls_preferred_codec(void);

// True when the separate [applemusic] atmos toggle is on (with the legacy
// quality=4 value accepted before that toggle existed).
bool amphls_atmos_enabled(void);

// The ALAC rate window the quality setting asks for: Lossless (quality 2)
// keeps the rate at or under 48 kHz, Hi-Res Lossless (quality 3) asks for
// more than it. *cap/*floor are 0 when the side is unlimited.
void amphls_alac_tier(int *cap, int *floor);
bool amphls_pick_preferred(const char *master_text, const char *master_url, char *variant_url,
						   size_t variant_size, size_t max_fragment_bytes,
						   int alac_rate_cap, int alac_rate_floor);

// Parses a variant playlist into its init segment, its keys and its segments.
// `base_url` resolves relative URIs. The playlist must be freed with
// amphls_free_playlist(). False on a playlist with no segments.
bool amphls_parse_variant(const char *variant_text, const char *variant_url,
						  amphls_playlist_t *out, char *error, size_t error_size);
void amphls_free_playlist(amphls_playlist_t *list);

// The FairPlay key URI guarding segment `index` ("" when none -- the segment
// is then not decryptable and the caller refuses it).
const char *amphls_key_for(const amphls_playlist_t *list, int index);

#endif // AMPHLS_H
