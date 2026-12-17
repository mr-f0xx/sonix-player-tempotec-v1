#include "ampstream.h"

#include "ampnative.h"

#include "amphls.h"
#include "ampfp4.h"
#include "ampfairplay.h"
#include "ampkey.h"
#include "src/system/net/http.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The producer half of Apple Music playback. One run_source() behind each
// bridge owns the whole pipeline: the playback dispatch through the native
// catalog/WebPlayback APIs, the HLS walk (amphls.c), the fMP4 slicing
// (ampfp4.c) and the native FairPlay decryption (ampkey.c/ampfairplay.c).
// What lands in the ring is plain ADTS AAC or ALAC/EC-3 as framed access
// units when the quality setting or the Atmos toggle picked that rendition.

// Playlists and the init segment are text: a master is a few kilobytes, a
// variant's one line per fifteen-second fragment.
#define AMP_TEXT_SIZE (512 * 1024)
// One media segment is a few seconds of AAC -- a few hundred kilobytes -- or
// fifteen seconds of 24-bit ALAC: 5.8 MB at 96 kHz, 11 to 12.5 at 192 (the
// masters declare 6.0 to 6.6 Mbps peak). The segment buffer grows to exactly
// the fragment the playlist announced and is freed the moment the fragment
// is spent, so nothing big is held between fragments. 14 MB carries every
// 24/192 slice the catalog ships, with room to spare.
#define AMP_FRAGMENT_MAX (14 * 1024 * 1024)
// The fragment buffer across BOTH sources: the wanted track and the
// prefetch never hold more than this together. The device has 56 MB for
// everything, so the second producer waits for a window rather than doubling
// the peak. The variant pick plans against the same ceiling, cut down by what
// MemAvailable reports.
#define AMP_SCRATCH_BUDGET (14 * 1024 * 1024)
// A fragment this big also wants the system to have the room right now:
// MemAvailable, page cache included, must cover it with change to spare.
#define AMP_FRAGMENT_MARGIN (8 * 1024 * 1024)
// The reassembly output a batch may claim. The bridge reads from here, so a
// batch never starts unless its whole ADTS output fits. This also bounds the
// protected-range storage: the ciphertext handed to native decryption is never
// larger than the frames it will come back as.
#define AMP_EMIT_SIZE (256 * 1024)
// The per-batch sample ceiling (the decrypt scratch frame budget).
#define AMP_BATCH_MAX 128
// The ADTS frame length field is thirteen bits; a larger sample cannot be
// carried no matter how it was sliced.
#define AMP_FRAME_MAX 8191
#define AMP_TIMEOUT 20

// The prefetch description (index 0) of an enhanced-HLS stream may carry a
// key Apple publishes to every client; the samples still go through the same
// per-segment FairPlay key lookup, first fragment included.

// What the producer learned about the stream, per slot, for the decoder. The
// producer publishes it right after parsing the init segment; the decoder
// reads it once the bridge has primed.
static pthread_mutex_t info_lock = PTHREAD_MUTEX_INITIALIZER;
static ampstream_info_t slot_info[2];
static bool slot_info_ready[2];

// ---------------------------------------------------------------------------
// the source state: everything one start of one track owns
// ---------------------------------------------------------------------------

#define AMP_KEY_CACHE 4

typedef struct {
	char adam_id[32];
	int slot_index;

	amphls_playlist_t list;
	ampfp4_init_t init;
	struct {
		bool valid;
		char uri[512];
		ampfairplay_key_t key;
	} keys[AMP_KEY_CACHE];
	int key_next;

	uint8_t *text;	// playlists and the init segment: small, fixed
	uint8_t *scratch; // one media segment, sized to the fragment, freed spent
	size_t scratch_held; // what this source is charged on the shared budget
	uint8_t *concat;  // the batch's protected ranges, concatenated
	uint8_t *emit;	// reassembled ADTS, drained by the bridge
	size_t emit_len;
	size_t concat_used;
	int seg_next;	  // the next segment to fetch
	char seg_key[512]; // the FairPlay key URI of the loaded segment

	ampfp4_fragment_t frag;
	int frag_index;

	struct {
		char uri[512];
		int count;
		size_t out_bytes; // the ADTS the batch will emit, for the emit bound
		struct {
			ampfp4_cbcs_t cbc;
			int sample_index;
		} items[AMP_BATCH_MAX];
	} batch;
} amp_source_t;

// ---------------------------------------------------------------------------
// small pieces
// ---------------------------------------------------------------------------

static void adts_header(unsigned char *h, int frame_len, const ampfp4_init_t *init) {
	// The seven-byte ADTS header, MPEG-4 without CRC: profile, rate index and
	// channel layout straight from the AudioSpecificConfig, this frame's
	// length, and the VBR marker as the buffer fullness.
	int profile = init->audio_object_type - 1;
	int index = ((init->asc[0] & 0x07) << 1) | (init->asc[1] >> 7);
	int ch = (init->asc[1] >> 3) & 0x0f;
	if (!ch) {
		ch = 2;
	}
	h[0] = 0xff;
	h[1] = 0xf1; // MPEG-4, layer 0, protection absent
	h[2] = (unsigned char)(((profile & 0x03) << 6) | ((index & 0x0f) << 2) | ((ch >> 2) & 0x01));
	h[3] = (unsigned char)(((ch & 0x03) << 6) | ((frame_len >> 11) & 0x03));
	h[4] = (unsigned char)((frame_len >> 3) & 0xff);
	h[5] = (unsigned char)(((frame_len & 0x07) << 5) | 0x1f); // fullness 0x7ff, high five bits
	h[6] = 0xf8; // ... low six bits, one raw data block
}

// Writes the framing in front of one access unit and returns its size: the
// seven-byte ADTS header for AAC, or a four-byte big-endian length for ALAC,
// which has no self-describing header of its own.
static size_t frame_header_size(const ampfp4_init_t *init) {
	return (init->is_alac || init->is_ec3) ? 4 : 7;
}

static size_t write_frame_header(unsigned char *h, const ampfp4_init_t *init, size_t payload_len) {
	if (init->is_alac) {
		h[0] = (unsigned char)(payload_len >> 24);
		h[1] = (unsigned char)(payload_len >> 16);
		h[2] = (unsigned char)(payload_len >> 8);
		h[3] = (unsigned char)payload_len;
		return 4;
	}
	if (init->is_ec3) {
		// EC-3 has no ADTS; a length record carries it, and the top bit
		// keeps the record distinct from ALAC's plain length. One record
		// is one access unit (one syncframe for Apple's streams).
		uint32_t v = 0x80000000u | (uint32_t)payload_len;
		h[0] = (unsigned char)(v >> 24);
		h[1] = (unsigned char)(v >> 16);
		h[2] = (unsigned char)(v >> 8);
		h[3] = (unsigned char)v;
		return 4;
	}
	adts_header(h, (int)(7 + payload_len), init);
	return 7;
}

// The dispatch points at P<adam>_lossy.m3u8, whose variant list has no ALAC
// rendition; the same directory's P<adam>_default.m3u8 does. Rewrites only
// the basename, leaving scheme, host and directory untouched.
static bool default_master_url(const char *master, char *out, size_t size) {
	const char *slash = strrchr(master, '/');
	const char *base = slash ? slash + 1 : master;
	const char *under = strchr(base, '_');
	if (!under || base[0] != 'P') {
		return false;
	}
	size_t stem = (size_t)(under - master); // everything before the underscore
	int n = snprintf(out, size, "%.*s_default.m3u8", (int)stem, master);
	return n > 0 && (size_t)n < size;
}

// ---------------------------------------------------------------------------
// fetching: every network step goes through the bridge's socket hook, so a
// canceled stream breaks a recv in progress instead of waiting out a timeout
// ---------------------------------------------------------------------------

// One piece of a resource. Apple's music playlists point every fragment at
// the same `_m.mp4` and select it with EXT-X-BYTERANGE, so a plain GET would
// download the whole track for the init and again for every segment. When
// `has_range` is set the request carries a Range header; a server that honours
// it answers 206 and the body is the piece, while one that ignores it answers
// 200 with the whole file and the offset is skipped here. Either way the
// caller gets exactly `length` bytes, or an error -- a partial fragment would
// desynchronise the sample table.
static bool fetch_piece(streambridge_source_t *src, const char *url, bool has_range,
						uint64_t offset, uint64_t length, uint8_t *buf, size_t cap,
						size_t *out_len, char *error, size_t error_size) {
	if (has_range && length + 1 > cap) {
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	char range_header[96] = "";
	if (has_range) {
		snprintf(range_header, sizeof(range_header), "Range: bytes=%llu-%llu\r\n",
				 (unsigned long long)offset, (unsigned long long)(offset + length - 1));
	}
	http_stream_t st;
	int status = 0;
	http_stream_options_t opts = {
		.socket_cb = src->sock_cb, .socket_user = src->sock_user, .no_icy = true,
		.no_https_downgrade = true, .extra_headers = has_range ? range_header : NULL,
		.status_out = &status};
	if (!http_stream_open_ex(&st, url, AMP_TIMEOUT, &opts)) {
		snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fetch_failed");
		return false;
	}
	if (!has_range && st.content_length64 > cap - 1) {
		http_stream_close(&st);
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	// 206 is the honouring answer. A 200 means the server sent the whole
	// resource anyway (HTTP/1.0 is still in the request line): skip to the
	// slice and stop after it.
	uint64_t skip = has_range && status == 200 ? offset : 0;
	size_t got = 0;
	const size_t want = has_range ? (size_t)length : cap - 1;
	while (skip > 0) {
		uint8_t scratch[16384];
		int n = http_stream_read(&st, scratch, (int)(skip < sizeof(scratch) ? skip : sizeof(scratch)));
		if (n < 0) {
			http_stream_close(&st);
			snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fetch_failed");
			return false;
		}
		if (n == 0) {
			break;
		}
		skip -= (uint64_t)n;
	}
	while (got < want) {
		int n = http_stream_read(&st, buf + got, (int)(want - got));
		if (n < 0) {
			http_stream_close(&st);
			snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fetch_failed");
			return false;
		}
		if (n == 0) {
			break;
		}
		got += (size_t)n;
	}
	http_stream_close(&st);
	if (has_range && got != length) {
		snprintf(error, error_size, "amp_fetch_short");
		return false;
	}
	if (!has_range && got >= cap - 1) {
		snprintf(error, error_size, "amp_fetch_too_large");
		return false;
	}
	buf[got] = '\0';
	*out_len = got;
	return true;
}

static bool fetch_text(streambridge_source_t *src, const char *url, uint8_t *buf, size_t cap,
					   size_t *out_len, char *error, size_t error_size) {
	return fetch_piece(src, url, false, 0, 0, buf, cap, out_len, error, error_size);
}

// ---------------------------------------------------------------------------
// the batch: one key URI's worth of ciphertext, decrypted natively in place
// ---------------------------------------------------------------------------

static bool source_key(amp_source_t *st, const char *uri, ampfairplay_key_t *out, char *error,
					   size_t error_size) {
	for (int i = 0; i < AMP_KEY_CACHE; i++) {
		if (st->keys[i].valid && strcmp(st->keys[i].uri, uri) == 0) {
			*out = st->keys[i].key;
			return true;
		}
	}
	ampfairplay_key_t key;
	if (!ampkey_fetch(st->adam_id, uri, &key, error, error_size)) {
		return false;
	}
	int slot = st->key_next % AMP_KEY_CACHE;
	st->key_next = (slot + 1) % AMP_KEY_CACHE;
	snprintf(st->keys[slot].uri, sizeof(st->keys[slot].uri), "%s", uri);
	st->keys[slot].key = key;
	st->keys[slot].valid = true;
	*out = key;
	return true;
}

// Writes the batch's reassembled frames into the emit buffer. Runs only
// between read() calls, when the bridge has drained emit: the batch bound
// (out_bytes) keeps its output inside the empty buffer's room.
static int flush_batch(amp_source_t *st, char *error, size_t error_size) {
	if (!st->batch.count) {
		return 1;
	}
	ampfairplay_key_t key;
	if (!source_key(st, st->batch.uri, &key, error, error_size)) {
		return -1;
	}
	for (int i = 0; i < st->batch.count; i++) {
		const ampfp4_sample_t *s = &st->frag.samples[st->batch.items[i].sample_index];
		size_t hs = frame_header_size(&st->init);
		if (st->emit_len + hs + s->size > AMP_EMIT_SIZE) { // unreachable under the batch bound
			snprintf(error, error_size, "amp_emit_overflow");
			return -1;
		}
		const uint8_t *cipher = st->batch.items[i].cbc.aligned;
		size_t clen = st->batch.items[i].cbc.aligned_len;
		uint8_t *plain = malloc(clen ? clen : 1);
		if (!plain) {
			snprintf(error, error_size, "amp_out_of_memory");
			return -1;
		}
		if (clen) {
			memcpy(plain, cipher, clen);
		}
		ampfairplay_decrypt_sample(&key, plain, clen);
		ampfp4_reassemble(s, plain, clen, st->batch.items[i].cbc.tail,
						  st->batch.items[i].cbc.tail_len, st->emit + st->emit_len + hs);
		write_frame_header(st->emit + st->emit_len, &st->init, s->size);
		st->emit_len += hs + s->size;
		free(plain);
	}
	st->batch.count = 0;
	st->batch.out_bytes = 0;
	st->concat_used = 0;
	return 1;
}

// One sample: either emitted now (locally decrypted, plain, or nothing
// protected) or folded into the open batch. Returns 1 after progress, 0 for
// the clean end of the stream, -1 on failure with the message filled.
static int process_sample(amp_source_t *st, char *error, size_t error_size) {
	ampfp4_sample_t *s = &st->frag.samples[st->frag_index];
	size_t hs = frame_header_size(&st->init);
	// AAC must fit ADTS's 13-bit length; ALAC and EC-3 have no such field,
	// so their bound is the emit buffer itself. Either way an oversized
	// unit stops the stream instead of overflowing a copy.
	size_t frame_limit = (st->init.is_alac || st->init.is_ec3)
				     ? AMP_EMIT_SIZE - hs
				     : AMP_FRAME_MAX - 7;
	if (s->size > frame_limit) {
		snprintf(error, error_size, "amp_frame_too_large");
		return -1;
	}
	if (s->desc_index == 0 && !st->init.desc[0].scheme_type[0]) {
		// A plain first description means the bytes already are the frame.
		memcpy(st->emit + hs, s->data, s->size);
		write_frame_header(st->emit, &st->init, s->size);
		st->emit_len = hs + s->size;
		st->frag_index++;
		return 1;
	}
	// One batch speaks one key URI: a key change ends the open batch first.
	if (st->batch.count && strcmp(st->batch.uri, st->seg_key) != 0) {
		if (flush_batch(st, error, error_size) < 0) {
			return -1;
		}
		return 1; // the read loop drains, then this sample comes around again
	}
	size_t frame = hs + s->size;
	if (st->batch.count >= AMP_BATCH_MAX || st->batch.out_bytes + frame > AMP_EMIT_SIZE ||
		st->concat_used + s->size > AMP_EMIT_SIZE) {
		if (flush_batch(st, error, error_size) < 0) {
			return -1;
		}
		return 1;
	}
	ampfp4_cbcs_t cbc;
	if (!ampfp4_cbcs_split(s, &cbc)) {
		// Nothing to decrypt: the bytes are the frame already.
		memcpy(st->emit + hs, s->data, s->size);
		write_frame_header(st->emit, &st->init, s->size);
		st->emit_len = frame;
		st->frag_index++;
		return 1;
	}
	if (st->batch.count == 0) {
		snprintf(st->batch.uri, sizeof(st->batch.uri), "%s", st->seg_key);
	}
	if (!cbc.aligned) {
		// Subsampled: the protected ranges go to the batch concatenated, so
		// the unaligned end of the ciphertext -- this sample's tail -- rides
		// at the end of that storage.
		size_t total = 0;
		for (int i = 0; i < s->sub_count; i++) {
			total += (size_t)s->sub[i].enc;
		}
		ampfp4_concatenate_protected(s, st->concat + st->concat_used, total);
		cbc.aligned = st->concat + st->concat_used;
		cbc.tail = st->concat + st->concat_used + cbc.aligned_len;
		st->concat_used += total;
	}
	st->batch.items[st->batch.count].cbc = cbc;
	st->batch.items[st->batch.count].sample_index = st->frag_index;
	st->batch.out_bytes += frame;
	st->batch.count++;
	st->frag_index++;
	return 1; // nothing emitted yet; a later flush fills the emit buffer
}

// The segment buffers of both producers, under one ceiling. The wanted track
// and the prefetch each hold one fragment while they parse it out; on the
// device's 56 MB the second waits for the first one's window instead of
// doubling the peak.
static pthread_mutex_t scratch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t scratch_cond = PTHREAD_COND_INITIALIZER;
static size_t scratch_in_use;

// MemAvailable from /proc: the only honest answer to "can this allocation
// happen on a device without swap". -1 when unreadable, which reads as room.
static long mem_available_kb(void) {
	FILE *f = fopen("/proc/meminfo", "r");
	if (!f) {
		return -1;
	}
	char line[96];
	long kb = -1;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1) {
			break;
		}
	}
	fclose(f);
	return kb;
}

// The fragment ceiling the variant pick plans against: the budget, cut down
// to what /proc says is free right now minus the margin the grow will demand
// for a slice this size. A card that cannot host a 24/192 slice today picks
// the 24/96 variant under it, and the tightest card still plays AAC's
// few-hundred-kilobyte slices. Readable but useless (or absent) reads as the
// full budget -- the grow stays the enforcer.
#define AMP_FRAGMENT_MIN (1024 * 1024)
static size_t pick_budget(void);
size_t ampstream_pick_budget(void) {
	return pick_budget();
}

static size_t pick_budget(void) {
	long avail = mem_available_kb();
	if (avail < 0) {
		return AMP_SCRATCH_BUDGET;
	}
	long room = avail * 1024 - (long)AMP_FRAGMENT_MARGIN;
	if (room < (long)AMP_FRAGMENT_MIN) {
		room = AMP_FRAGMENT_MIN;
	}
	if (room > (long)AMP_SCRATCH_BUDGET) {
		room = AMP_SCRATCH_BUDGET;
	}
	return (size_t)room;
}

// Grows this source's segment buffer to `bytes`, waiting while the two
// producers together would hold more than the budget. A fragment bigger than
// the budget itself can never fit; one that is merely big also asks the
// system to have the room right now, and refuses the stream otherwise --
// a toast beats an OOM kill on a device without swap.
static bool scratch_grow(amp_source_t *st, size_t bytes, char *error, size_t error_size) {
	if (st->scratch && st->scratch_held >= bytes) {
		return true;
	}
	if (bytes > AMP_SCRATCH_BUDGET) {
		snprintf(error, error_size, "amp_fragment_too_large");
		return false;
	}
	pthread_mutex_lock(&scratch_lock);
	while (scratch_in_use - st->scratch_held + bytes > AMP_SCRATCH_BUDGET) {
		pthread_cond_wait(&scratch_cond, &scratch_lock);
	}
	long avail = bytes > AMP_SCRATCH_BUDGET / 2 ? mem_available_kb() : -1;
	if (avail >= 0 && avail * 1024 < (long)(bytes + AMP_FRAGMENT_MARGIN)) {
		pthread_mutex_unlock(&scratch_lock);
		snprintf(error, error_size, "amp_fragment_no_room");
		return false;
	}
	uint8_t *grown = realloc(st->scratch, bytes);
	if (!grown) {
		pthread_mutex_unlock(&scratch_lock);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	scratch_in_use += bytes - st->scratch_held;
	st->scratch = grown;
	st->scratch_held = bytes;
	pthread_cond_broadcast(&scratch_cond);
	pthread_mutex_unlock(&scratch_lock);
	return true;
}

// The fragment is spent: the buffer goes back to the budget.
static void scratch_release(amp_source_t *st) {
	if (!st->scratch_held) {
		return;
	}
	pthread_mutex_lock(&scratch_lock);
	scratch_in_use -= st->scratch_held;
	st->scratch_held = 0;
	pthread_cond_broadcast(&scratch_cond);
	pthread_mutex_unlock(&scratch_lock);
	free(st->scratch);
	st->scratch = NULL;
}

// Loads the next segment into the scratch and slices it. True on success,
// false with the message filled on any failure.
static bool fetch_segment(amp_source_t *st, streambridge_source_t *src, char *error,
						  size_t error_size) {
	const char *key = amphls_key_for(&st->list, st->seg_next);
	if (!key || !key[0]) {
		snprintf(error, error_size, "amp_segment_unkeyed");
		return false;
	}
	if (src->stale(src)) {
		snprintf(error, error_size, "canceled");
		return false;
	}
	size_t len = 0;
	const amphls_segment_t *seg = &st->list.segments[st->seg_next];
	if (seg->has_range) {
		// The playlist says how many bytes are coming: the buffer is exactly
		// that big, under the shared ceiling, and goes back once the
		// fragment is spent.
		if (!scratch_grow(st, (size_t)seg->range_length + 1, error, error_size)) {
			return false;
		}
	} else if (!st->scratch) {
		// A whole-resource segment without a range tag: bounded like text.
		// Apple's music renditions always carry ranges.
		if (!scratch_grow(st, AMP_TEXT_SIZE, error, error_size)) {
			return false;
		}
	}
	if (!fetch_piece(src, seg->url, seg->has_range != 0, seg->range_offset, seg->range_length,
					 st->scratch, st->scratch_held, &len, error, error_size)) {
		return false;
	}
	ampfp4_fragment_t frag;
	if (!ampfp4_parse_fragment(st->scratch, len, (uint32_t)st->init.track_id, &st->init, &frag,
							   error, error_size)) {
		return false;
	}
	st->frag = frag; // the previous fragment was freed before this fetch
	st->frag_index = 0;
	snprintf(st->seg_key, sizeof(st->seg_key), "%s", key);
	st->seg_next++;
	return true;
}

// One step of production: a sample, a batch flush, or a segment fetch. The
// call returns with emit either holding output or the stream at its end --
// the read loop drains emit before it comes back here.
static int produce_step(amp_source_t *st, streambridge_source_t *src, char *error,
						size_t error_size) {
	for (;;) {
		if (st->frag.count && st->frag_index < st->frag.count) {
			int r = process_sample(st, error, error_size);
			if (r <= 0) {
				return r;
			}
			return 1; // progress: emit may hold output, a batch may hold work
		}
		if (st->frag.samples) {
			// The segment is exhausted: flush what the batch holds, whose
			// pointers still live in the scratch, then give the buffer back
			// to the budget -- the prefetch producer may be waiting for
			// exactly this window.
			if (flush_batch(st, error, error_size) < 0) {
				return -1;
			}
			ampfp4_free_fragment(&st->frag);
			st->frag_index = 0;
			scratch_release(st);
			if (st->emit_len) {
				return 1;
			}
		}
		if (st->seg_next >= st->list.count) {
			return 0; // clean end of stream
		}
		if (!fetch_segment(st, src, error, error_size)) {
			return -1;
		}
	}
}

// ---------------------------------------------------------------------------
// the bridge's view: open, read, close
// ---------------------------------------------------------------------------

static bool amp_source_open(streambridge_source_t *src, char *error, size_t error_size) {
	amp_source_t *st = src->user;
	st->text = malloc(AMP_TEXT_SIZE);
	st->concat = malloc(AMP_EMIT_SIZE);
	st->emit = malloc(AMP_EMIT_SIZE);
	if (!st->text || !st->concat || !st->emit) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	// The native playback dispatch: Media API tokens -> WebPlayback /
	// MusicKit enhanced master URL.
	ampnative_me_t me;
	if (!ampnative_me(&me, error, error_size)) {
		return false;
	}
	char master_url[640] = "";
	int dispatched = ampapi_playback(me.dev_token, me.music_user_token, st->adam_id, master_url,
									 sizeof(master_url), NULL, 0, error, error_size);
	memset(&me, 0, sizeof(me));
	if (dispatched != 0 || !master_url[0]) {
		return false;
	}
	size_t len = 0;
	if (!fetch_text(src, master_url, st->text, AMP_TEXT_SIZE, &len, error, error_size)) {
		return false;
	}
	// Lossless on this service lives only in the _default master. When the
	// dispatch's master has no variant of the chosen kind -- the lossless
	// tier, or the Atmos rendition -- try the sibling before settling for
	// the lossy fallback. An Atmos track is in the dispatch master itself,
	// so the probe only fetches _default when there is nothing to pick.
	int tier_cap = 0, tier_floor = 0;
	amphls_alac_tier(&tier_cap, &tier_floor);
	amphls_codec_t preferred = amphls_preferred_codec();
	if (preferred == AMPHLS_CODEC_ALAC || preferred == AMPHLS_CODEC_EC3) {
		char probe[640];
		int probe_cap = preferred == AMPHLS_CODEC_ALAC ? tier_cap : 0;
		int probe_floor = preferred == AMPHLS_CODEC_ALAC ? tier_floor : 0;
		if (!amphls_pick_variant((const char *)st->text, master_url, preferred, probe,
								 sizeof(probe), pick_budget(), probe_cap, probe_floor)) {
			char alt[640];
			if (default_master_url(master_url, alt, sizeof(alt))) {
				if (fetch_text(src, alt, st->text, AMP_TEXT_SIZE, &len, error, error_size)) {
					snprintf(master_url, sizeof(master_url), "%s", alt);
				} else if (!fetch_text(src, master_url, st->text, AMP_TEXT_SIZE, &len, error,
									   error_size)) {
					return false; // neither master is reachable
				}
			}
		}
	}
	char variant_url[640];
	if (!amphls_pick_preferred((const char *)st->text, master_url, variant_url,
							   sizeof(variant_url), pick_budget(), tier_cap, tier_floor)) {
		// A legacy webPlayback asset is already the media playlist (no
		// EXT-X-STREAM-INF master): use it directly.
		if (strstr((const char *)st->text, "#EXT-X-KEY") &&
			strstr((const char *)st->text, "#EXTINF")) {
			snprintf(variant_url, sizeof(variant_url), "%s", master_url);
		} else {
			snprintf(error, error_size, "amp_no_variant");
			return false;
		}
	}
	if (strcmp(variant_url, master_url) != 0 &&
		!fetch_text(src, variant_url, st->text, AMP_TEXT_SIZE, &len, error, error_size)) {
		return false;
	}
	char variant_copy[640];
	snprintf(variant_copy, sizeof(variant_copy), "%s", variant_url);
	if (!amphls_parse_variant((const char *)st->text, variant_copy, &st->list, error,
							  error_size) ||
		st->list.count == 0) {
		snprintf(error, error_size, "%s", error[0] ? error : "amp_no_segments");
		return false;
	}
	if (!st->list.init_url[0]) {
		snprintf(error, error_size, "amp_no_init_segment");
		return false;
	}
	if (!fetch_piece(src, st->list.init_url, st->list.init_has_range != 0,
					 st->list.init_range_offset, st->list.init_range_length, st->text,
					 AMP_TEXT_SIZE, &len, error, error_size) ||
		!ampfp4_parse_init(st->text, len, &st->init, error, error_size)) {
		return false;
	}
	if (!st->init.is_alac && !st->init.is_ec3 &&
		(st->init.asc_len < 2 || (((st->init.asc[0] & 0x07) << 1) | (st->init.asc[1] >> 7)) >= 13)) {
		snprintf(error, error_size, "amp_bad_asc");
		return false;
	}
	// What actually settled, for the card log: a lossless pick that landed on
	// AAC, or a 24-bit ALAC that reports itself as one, is visible here.
	fprintf(stderr, "ampstream: %s %d Hz, %d ch, %d bit, %d segments, adam %s\n",
			st->init.is_ec3 ? (st->init.eac3 ? "E-AC-3" : "AC-3")
					: st->init.is_alac ? "ALAC" : "AAC",
			st->init.is_alac || st->init.is_ec3 ? st->init.sample_rate
							    : st->init.base_rate,
			st->init.channels, st->init.is_alac ? st->init.bit_depth
							    : st->init.is_ec3 ? 0 : 16,
			st->list.count, st->adam_id);
	// Publish the codec before any sample is emitted: the decoder asks for it
	// once the ring has primed.
	if (st->slot_index >= 0 && st->slot_index < 2) {
		pthread_mutex_lock(&info_lock);
		ampstream_info_t *info = &slot_info[st->slot_index];
		memset(info, 0, sizeof(*info));
		info->alac = st->init.is_alac != 0;
		info->ec3 = st->init.is_ec3 != 0;
		info->eac3 = st->init.eac3;
		info->channels = st->init.channels;
		info->sample_rate = st->init.sample_rate;
		info->bit_depth = st->init.bit_depth;
		info->cookie_len = st->init.alac_cookie_len;
		memcpy(info->cookie, st->init.alac_cookie, sizeof(info->cookie));
		if (st->init.alac_cookie_len >= 4) {
			const unsigned char *c = st->init.alac_cookie;
			info->frame_samples = (c[0] << 24) | (c[1] << 16) | (c[2] << 8) | c[3];
		}
		slot_info_ready[st->slot_index] = true;
		pthread_mutex_unlock(&info_lock);
	}
	// A segment without a FairPlay key cannot be decrypted at all -- refuse
	// the whole stream here rather than fail two thirds in.
	for (int i = 0; i < st->list.count; i++) {
		if (!amphls_key_for(&st->list, i)[0]) {
			snprintf(error, error_size, "amp_segment_unkeyed");
			return false;
		}
	}

	// Keys are fetched on demand in flush_batch() by the native FairPlay
	// module (SPC v2 -> FPS CKC -> key/IV); nothing to open here.
	return true;
}

static long amp_source_read(streambridge_source_t *src, void *out, size_t bytes, char *error,
							size_t error_size) {
	amp_source_t *st = src->user;
	uint8_t *dst = out;
	size_t written = 0;
	while (written < bytes) {
		if (st->emit_len) {
			size_t n = bytes - written < st->emit_len ? bytes - written : st->emit_len;
			memcpy(dst + written, st->emit, n);
			memmove(st->emit, st->emit + n, st->emit_len - n);
			st->emit_len -= n;
			written += n;
			continue;
		}
		int r = produce_step(st, src, error, error_size);
		if (r < 0) {
			return written ? (long)written : -1;
		}
		if (r == 0) {
			break; // clean end of stream
		}
	}
	return (long)written;
}

static void amp_source_close(streambridge_source_t *src) {
	amp_source_t *st = src->user;
	if (!st) {
		return;
	}
	// The slot's codec survives this close on purpose: a short stream can
	// reach EOF while the decoder is still priming, and the decoder asks for
	// the cookie right after. Reusing the slot (choose_slot) or canceling the
	// slot release clears it, so no other track can inherit it.
	ampfp4_free_fragment(&st->frag);
	amphls_free_playlist(&st->list);
	scratch_release(st);
	free(st->text);
	free(st->concat);
	free(st->emit);
	memset(st, 0, sizeof(*st)); // no keys or tokens linger on the heap
	free(st);
}

static const streambridge_source_ops_t amp_source_ops = {
	.open = amp_source_open, .read = amp_source_read, .close = amp_source_close};

// ---------------------------------------------------------------------------
// slots and queue: the subsonicstream shape, with .aac names
// ---------------------------------------------------------------------------

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
typedef struct {
	streambridge_t *bridge;
	char path[AMP_PATH_MAX];
	bool leased;
	bool error_reported;
} slot_t;
static slot_t slots[2];
static ampapi_song_t *queue;
static int queue_count;
static unsigned queue_generation;
static int wanted_slot = -1;
static char last_error[192];

bool ampstream_owns(const char *path) { return path && strncmp(path, AMP_PATH_PREFIX, 6) == 0; }

static const char *song_play_id(const ampapi_song_t *song) {
	return song && song->play_id[0] ? song->play_id : (song ? song->id : "");
}

static int index_of(const char *path) {
	unsigned generation;
	int index, end = 0;
	if (!ampstream_owns(path) || sscanf(path, "amp://%u/%d.%*s%n", &generation, &index, &end) != 2 ||
		!end || path[end] || generation != queue_generation || index < 0 || index >= queue_count) {
		return -1;
	}
	char expected[AMP_PATH_MAX];
	snprintf(expected, sizeof(expected), "amp://%u/%d.aac", generation, index);
	return strcmp(path, expected) == 0 ? index : -1;
}

static bool allocate_slots(void) {
	for (int i = 0; i < 2; i++) {
		if (!slots[i].bridge) {
			slots[i].bridge = streambridge_create(STREAMBRIDGE_CAPACITY);
			if (!slots[i].bridge) {
				return false;
			}
		}
	}
	return true;
}

bool ampstream_queue(const ampapi_song_t *tracks, int count, int start, char paths[][AMP_PATH_MAX],
					 const char **pointers, int *queued, int *selected, char *error, size_t size) {
	if (error && size) {
		error[0] = '\0';
	}
	if (!tracks || !paths || !pointers || !queued || !selected || count <= 0 ||
		count > AMP_QUEUE_MAX || start < 0 || start >= count) {
		return false;
	}
	if (!song_play_id(&tracks[start])[0]) {
		if (error && size) {
			snprintf(error, size, "ampapi_bad_args");
		}
		return false;
	}
	ampapi_song_t *copy = calloc((size_t)count, sizeof(*copy));
	if (!copy) {
		if (error && size) {
			snprintf(error, size, "amp_out_of_memory");
		}
		return false;
	}
	int n = 0, chosen = 0;
	for (int i = 0; i < count; i++) {
		if (!song_play_id(&tracks[i])[0]) {
			continue;
		}
		if (i == start) {
			chosen = n;
		}
		copy[n++] = tracks[i];
	}
	pthread_mutex_lock(&lock);
	if (!allocate_slots()) {
		pthread_mutex_unlock(&lock);
		free(copy);
		if (error && size) {
			snprintf(error, size, "amp_out_of_memory");
		}
		return false;
	}
	for (int i = 0; i < 2; i++) {
		streambridge_cancel(slots[i].bridge);
		if (!slots[i].leased) {
			slots[i].path[0] = '\0';
		}
	}
	free(queue);
	queue = copy;
	queue_count = n;
	queue_generation++;
	if (!queue_generation) {
		queue_generation++; // no ambiguity with a never-loaded queue
	}
	wanted_slot = -1;
	last_error[0] = '\0';
	for (int i = 0; i < n; i++) {
		snprintf(paths[i], AMP_PATH_MAX, "amp://%u/%d.aac", queue_generation, i);
		pointers[i] = paths[i];
	}
	*queued = n;
	*selected = chosen;
	pthread_mutex_unlock(&lock);
	return n > 0;
}

static int choose_slot(const char *path, bool prefetch) {
	int index = index_of(path);
	if (index < 0) {
		snprintf(last_error, sizeof(last_error), "amp_invalid_id");
		return -1;
	}
	// An already leased instance of the same path is NOT a replay. Repeat-one
	// needs the other slot, holding a new stream starting at byte zero.
	for (int i = 0; i < 2; i++) {
		if (!slots[i].leased && strcmp(slots[i].path, path) == 0) {
			streambridge_state_t state;
			streambridge_state(slots[i].bridge, &state);
			if (prefetch && state.failed) {
				return -1;
			}
			if (!state.canceled && !state.failed) {
				if (!prefetch) {
					streambridge_promote(slots[i].bridge);
				}
				return i;
			}
		}
	}
	int free_slot = -1;
	for (int i = 0; i < 2; i++) {
		if (!slots[i].leased && (prefetch ? i != wanted_slot : true)) {
			free_slot = i;
			if (!slots[i].path[0]) {
				break;
			}
		}
	}
	if (free_slot < 0) {
		return -1;
	}
	amp_source_t *st = calloc(1, sizeof(*st));
	if (!st) {
		snprintf(last_error, sizeof(last_error), "amp_out_of_memory");
		return -1;
	}
	st->slot_index = free_slot;
	pthread_mutex_lock(&info_lock);
	slot_info_ready[free_slot] = false;
	memset(&slot_info[free_slot], 0, sizeof(slot_info[free_slot]));
	pthread_mutex_unlock(&info_lock);
	snprintf(st->adam_id, sizeof(st->adam_id), "%.31s", song_play_id(&queue[index]));
	if (!streambridge_start_source(slots[free_slot].bridge, &amp_source_ops, st, 0, prefetch)) {
		free(st);
		snprintf(last_error, sizeof(last_error), "amp_stream_failed");
		return -1;
	}
	snprintf(slots[free_slot].path, sizeof(slots[free_slot].path), "%s", path);
	slots[free_slot].error_reported = false;
	return free_slot;
}

bool ampstream_prepare(char *path, size_t path_size) {
	(void)path_size; // the stream is written under the name the queue already holds
	if (!ampstream_owns(path)) {
		ampstream_cancel();
		return true;
	}
	pthread_mutex_lock(&lock);
	wanted_slot = choose_slot(path, false);
	if (wanted_slot < 0 && !last_error[0]) {
		snprintf(last_error, sizeof(last_error), "amp_stream_failed");
	}
	// Any unused, stale pre-cache gives way. There is never a third stream.
	for (int i = 0; i < 2; i++) {
		if (i != wanted_slot && !slots[i].leased) {
			streambridge_cancel(slots[i].bridge);
			slots[i].path[0] = '\0';
		}
	}
	pthread_mutex_unlock(&lock);
	// The audio thread is allowed to wait for LOCAL bytes at open; it must not
	// perform HTTP itself. Failure is reported by acquire/the GUI error timer.
	return true;
}

void ampstream_prefetch(const char *path) {
	pthread_mutex_lock(&lock);
	if (!ampstream_owns(path)) {
		for (int i = 0; i < 2; i++) {
			if (i != wanted_slot && !slots[i].leased) {
				streambridge_cancel(slots[i].bridge);
				slots[i].path[0] = '\0';
			}
		}
		pthread_mutex_unlock(&lock);
		return;
	}
	if (wanted_slot >= 0) {
		streambridge_state_t current;
		streambridge_state(slots[wanted_slot].bridge, &current);
		// Current music always wins bandwidth. Retry on the next GUI tick if
		// its reserve is low; don't start a second fetch during a starvation.
		if (!current.failed && !current.canceled &&
			(current.eof || current.buffered >= STREAMBRIDGE_PRECACHE)) {
			choose_slot(path, true);
		}
	}
	pthread_mutex_unlock(&lock);
}

static void cancel_locked(void) {
	for (int i = 0; i < 2; i++) {
		streambridge_cancel(slots[i].bridge);
		if (!slots[i].leased) {
			slots[i].path[0] = '\0';
		}
	}
	wanted_slot = -1;
	last_error[0] = '\0'; // deliberate Stop/service switch discards stale feedback
}

void ampstream_cancel(void) {
	pthread_mutex_lock(&lock);
	cancel_locked();
	pthread_mutex_unlock(&lock);
}

void ampstream_reset(void) {
	pthread_mutex_lock(&lock);
	cancel_locked();
	// Adam ids only mean something to the account that supplied this page.
	// No stale playlist may silently reuse them on a new account or track.
	free(queue);
	queue = NULL;
	queue_count = 0;
	pthread_mutex_unlock(&lock);
}

bool ampstream_network_wanted(void) {
	pthread_mutex_lock(&lock);
	bool wanted = false;
	for (int i = 0; i < 2; i++) {
		if (slots[i].path[0]) {
			streambridge_state_t state;
			streambridge_state(slots[i].bridge, &state);
			wanted |= !state.canceled && !state.failed && !state.eof;
		}
	}
	pthread_mutex_unlock(&lock);
	return wanted;
}

streambridge_t *ampstream_acquire(const char *path, int *duration, int *bitrate) {
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	int slot = wanted_slot;
	streambridge_t *bridge = NULL;
	if (index >= 0 && slot >= 0 && !slots[slot].leased && strcmp(slots[slot].path, path) == 0) {
		slots[slot].leased = true;
		bridge = slots[slot].bridge;
		if (duration) {
			*duration = queue[index].duration_ms / 1000;
		}
		if (bitrate) {
			*bitrate = 0; // the variant is chosen by the producer, not here
		}
	}
	pthread_mutex_unlock(&lock);
	return bridge;
}

// What the producer learned about `path`'s stream. Called by the decoder once
// the bridge has primed; false means "not known yet", never a hard failure.
bool ampstream_info(const char *path, ampstream_info_t *out) {
	if (!path || !out || !ampstream_owns(path)) {
		return false;
	}
	bool found = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < 2; i++) {
		if (slots[i].path[0] && strcmp(slots[i].path, path) == 0) {
			pthread_mutex_lock(&info_lock);
			if (slot_info_ready[i]) {
				*out = slot_info[i];
				found = true;
			}
			pthread_mutex_unlock(&info_lock);
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return found;
}

void ampstream_release(streambridge_t *bridge) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < 2; i++) {
		if (slots[i].bridge == bridge) {
			// Preserve a useful failure for the GUI even when teardown wins the
			// race with its next tick. Cancellation isn't a playback failure.
			streambridge_state_t state;
			streambridge_state(bridge, &state);
			if (state.failed && !state.canceled && !slots[i].error_reported) {
				snprintf(last_error, sizeof(last_error), "%s", state.error);
			}
			streambridge_cancel(bridge);
			slots[i].leased = false;
			slots[i].path[0] = '\0';
			// Do not clear wanted_slot here: EOF posts an advance which can
			// already have promoted the other slot before this lease closes.
			break;
		}
	}
	pthread_mutex_unlock(&lock);
}

// The queued song a path names, for the track menu's download action.
bool ampstream_song_for(const char *path, ampapi_song_t *out) {
	int index = index_of(path);
	if (index < 0 || !queue) {
		return false;
	}
	*out = queue[index];
	return true;
}

bool ampstream_metadata(const char *path, song_metadata_t *out) {
	if (!ampstream_owns(path)) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&lock);
	int index = index_of(path);
	if (index >= 0) {
		const ampapi_song_t *track = &queue[index];
		snprintf(out->title, sizeof(out->title), "%s", track->title);
		snprintf(out->artist, sizeof(out->artist), "%s", track->artist);
		snprintf(out->album, sizeof(out->album), "%s", track->album);
		out->has_tags = true;
	}
	pthread_mutex_unlock(&lock);
	return true;
}

bool ampstream_lyrics_ttml(const char *path, char **ttml, char *error, size_t error_size) {
	if (ttml) {
		*ttml = NULL;
	}
	ampapi_song_t song;
	if (!path || !ttml || !ampstream_song_for(path, &song) || !song_play_id(&song)[0]) {
		snprintf(error, error_size, "amp_lyrics_no_track");
		return false;
	}
	ampnative_me_t me;
	memset(&me, 0, sizeof(me));
	if (!ampnative_me(&me, error, error_size)) {
		memset(&me, 0, sizeof(me));
		return false;
	}
	if (!me.authenticated) {
		memset(&me, 0, sizeof(me));
		snprintf(error, error_size, "amp_not_authenticated");
		return false;
	}
	// The lyrics endpoint answers in the account's storefront, not the
	// configured catalog one; ampapi_lyrics resolves it from the tokens.
	bool ok = ampapi_lyrics(me.dev_token, me.music_user_token, NULL, song_play_id(&song), ttml,
							error, error_size) == 0;
	memset(&me, 0, sizeof(me));
	return ok;
}

bool ampstream_take_error(char *out, size_t size) {
	pthread_mutex_lock(&lock);
	if (!last_error[0] && wanted_slot >= 0) {
		slot_t *slot = &slots[wanted_slot];
		streambridge_state_t state;
		streambridge_state(slot->bridge, &state);
		if (state.failed && !state.canceled && !slot->error_reported) {
			snprintf(last_error, sizeof(last_error), "%s", state.error);
			slot->error_reported = true;
		}
	}
	bool have = last_error[0] != '\0';
	if (have) {
		snprintf(out, size, "%s", last_error);
		last_error[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	return have;
}
