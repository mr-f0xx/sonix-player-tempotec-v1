#include "decode.h"

#include "src/system/library/cue.h"

#include "src/system/decode/growfile.h"
#include "src/system/streaming/subsonicstream.h"
#include "src/system/streaming/ampstream.h"

#include "src/system/core/utils.h"

#include "aacdec.h"
#include "alacdec.h"
#include "dsd.h"
#include "mp4.h"
#include "opusdec.h"
#include "sndfile.h"
#include "wavpackdec.h"
#include "apedec.h"
#ifndef SONIX_NO_EC3
#include "ec3/ec3dec.h"
#include "jocdec.h"
#endif

#include <fcntl.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"

#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"

#include "stb_vorbis_decl.h"

// ---------------------------------------------------------------------------
// AAC-in-MP4
//
// The container hands over one access unit at a time and the decoder gives
// back one frame of PCM for each, so the only state worth keeping is which
// access unit comes next and what is left over from the last frame the caller
// did not finish reading.
// ---------------------------------------------------------------------------

// Enough for any frame the AAC family produces (4096 for USAC), at up to eight
// channels. One allocation for as long as the file is open.
#define AAC_PCM_CAPACITY (4096 * 8)

typedef struct {
	mp4_file_t *mp4;
	aacdec_t *aac;

	uint32_t frame_index; // the next access unit to decode
	uint32_t frame_total;

	unsigned char *au; // the access unit being handed to the decoder
	uint32_t au_capacity;

	short *pcm;	   // what came out of the last one
	int pcm_frames;
	int pcm_read;

	// After a seek playback restarts a couple of access units early, because
	// the first frame or two out of a decoder that has just been cleared are
	// not yet right, and the PCM before the requested point is then dropped.
	uint64_t skip_frames;

	// Gapless: the encoder's priming at the start is never handed out, and
	// nothing past `limit` frames of music (0: no limit known). `pos` is where
	// the next frame handed out sits in the music.
	uint64_t priming;
	uint64_t limit;
	uint64_t pos;
} aac_state_t;

// ---------------------------------------------------------------------------
// ALAC-in-MP4
//
// The same container as AAC and the same shape -- one access unit in, one
// frame of PCM out -- with two differences that matter. The samples are 32-bit
// because ALAC is lossless and often 24-bit; and each frame decodes on its
// own, independent of the one before, so a seek needs no run-up.
// ---------------------------------------------------------------------------

typedef struct {
	mp4_file_t *mp4;
	alacdec_t *alac;

	uint32_t frame_index; // the next access unit to decode
	uint32_t frame_total;

	unsigned char *au;
	uint32_t au_capacity;

	int32_t *pcm; // what came out of the last one
	int pcm_capacity_frames;
	int pcm_frames;
	int pcm_read;

	uint64_t skip_frames; // how much to drop after a seek

	// Apple Music: access units arrive in the ring as [u32 length][AU]
	// records, so there is no MP4 index and no seek.
	bool buffered;
	streambridge_t *source;
	int duration;
} alac_state_t;

// ---------------------------------------------------------------------------
// AC-3 / E-AC-3 (bare syncframes)
//
// Each frame is self-describing: the header gives its byte length, sample
// rate, channel count and number of audio blocks. Walking the headers once at
// open yields the duration and, kept as a small table, a seek index. Decoding
// itself is one syncframe in, one PCM frame out.
// ---------------------------------------------------------------------------

#ifndef SONIX_NO_EC3
// AC-3/E-AC-3 inside MP4/M4A: the container is the index, and one access
// unit decodes to one syncframe's worth of PCM.
typedef struct {
	mp4_file_t *mp4;
	ec3dec_t *dec;
	uint32_t frame_index;
	uint32_t frame_total;
	unsigned char *au;
	uint32_t au_cap;
	short *pcm;
	int pcm_cap;
	int pcm_frames;
	int pcm_read;
	int frame_samples;
	uint32_t skip;
	int eac3;
	jocdec_t *joc;
	bool joc_checked;
	bool joc_drained;
} mp4ec3_state_t;

// The streaming EC-3 source: the producer writes one marker+length record per
// access unit, so the decoder reads frames rather than walking sync words.
typedef struct {
	streambridge_t *src;
	ec3dec_t *dec;
	unsigned char *au;
	uint32_t au_cap;
	double duration;
	short *pcm;
	int pcm_cap;
	int pcm_frames;
	int pcm_read;
	int eac3;
	jocdec_t *joc;
	bool joc_checked;
	bool joc_drained;
} ec3stream_state_t;

typedef struct {
	FILE *f;
	ec3dec_t *dec;

	uint32_t *frame_off; // byte offset of each syncframe, from first_offset
	uint32_t *frame_cum; // PCM samples before that frame
	uint32_t frame_count;
	uint32_t frame_cap;
	uint32_t first_offset;
	uint32_t end_offset;
	uint32_t max_frame;
	uint32_t index; // the next frame to decode
	uint32_t skip;  // samples to drop after a seek

	short *pcm;
	int pcm_frames;
	int pcm_read;
	int pcm_cap;

	unsigned char *frame;
	int sample_rate;
	int channels;
	int eac3;
	jocdec_t *joc;
	bool joc_checked;
	bool joc_drained;
} ec3_state_t;
#endif /* SONIX_NO_EC3 */

// ---------------------------------------------------------------------------
// Raw AAC (ADTS)
//
// A .aac has no container: it is the bare sequence of frames, each preceded by
// seven bytes of ADTS header giving its length, sample rate and channels. Handy
// for a radio stream, awkward for a file: no table says how long it is or where
// the second minute starts.
//
// So on open the file is walked once, header to header and decoding nothing, to
// count the frames (hence the duration) and note where a frame starts every
// ADTS_MARK_STRIDE. With that index a seek is one fseek plus a few frames of
// run-up instead of re-reading the track from the start.
//
// The duration is corrected after the first decoded frame: in HE-AAC the header
// declares the core rate and the decoder returns twice it, so only the decoder
// knows the real samples per frame (aacdec_frame_size).
// ---------------------------------------------------------------------------

#define ADTS_HEADER_BYTES 7
#define ADTS_MARK_STRIDE 32		 // one bookmark every so many frames
#define ADTS_MAX_MARKS 8192		 // ~7 hours at 1024 samples: past that, thin out
#define ADTS_SEEK_RUNUP 2		 // frames of run-up after a seek
#define ADTS_IN_CHUNK 8192		 // how much is fed to the decoder at a time
#define ADTS_PCM_CAPACITY (2048 * 8) // one HE-AAC frame, eight channels

typedef struct {
	FILE *f;
	aacdec_t *aac;

	long first_frame_at; // where the stream starts (past any ID3 tag)
	uint32_t frame_total;
	int header_rate;	 // the rate the header declares
	int header_channels;

	long *marks; // offset of frame number i * mark_stride
	int mark_count;
	int mark_stride;

	unsigned char in[ADTS_IN_CHUNK];
	int in_have;
	int in_used;

	short *pcm;
	int pcm_frames;
	int pcm_read;

	uint64_t skip_frames; // how much to drop after a seek
	bool sized;			  // duration already rescaled to the real frame size
} adts_state_t;

// The rates the ADTS index can name.
static const int ADTS_RATES[16] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
								   16000, 12000, 11025, 8000,  7350,  0,	 0,	    0};

// The ADTS half off a streaming bridge -- the Apple Music producer emits plain
// ADTS AAC into the RAM ring. The same decoder as the file path, fed from the
// bridge; no index and no seek (a live service is not rewound), the duration
// arriving with the lease instead.
typedef struct {
	streambridge_t *source;
	aacdec_t *aac;
	unsigned char in[ADTS_IN_CHUNK];
	int in_have, in_used;
	short *pcm;
	int pcm_frames, pcm_read;
	int duration; // seconds, from the lease; backs the total once it speaks
} adtsb_state_t;

static void adtsb_state_free(adtsb_state_t *s) {
	if (!s) {
		return;
	}
	aacdec_close(s->aac);
	free(s->pcm);
	free(s);
}

// Returns the frame's total length (header included) if the header is valid,
// otherwise 0.
static int adts_frame_length(const unsigned char *h) {
	if (h[0] != 0xFF || (h[1] & 0xF0) != 0xF0) {
		return 0; // no sync word
	}
	int length = (int)(((uint32_t)(h[3] & 0x03) << 11) | ((uint32_t)h[4] << 3) | ((uint32_t)h[5] >> 5));
	// A frame shorter than its own header does not exist, and neither does an
	// eight-kilobyte one: those are the two ways a random byte pretends to be
	// a header.
	if (length <= ADTS_HEADER_BYTES || length > 8192) {
		return 0;
	}
	return length;
}

static void adts_state_free(adts_state_t *s) {
	if (!s) {
		return;
	}
	aacdec_close(s->aac);
	if (s->f) {
		fclose(s->f);
	}
	free(s->marks);
	free(s->pcm);
	free(s);
}

// Skips the ID3v2 tag nearly every .aac carries in front.
static long adts_skip_id3(FILE *f) {
	unsigned char head[10];
	if (fread(head, 1, sizeof(head), f) != sizeof(head) || memcmp(head, "ID3", 3) != 0) {
		rewind(f);
		return 0;
	}
	long size = (long)(((uint32_t)(head[6] & 0x7F) << 21) | ((uint32_t)(head[7] & 0x7F) << 14) |
					   ((uint32_t)(head[8] & 0x7F) << 7) | (uint32_t)(head[9] & 0x7F));
	long at = 10 + size;
	if (size < 0 || fseek(f, at, SEEK_SET) != 0) {
		rewind(f);
		return 0;
	}
	return at;
}

// The walk over the headers. Reads in blocks and steps through memory: one
// fseek per frame on an SD card would be slower than reading the whole file.
static bool adts_scan(adts_state_t *s) {
	if (fseek(s->f, s->first_frame_at, SEEK_SET) != 0) {
		return false;
	}

	s->mark_stride = ADTS_MARK_STRIDE;
	s->mark_count = 0;
	int mark_capacity = 0;

	unsigned char buf[ADTS_IN_CHUNK];
	int have = 0;
	long frame_at = s->first_frame_at;
	uint32_t count = 0;

	for (;;) {
		if (have < ADTS_HEADER_BYTES) {
			size_t got = fread(buf + have, 1, sizeof(buf) - (size_t)have, s->f);
			have += (int)got;
			if (have < ADTS_HEADER_BYTES) {
				break; // out of file
			}
		}

		int length = adts_frame_length(buf);
		if (length == 0) {
			break; // the chain broke: what has been counted still stands
		}

		if (count == 0) {
			int index = (buf[2] >> 2) & 0x0F;
			s->header_rate = ADTS_RATES[index];
			s->header_channels = (int)(((buf[2] & 0x01) << 2) | ((buf[3] >> 6) & 0x03));
			if (s->header_rate <= 0) {
				return false; // not an AAC stream this can read
			}
		}

		// A bookmark, every so many frames.
		if ((count % (uint32_t)s->mark_stride) == 0) {
			if (s->mark_count == mark_capacity) {
				int grown = mark_capacity ? mark_capacity * 2 : 256;
				long *bigger = realloc(s->marks, (size_t)grown * sizeof(*bigger));
				if (!bigger) {
					break; // without bookmarks it still plays, it just seeks worse
				}
				s->marks = bigger;
				mark_capacity = grown;
			}
			s->marks[s->mark_count++] = frame_at;

			// A very long file must not grow the index without bound: keep
			// every second bookmark and double the stride.
			if (s->mark_count >= ADTS_MAX_MARKS) {
				for (int i = 1; i * 2 < s->mark_count; i++) {
					s->marks[i] = s->marks[i * 2];
				}
				s->mark_count = (s->mark_count + 1) / 2;
				s->mark_stride *= 2;
			}
		}

		count++;
		frame_at += length;

		if (length <= have) {
			memmove(buf, buf + length, (size_t)(have - length));
			have -= length;
		} else {
			// The frame runs past the block: jump to the next one and start
			// reading again from there.
			if (fseek(s->f, frame_at, SEEK_SET) != 0) {
				break;
			}
			have = 0;
		}
	}

	s->frame_total = count;
	return count > 0;
}

// ---------------------------------------------------------------------------
// Files that are still downloading
//
// A Qobuz track starts playing while it arrives. dr_flac and dr_mp3 can read
// through callbacks instead of from a path, and that is all it takes:
// growfile.c answers a read by waiting for the missing piece instead of
// reporting end of file as soon as it reaches the end of what is there.
//
// There are two sets of adapters only because the two libraries have two
// enumerations for the seek origin; they mean the same thing.
// ---------------------------------------------------------------------------

static size_t grow_read_flac(void *user, void *out, size_t bytes) {
	return growfile_read((growfile_t *)user, out, bytes);
}

static drflac_bool32 grow_seek_flac(void *user, int offset, drflac_seek_origin origin) {
	// DRFLAC_SEEK_END never arrives on a growing file -- the end is not
	// written yet -- and refusing it is the right answer: dr_flac falls back
	// on what it already knows.
	if (origin == DRFLAC_SEEK_END) {
		return DRFLAC_FALSE;
	}
	return growfile_seek((growfile_t *)user, (long)offset, origin == DRFLAC_SEEK_CUR ? 1 : 0) ? DRFLAC_TRUE
																							 : DRFLAC_FALSE;
}

static drflac_bool32 grow_tell_flac(void *user, drflac_int64 *cursor) {
	if (!cursor) {
		return DRFLAC_FALSE;
	}
	*cursor = growfile_tell((growfile_t *)user);
	return DRFLAC_TRUE;
}

static size_t grow_read_mp3(void *user, void *out, size_t bytes) {
	return growfile_read((growfile_t *)user, out, bytes);
}

static drmp3_bool32 grow_seek_mp3(void *user, int offset, drmp3_seek_origin origin) {
	if (origin == DRMP3_SEEK_END) {
		return DRMP3_FALSE;
	}
	return growfile_seek((growfile_t *)user, (long)offset, origin == DRMP3_SEEK_CUR ? 1 : 0) ? DRMP3_TRUE
																							: DRMP3_FALSE;
}

static drmp3_bool32 grow_tell_mp3(void *user, drmp3_int64 *cursor) {
	if (!cursor) {
		return DRMP3_FALSE;
	}
	*cursor = growfile_tell((growfile_t *)user);
	return DRMP3_TRUE;
}

static int grow_read_opus(void *user, unsigned char *out, int bytes) {
	return bytes > 0 ? (int)growfile_read((growfile_t *)user, out, (size_t)bytes) : 0;
}

static int sidecar_duration_secs(const char *filepath) {
	char tags[640];
	if (!filepath || snprintf(tags, sizeof(tags), "%s.tags", filepath) >= (int)sizeof(tags)) {
		return 0;
	}
	FILE *f = fopen(tags, "r");
	if (!f) {
		return 0;
	}
	int duration = 0;
	char line[128];
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "duration=", 9) == 0) {
			duration = atoi(line + 9);
			break;
		}
	}
	fclose(f);
	return duration > 0 ? duration : 0;
}

// ---------------------------------------------------------------------------
// The MP3 frame index
//
// Without an index, seeking inside an MP3 costs a full decode from the current
// position to the target: MP3 frames have no fixed length written anywhere, so
// dr_mp3 can only find them by reading one after another, and on this processor
// that stalls the audio thread for seconds.
//
// The index takes the decode out of that loop. The file is read once looking at
// headers only, noting where a frame begins every MP3_INDEX_SECONDS of music;
// dr_mp3 then jumps to the nearest noted point and decodes at most that much.
//
// Built on the first seek rather than at open, so playing a track straight
// through costs no extra read before the first note.
// ---------------------------------------------------------------------------

// How much music between points. Two seconds is the compromise: the run-up
// left to dr_mp3 is imperceptible, and a four-minute track costs a hundred and
// twenty entries.
#define MP3_INDEX_SECONDS 2

// The ceiling: past it, points thin out instead of multiplying. 2048 entries
// are about fifty kilobytes, held for as long as the track is open.
#define MP3_INDEX_MAX_POINTS 2048

// A cold restart does not land on the frame one would expect.
//
// An MP3 frame does not necessarily hold its own data: the bit reservoir lets
// the encoder leave part of it in earlier frames, and main_data_begin says how
// many bytes back to go for it. A freshly cleared decoder lacks those bytes and
// returns zero samples, so the caller swallows that frame uncounted. How many
// get swallowed is decidable from the headers alone (main_data_begin against
// what the previous frame leaves behind); mp3_cold_start_t does that arithmetic
// during the scan, so each point is noted on the frame the decoder really
// reaches.
//
// Hence a single frame of run-up: dr_mp3 decodes the last run-up frame into the
// output buffer instead of discarding it, and reads on from there.
#define MP3_INDEX_DISCARD 1

// The reservoir ceiling, as written in dr_mp3.
#define MP3_RESERVOIR_MAX 511

// How many frames a candidate is followed for before giving up. Three or four
// are enough in practice: as soon as one frame gets through, the reservoir is
// full and every frame after it gets through too.
#define MP3_COLD_MAX_FRAMES 32

typedef struct {
	drmp3_seek_point *points;
	drmp3_uint32 count;
	long scanned_bytes; // how much file there was when it was built
	bool failed;		// already tried and impossible: do not retry on every touch

	// Whether the bitrate is constant, found out on the first seek: -1 not yet
	// known, 0 no, 1 yes. A constant one needs no index at all -- see
	// mp3_quick_point().
	int cbr;

	// The two-point table a seek without the index binds: the start of the
	// audio and the point mp3_quick_point() worked out.
	drmp3_seek_point quick[2];

	// The index of a long file, built by a thread of its own. The playback
	// thread only looks at `done` and takes the result; see mp3_index_async().
	pthread_t thread;
	bool thread_started;
	pthread_mutex_t lock;
	bool lock_ready;
	volatile int cancel;
	bool done;						// under lock
	drmp3_seek_point *built_points; // under lock, until taken
	drmp3_uint32 built_count;
	long built_scanned;
} mp3_index_t;

struct decoder {
	decode_format_t format;
	int channels;
	int sample_rate;
	uint64_t total_pcm_frames;

	// The path, for anything that has to re-read the file on its own without
	// disturbing the decoder's position (the MP3 frame index). Wider than a
	// file path because a CUE track's path is the sheet plus "?track=NN".
	char path[600];

	// The file the frames come from: the same as `path`, except for a CUE track,
	// where it is the audio file the sheet points at. See decoder_source_span().
	char file[600];

	// The nominal bitrate of the compressed stream, in kbps: what is written
	// in the file, not what comes out of dividing bytes by seconds. 0 when the
	// format has none (the lossless ones) or the file does not say.
	int bitrate_kbps;

	mp3_index_t mp3_index;

	union {
		drmp3 mp3;
		drflac *flac;
		stb_vorbis *vorbis;
		aac_state_t *aac;
		alac_state_t *alac;
		dsd_file_t *dsd;
		sndfile_t *snd;
		opusdec_t *opus;
		wavpackdec_t *wv;
		apedec_t *ape;
		adts_state_t *adts;
		adtsb_state_t *adtsb;
#ifndef SONIX_NO_EC3
		ec3_state_t *ec3;
		mp4ec3_state_t *ec3m;
		ec3stream_state_t *ec3s;
#endif
	} impl;

	// Non-NULL when the file was still being written at open. Closed after the
	// decoder, which reads through it right up to the end.
	growfile_t *growing;
	streambridge_t *buffered; // leased RAM source, released after the codec

	// One track of a CUE sheet: a window onto a file that holds a whole disc.
	// The window is applied at this boundary rather than in each format's
	// branch, so everything above -- duration, progress, seeking, the
	// cut-short guard -- sees an ordinary track that starts at zero.
	// cue_frames is 0 when the file is played whole.
	uint64_t cue_begin;  // first frame of the track inside the file
	uint64_t cue_frames; // how many frames the track lasts
	uint64_t cue_read;   // frames handed out since the window opened
};

// ".alac" is a label, not a container.
//
// Whoever writes it means "there is ALAC in here", which names a codec and not
// a way of packing it: the same samples can sit in an MP4 (as in an ordinary
// .m4a) or in a CAF, and the converters that use this name produce either
// without saying which. So these files are identified from their first bytes
// rather than their name: "ftyp" at byte four is an MP4, "caff" at the start is
// a CAF.
//
// When the file will not even open the answer is MP4, by far the commoner case:
// this function is sometimes handed a bare name with no path (albumart.c uses
// it that way to pick a folder's cover) and there is nothing to sniff.
static decode_format_t alac_container_of(const char *filepath) {
	unsigned char head[8];
	FILE *f = fopen(filepath, "rb");
	if (!f) {
		return DECODE_FORMAT_AAC_MP4;
	}
	size_t got = fread(head, 1, sizeof(head), f);
	fclose(f);

	if (got == sizeof(head) && memcmp(head, "caff", 4) == 0) {
		return sndfile_available() ? DECODE_FORMAT_SNDFILE : DECODE_FORMAT_UNKNOWN;
	}
	return DECODE_FORMAT_AAC_MP4;
}

// Advances `f` past any leading ID3v2 tags; false only on an I/O error.
static bool past_id3(FILE *f) {
	if (fseeko(f, 0, SEEK_SET) != 0)
		return false;
	for (int tags = 0; tags < 4; tags++) {
		unsigned char h[10];
		off_t at = ftello(f);
		if (at < 0)
			return false;
		if (fread(h, 1, 10, f) != 10 || memcmp(h, "ID3", 3) != 0 || h[3] == 0xff || h[4] == 0xff || (h[6] & 0x80) ||
			(h[7] & 0x80) || (h[8] & 0x80) || (h[9] & 0x80)) {
			return fseeko(f, at, SEEK_SET) == 0;
		}
		off_t size = ((off_t)h[6] << 21) | ((off_t)h[7] << 14) | ((off_t)h[8] << 7) | h[9];
		if (h[3] >= 4 && (h[5] & 0x10))
			size += 10;
		if (fseeko(f, at + 10 + size, SEEK_SET) != 0)
			return false;
	}
	return true;
}

// Format from the file's own magic, past any leading ID3v2 tag. Returns
// UNKNOWN when the file is missing or its signature is one only the extension
// can place (an MP3 without ID3, an ADTS stream without ID3, libsndfile's
// rarer containers).
static decode_format_t sniff_format(const char *filepath) {
	FILE *f = fopen(filepath, "rb");
	if (!f)
		return DECODE_FORMAT_UNKNOWN;
	unsigned char b[36];
	size_t n = past_id3(f) ? fread(b, 1, sizeof(b), f) : 0;
	fclose(f);
	if (n < 4)
		return DECODE_FORMAT_UNKNOWN;

	if (memcmp(b, "fLaC", 4) == 0)
		return DECODE_FORMAT_FLAC;
#ifndef SONIX_NO_EC3
	if (b[0] == 0x0b && b[1] == 0x77)
		return DECODE_FORMAT_EC3;
#endif
	if (memcmp(b, "MAC ", 4) == 0)
		return DECODE_FORMAT_APE;
	if (memcmp(b, "wvpk", 4) == 0)
		return DECODE_FORMAT_WAVPACK;
	if (memcmp(b, "DSD ", 4) == 0 || memcmp(b, "FRM8", 4) == 0)
		return DECODE_FORMAT_DSD;
	if (n >= 12 && (memcmp(b, "RIFF", 4) == 0 || memcmp(b, "RF64", 4) == 0) && memcmp(b + 8, "WAVE", 4) == 0)
		return sndfile_available() ? DECODE_FORMAT_SNDFILE : DECODE_FORMAT_UNKNOWN;
	if (n >= 12 && memcmp(b, "FORM", 4) == 0 && (memcmp(b + 8, "AIFF", 4) == 0 || memcmp(b + 8, "AIFC", 4) == 0))
		return sndfile_available() ? DECODE_FORMAT_SNDFILE : DECODE_FORMAT_UNKNOWN;
	if (memcmp(b, "caff", 4) == 0)
		return alac_container_of(filepath);
	if (n >= 8 && memcmp(b + 4, "ftyp", 4) == 0)
		return DECODE_FORMAT_AAC_MP4;
	if (n >= 36 && memcmp(b, "OggS", 4) == 0) {
		uint8_t segs = b[26];
		size_t pkt = 27 + (size_t)segs;
		if (pkt + 8 <= n && memcmp(b + pkt, "OpusHead", 8) == 0)
			return DECODE_FORMAT_OPUS;
		if (pkt + 7 <= n && memcmp(b + pkt, "\x01vorbis", 7) == 0)
			return DECODE_FORMAT_OGG_VORBIS;
		// More segments than fit in `b`; read the packet start explicitly.
		FILE *g = fopen(filepath, "rb");
		if (g) {
			unsigned char p[8];
			bool opus = past_id3(g) && fseeko(g, (off_t)pkt, SEEK_CUR) == 0 && fread(p, 1, 8, g) == 8 &&
						memcmp(p, "OpusHead", 8) == 0;
			fclose(g);
			return opus ? DECODE_FORMAT_OPUS : DECODE_FORMAT_OGG_VORBIS;
		}
	}
	return DECODE_FORMAT_UNKNOWN;
}

// ---------------------------------------------------------------------------
// AC-3 / E-AC-3
// ---------------------------------------------------------------------------

#ifndef SONIX_NO_EC3
#define EC3_MAX_FRAMES 4000000u // ~36 hours of 32 ms frames; bounds the index
#define EC3_HEADER_BYTES 64

static void ec3_state_free(ec3_state_t *s) {
	if (!s)
		return;
	if (s->joc)
		jocdec_close(s->joc);
	if (s->dec)
		ec3dec_close(s->dec);
	if (s->f)
		fclose(s->f);
	free(s->frame_off);
	free(s->frame_cum);
	free(s->pcm);
	free(s->frame);
	free(s);
}

// Reads one header at `off` and, if it is a syncframe, appends it to the index.
// Returns the next offset to try, or 0 when the scan is over.
static uint32_t ec3_scan_one(ec3_state_t *s, uint32_t off, uint32_t total, int *first) {
	unsigned char head[EC3_HEADER_BYTES];
	if (off + 8 > total)
		return 0;
	if (fseeko(s->f, (off_t)s->first_offset + off, SEEK_SET) != 0)
		return 0;
	size_t got = fread(head, 1, sizeof(head), s->f);
	if (got < 8)
		return 0;

	// The scan is only ever here on a misalignment: step to the next sync word.
	if (head[0] != 0x0b || head[1] != 0x77) {
		for (size_t i = 1; i + 1 < got; i++) {
			if (head[i] == 0x0b && head[i + 1] == 0x77)
				return off + (uint32_t)i;
		}
		return off + 1;
	}

	ec3_info_t info;
	if (ec3dec_probe(head, (int)got, &info) != 0)
		return off + 1;

	if (*first) {
		*first = 0;
		s->eac3 = info.eac3;
		s->sample_rate = info.sample_rate;
		s->channels = info.channels;
	}
	if (s->frame_count >= EC3_MAX_FRAMES)
		return 0;
	if (s->frame_count == s->frame_cap) {
		uint32_t cap = s->frame_cap ? s->frame_cap * 2 : 1024;
		if (cap > EC3_MAX_FRAMES)
			cap = EC3_MAX_FRAMES;
		uint32_t *off2 = realloc(s->frame_off, (size_t)cap * sizeof(*off2));
		if (!off2)
			return 0;
		s->frame_off = off2;
		uint32_t *cum2 = realloc(s->frame_cum, (size_t)cap * sizeof(*cum2));
		if (!cum2)
			return 0;
		s->frame_cum = cum2;
		s->frame_cap = cap;
	}
	uint64_t total_before = s->frame_count ? (uint64_t)s->frame_cum[s->frame_count - 1] : 0;
	uint64_t cum = total_before + (uint64_t)info.samples;
	if (cum > UINT32_MAX)
		return 0; // beyond the index's reach; stop here rather than wrap
	s->frame_off[s->frame_count] = off;
	s->frame_cum[s->frame_count] = (uint32_t)cum;
	s->frame_count++;
	if ((uint32_t)info.frame_bytes > s->max_frame)
		s->max_frame = (uint32_t)info.frame_bytes;
	if (off > UINT32_MAX - (uint32_t)info.frame_bytes)
		return 0;
	return off + (uint32_t)info.frame_bytes;
}

static bool ec3_open_state(decoder_t *dec, const char *filepath) {
	ec3_state_t *s = calloc(1, sizeof(*s));
	if (!s)
		return false;
	s->f = fopen(filepath, "rb");
	if (!s->f || !past_id3(s->f)) {
		ec3_state_free(s);
		return false;
	}
	off_t first = ftello(s->f);
	if (first < 0 || fseeko(s->f, 0, SEEK_END) != 0) {
		ec3_state_free(s);
		return false;
	}
	off_t end = ftello(s->f);
	if (end <= first || (uint64_t)(end - first) > UINT32_MAX) {
		ec3_state_free(s);
		return false;
	}
	s->first_offset = (uint32_t)first;
	s->end_offset = (uint32_t)(end - first);

	uint32_t off = 0;
	int first_frame = 1;
	unsigned guard = 0;
	while (off + 8 <= s->end_offset) {
		uint32_t next = ec3_scan_one(s, off, s->end_offset, &first_frame);
		if (next == 0 || next <= off || ++guard > EC3_MAX_FRAMES)
			break;
		off = next;
	}
	if (s->frame_count == 0 || s->sample_rate <= 0 || s->channels <= 0) {
		ec3_state_free(s);
		return false;
	}
	s->dec = ec3dec_open(s->eac3);
	if (!s->dec) {
		ec3_state_free(s);
		return false;
	}
	s->frame = malloc(s->max_frame ? s->max_frame : 4096);
	if (!s->frame) {
		ec3_state_free(s);
		return false;
	}
	dec->impl.ec3 = s;
	dec->channels = s->channels > 2 ? 2 : s->channels;
	dec->sample_rate = s->sample_rate;
	dec->total_pcm_frames = s->frame_cum[s->frame_count - 1];
	return true;
}

// Decodes until PCM is available or the stream ends. Frames that fail (a
// damaged syncframe) are stepped over, as the decoder itself would.
// Tries OpenJOC on the first access unit of an EC-3 stream and feeds that
// unit when it decodes. A build without OpenJOC, an ordinary AC-3/E-AC-3
// carrier, or a JOC profile OpenJOC refuses all return NULL, leaving the
// FFmpeg front end to take the same AU and the rest of the stream.
static jocdec_t *ec3_joc_open_for(decoder_t *dec, const unsigned char *au, int len) {
	if (!jocdec_available() || !au || len <= 0) {
		return NULL;
	}
	if (!joc_probe_au(au, (size_t)len)) {
		return NULL;
	}
	jocdec_t *joc = jocdec_open();
	if (!joc) {
		return NULL;
	}
	if (!jocdec_send(joc, au, (size_t)len)) {
		jocdec_close(joc);
		return NULL;
	}
	dec->channels = 2;
	int sr = jocdec_sample_rate(joc);
	if (dec->sample_rate <= 0 && sr > 0) {
		dec->sample_rate = sr;
	}
	return joc;
}

// Pulls one block of stereo PCM from the JOC queue into the state's shared
// short buffer. The buffer holds 2 channels; pcm_cap counts samples.
static bool joc_pull_pcm(jocdec_t *joc, short **pcm, int *pcm_cap, int *pcm_frames) {
	const int want = 2048;
	if (*pcm_cap < want * 2) {
		short *grown = realloc(*pcm, (size_t)want * 2 * sizeof(short));
		if (!grown)
			return false;
		*pcm = grown;
		*pcm_cap = want * 2;
	}
	int got = jocdec_read(joc, *pcm, want);
	if (got <= 0)
		return false;
	*pcm_frames = got;
	return true;
}

// The stereo fold-down of one decoded E-AC-3 frame. The device's output is
// two channels, so a 5.1/7.1 frame is mixed here with the standard Dolby
// coefficients -- centre and surrounds at -3 dB, LFE left out -- instead of
// being handed to ALSA as six channels it cannot route. Mono stays mono and
// stereo is copied, so the caller's channel count is the return value.
static int ec3_mix_to_s16(const int16_t *pcm, int channels, int frames, const int plan[9], short *out) {
	if (!pcm || !out || channels <= 0 || frames <= 0) {
		return 0;
	}
	int fl = plan[0], fr = plan[1], fc = plan[2], bl = plan[4], br = plan[5],
		sl = plan[6], sr = plan[7], bc = plan[8];
	if (channels <= 2 || fl < 0 || fr < 0) {
		int total = channels * frames;
		for (int i = 0; i < total; i++) {
			out[i] = pcm[i];
		}
		return channels;
	}
	const int k = 181; // 0.70703125 * 256, -3 dB
	for (int i = 0; i < frames; i++) {
		const int16_t *f = pcm + (size_t)i * channels;
		int32_t l = f[fl];
		int32_t r = f[fr];
		if (fc >= 0) {
			int32_t c = (f[fc] * k) >> 8;
			l += c;
			r += c;
		}
		if (bl >= 0) {
			l += (f[bl] * k) >> 8;
		}
		if (br >= 0) {
			r += (f[br] * k) >> 8;
		}
		if (sl >= 0) {
			l += (f[sl] * k) >> 8;
		}
		if (sr >= 0) {
			r += (f[sr] * k) >> 8;
		}
		if (bc >= 0) {
			int32_t c = (f[bc] * k) >> 8;
			l += c;
			r += c;
		}
		// Half gain leaves headroom for the sum; the clamp catches the rest.
		l >>= 1;
		r >>= 1;
		if (l > 32767) {
			l = 32767;
		} else if (l < -32768) {
			l = -32768;
		}
		if (r > 32767) {
			r = 32767;
		} else if (r < -32768) {
			r = -32768;
		}
		out[i * 2] = (short)l;
		out[i * 2 + 1] = (short)r;
	}
	return 2;
}

static bool ec3_fill(decoder_t *dec) {
	ec3_state_t *s = dec->impl.ec3;
	for (;;) {
		if (s->joc) {
			if (joc_pull_pcm(s->joc, &s->pcm, &s->pcm_cap, &s->pcm_frames)) {
				s->pcm_read = 0;
				if (s->skip) {
					uint32_t drop = s->skip < (uint32_t)s->pcm_frames ? s->skip : (uint32_t)s->pcm_frames;
					s->pcm_read = (int)drop;
					s->skip -= drop;
				}
				if (s->pcm_read < s->pcm_frames)
					return true;
				continue;
			}
			if (s->joc_drained)
				return false;
		}
		if (s->index >= s->frame_count) {
			if (s->joc && !s->joc_drained) {
				s->joc_drained = true;
				jocdec_drain(s->joc);
				continue;
			}
			return false;
		}
		uint32_t at = s->frame_off[s->index];
		uint32_t next = s->index + 1 < s->frame_count ? s->frame_off[s->index + 1] : s->end_offset;
		s->index++;
		if (next <= at || next - at > s->max_frame + 16)
			continue;
		int len = (int)(next - at);
		if (fseeko(s->f, (off_t)s->first_offset + at, SEEK_SET) != 0 ||
			fread(s->frame, 1, (size_t)len, s->f) != (size_t)len)
			continue;

		if (!s->joc_checked) {
			s->joc_checked = true;
			s->joc = ec3_joc_open_for(dec, s->frame, len);
			if (s->joc) {
				continue; // first AU already queued inside OpenJOC
			}
		}
		if (s->joc) {
			if (!jocdec_send(s->joc, s->frame, len))
				return false;
			continue;
		}

		const int16_t *pcm = NULL;
		int ch = 0, rate = 0, frames = 0;
		if (ec3dec_decode(s->dec, s->frame, len, &pcm, &ch, &rate, &frames) < 0 || !pcm || ch <= 0 ||
			frames <= 0)
			continue;
		int plan[9];
		ec3dec_plan(s->dec, plan);
		int out_ch = (ch > 2 && plan[0] >= 0 && plan[1] >= 0) ? 2 : ch;
		if (out_ch != dec->channels || (rate > 0 && rate != dec->sample_rate))
			continue; // a format change mid-file: not something to paper over
		int need = out_ch * frames;
		if (need > s->pcm_cap) {
			short *p = realloc(s->pcm, (size_t)need * sizeof(short));
			if (!p)
				return false;
			s->pcm = p;
			s->pcm_cap = need;
		}
		ec3_mix_to_s16(pcm, ch, frames, plan, s->pcm);
		s->pcm_frames = frames;
		s->pcm_read = 0;

		// A seek lands on a frame boundary and asks for the samples after it
		// to be dropped (the frames before were decoded only to prime the
		// overlap).
		if (s->skip) {
			uint32_t drop = s->skip < (uint32_t)frames ? s->skip : (uint32_t)frames;
			s->pcm_read = (int)drop;
			s->skip -= drop;
		}
		if (s->pcm_read < s->pcm_frames)
			return true;
	}
}

static void mp4ec3_state_free(mp4ec3_state_t *s) {
	if (!s)
		return;
	if (s->joc)
		jocdec_close(s->joc);
	if (s->dec)
		ec3dec_close(s->dec);
	if (s->mp4)
		mp4_close(s->mp4);
	free(s->au);
	free(s->pcm);
	free(s);
}

static void ec3stream_state_free(ec3stream_state_t *s) {
	if (!s)
		return;
	if (s->joc)
		jocdec_close(s->joc);
	if (s->dec)
		ec3dec_close(s->dec);
	free(s->au);
	free(s->pcm);
	free(s);
}

static bool ec3stream_fill(decoder_t *dec) {
	ec3stream_state_t *s = dec->impl.ec3s;
	for (;;) {
		if (s->joc) {
			if (joc_pull_pcm(s->joc, &s->pcm, &s->pcm_cap, &s->pcm_frames)) {
				s->pcm_read = 0;
				return true;
			}
			if (s->joc_drained)
				return false;
		}
		unsigned char lb[4];
		size_t got = 0;
		while (got < 4) {
			size_t n = streambridge_read(s->src, lb + got, 4 - got);
			if (!n) {
				if (s->joc && !s->joc_drained) {
					s->joc_drained = true;
					jocdec_drain(s->joc);
					goto next_loop;
				}
				return false;
			}
			got += n;
		}
		uint32_t len = ((uint32_t)lb[0] << 24) | ((uint32_t)lb[1] << 16) |
			       ((uint32_t)lb[2] << 8) | (uint32_t)lb[3];
		if (!(len & 0x80000000u))
			return false; // not a marker record: the framing is lost
		len &= 0x7fffffffu;
		if (len == 0 || len > 1024u * 1024u)
			return false;
		if (len > s->au_cap) {
			unsigned char *grown = realloc(s->au, len);
			if (!grown)
				return false;
			s->au = grown;
			s->au_cap = len;
		}
		got = 0;
		while (got < len) {
			size_t n = streambridge_read(s->src, s->au + got, len - got);
			if (!n) {
				if (s->joc && !s->joc_drained) {
					s->joc_drained = true;
					jocdec_drain(s->joc);
					goto next_loop;
				}
				return false;
			}
			got += n;
		}

		if (!s->joc_checked) {
			s->joc_checked = true;
			s->joc = ec3_joc_open_for(dec, s->au, (int)len);
			if (s->joc) {
				goto next_loop; // first AU already queued inside OpenJOC
			}
		}
		if (s->joc) {
			if (!jocdec_send(s->joc, s->au, len))
				return false;
			goto next_loop;
		}

		const int16_t *pcm = NULL;
		int ch = 0, rate = 0, frames = 0;
		if (ec3dec_decode(s->dec, s->au, (int)len, &pcm, &ch, &rate, &frames) < 0 ||
		    !pcm || frames <= 0)
			continue;
		int plan[9];
		ec3dec_plan(s->dec, plan);
		int out_ch = (ch > 2 && plan[0] >= 0 && plan[1] >= 0) ? 2 : ch;
		if (dec->channels <= 0) {
			dec->channels = out_ch;
		}
		if (dec->sample_rate <= 0) {
			dec->sample_rate = rate;
		}
		if (!dec->total_pcm_frames && s->duration > 0 && rate > 0)
			dec->total_pcm_frames = (uint64_t)(s->duration * rate);
		int need = out_ch * frames;
		if (need > s->pcm_cap) {
			short *p = realloc(s->pcm, (size_t)need * sizeof(short));
			if (!p)
				return false;
			s->pcm = p;
			s->pcm_cap = need;
		}
		ec3_mix_to_s16(pcm, ch, frames, plan, s->pcm);
		s->pcm_frames = frames;
		s->pcm_read = 0;
		return true;
	next_loop:
		;
	}
}

// One MP4 sample is one syncframe. The container's sample table is the index,
// so unlike the bare stream there is no byte walking here.
static bool mp4ec3_fill(decoder_t *dec) {
	mp4ec3_state_t *s = dec->impl.ec3m;
	for (;;) {
		if (s->joc) {
			if (joc_pull_pcm(s->joc, &s->pcm, &s->pcm_cap, &s->pcm_frames)) {
				s->pcm_read = 0;
				if (s->skip) {
					uint32_t drop = s->skip < (uint32_t)s->pcm_frames ? s->skip : (uint32_t)s->pcm_frames;
					s->pcm_read = (int)drop;
					s->skip -= drop;
				}
				if (s->pcm_read < s->pcm_frames)
					return true;
				continue;
			}
			if (s->joc_drained)
				return false;
		}
		if (s->frame_index >= s->frame_total) {
			if (s->joc && !s->joc_drained) {
				s->joc_drained = true;
				jocdec_drain(s->joc);
				continue;
			}
			return false;
		}
		int n = mp4_read_audio_frame(s->mp4, s->frame_index, s->au, s->au_cap);
		if (n < 0) {
			uint32_t need = (uint32_t)(-n) + 64;
			unsigned char *grown = realloc(s->au, need);
			if (!grown)
				return false;
			s->au = grown;
			s->au_cap = need;
			continue;
		}
		s->frame_index++;
		if (n <= 0)
			continue;

		if (!s->joc_checked) {
			s->joc_checked = true;
			s->joc = ec3_joc_open_for(dec, s->au, n);
			if (s->joc) {
				continue; // first AU already queued inside OpenJOC
			}
		}
		if (s->joc) {
			if (!jocdec_send(s->joc, s->au, (size_t)n))
				return false;
			continue;
		}

		const int16_t *pcm = NULL;
		int ch = 0, rate = 0, frames = 0;
		if (ec3dec_decode(s->dec, s->au, n, &pcm, &ch, &rate, &frames) < 0 || !pcm ||
			frames <= 0)
			continue;
		int plan[9];
		ec3dec_plan(s->dec, plan);
		int out_ch = (ch > 2 && plan[0] >= 0 && plan[1] >= 0) ? 2 : ch;
		if (out_ch != dec->channels)
			continue;
		int need = out_ch * frames;
		if (need > s->pcm_cap) {
			short *p = realloc(s->pcm, (size_t)need * sizeof(short));
			if (!p)
				return false;
			s->pcm = p;
			s->pcm_cap = need;
		}
		ec3_mix_to_s16(pcm, ch, frames, plan, s->pcm);
		s->pcm_frames = frames;
		s->pcm_read = 0;
		if (s->skip) {
			uint32_t drop = s->skip < (uint32_t)frames ? s->skip : (uint32_t)frames;
			s->pcm_read = (int)drop;
			s->skip -= drop;
		}
		if (s->pcm_read < s->pcm_frames)
			return true;
	}
}
#endif /* SONIX_NO_EC3 */

static decode_format_t format_by_name(const char *filepath) {
	if (has_extension(filepath, ".mp3"))
		return DECODE_FORMAT_MP3;
	if (has_extension(filepath, ".alac"))
		return alac_container_of(filepath);
	if (has_extension(filepath, ".flac"))
		return DECODE_FORMAT_FLAC;
	if (has_extension(filepath, ".ogg") || has_extension(filepath, ".oga"))
		return DECODE_FORMAT_OGG_VORBIS;
	if (has_extension(filepath, ".m4b") || has_extension(filepath, ".m4a") || has_extension(filepath, ".mp4") ||
		has_extension(filepath, ".m4v"))
		return DECODE_FORMAT_AAC_MP4;
	if (has_extension(filepath, ".dsf") || has_extension(filepath, ".dff"))
		return DECODE_FORMAT_DSD;
	if (has_extension(filepath, ".opus"))
		return DECODE_FORMAT_OPUS;
	if (has_extension(filepath, ".wv"))
		return DECODE_FORMAT_WAVPACK;
	if (has_extension(filepath, ".ape"))
		return DECODE_FORMAT_APE;
#ifndef SONIX_NO_EC3
	if (has_extension(filepath, ".ac3") || has_extension(filepath, ".eac3") || has_extension(filepath, ".ec3"))
		return DECODE_FORMAT_EC3;
#endif
	if (has_extension(filepath, ".aac"))
		return DECODE_FORMAT_AAC_ADTS;
	// Last, and only if the library is really there: an unplayable extension
	// should stay unknown rather than become a file that fails to open.
	if (sndfile_handles(filepath) && sndfile_available())
		return DECODE_FORMAT_SNDFILE;
	return DECODE_FORMAT_UNKNOWN;
}

decode_format_t decode_detect_format(const char *filepath) {
	if (!filepath)
		return DECODE_FORMAT_UNKNOWN;
	// A track of a CUE sheet is named by the sheet; what decides the format is
	// the audio file the sheet points at.
	char sheet[512];
	int track = cue_split_path(filepath, sheet, sizeof(sheet));
	if (track > 0) {
		// About eighty kilobytes, and this function calls itself once.
		cue_sheet_t *cue = malloc(sizeof(*cue));
		if (!cue) {
			return DECODE_FORMAT_UNKNOWN;
		}
		if (!cue_parse(sheet, cue) || track > cue->track_count) {
			free(cue);
			return DECODE_FORMAT_UNKNOWN;
		}
		decode_format_t inner = decode_detect_format(cue->tracks[track - 1].audio_path);
		free(cue);
		// A disc ripped to one .wav is the common case, and plain WAV has its
		// own path in audio.c rather than a decoder. That path plays a file
		// whole, which is the opposite of what a sheet asks for, so the track
		// goes to libsndfile instead -- it reads WAV, and it is a decoder, so
		// the window below applies to it like any other.
		if (inner == DECODE_FORMAT_UNKNOWN && sndfile_available()) {
			inner = DECODE_FORMAT_SNDFILE;
		}
		return inner;
	}

	decode_format_t named = format_by_name(filepath);
	// A bare name ("a.mp3") or an extension outside our list stays with the
	// extension rule; a real path gets checked against its magic so an .m4a
	// renamed .mp3 or an Opus inside .ogg goes to the decoder that can play it.
	if (named == DECODE_FORMAT_UNKNOWN || named == DECODE_FORMAT_SNDFILE || has_extension(filepath, ".alac") ||
		!strchr(filepath, '/') || subsonicstream_owns(filepath) || ampstream_owns(filepath)) {
		return named;
	}
	decode_format_t sniffed = sniff_format(filepath);
	return sniffed != DECODE_FORMAT_UNKNOWN ? sniffed : named;
}

// Feeds bytes to the decoder until a frame of PCM comes out.
static bool adts_fill(decoder_t *dec) {
	adts_state_t *s = dec->impl.adts;

	for (;;) {
		// First take whatever the decoder is already holding.
		int frames = aacdec_pull(s->aac, s->pcm, ADTS_PCM_CAPACITY);
		if (frames > 0) {
			if (dec->channels <= 0) {
				dec->channels = aacdec_channels(s->aac);
				dec->sample_rate = aacdec_sample_rate(s->aac);
			}
			// The duration, recomputed once from what the decoder really
			// produces: HE-AAC gives 2048 samples per frame, not 1024, at
			// twice the declared rate.
			if (!s->sized) {
				int per_frame = aacdec_frame_size(s->aac);
				if (per_frame > 0) {
					dec->total_pcm_frames = (uint64_t)s->frame_total * (uint64_t)per_frame;
				}
				s->sized = true;
			}

			s->pcm_frames = frames;
			s->pcm_read = 0;

			if (s->skip_frames) {
				int drop = (s->skip_frames > (uint64_t)frames) ? frames : (int)s->skip_frames;
				s->pcm_read = drop;
				s->skip_frames -= (uint64_t)drop;
				if (s->pcm_read >= s->pcm_frames) {
					continue;
				}
			}
			return true;
		}

		// Nothing held: feed it more.
		if (s->in_used >= s->in_have) {
			size_t got = fread(s->in, 1, sizeof(s->in), s->f);
			if (got == 0) {
				return false; // end of file
			}
			s->in_have = (int)got;
			s->in_used = 0;
		}

		int taken = aacdec_fill(s->aac, s->in + s->in_used, s->in_have - s->in_used);
		if (taken <= 0) {
			return false; // the decoder refused: no way forward
		}
		s->in_used += taken;
	}
}

static bool adtsb_fill(decoder_t *dec) {
	adtsb_state_t *s = dec->impl.adtsb;

	for (;;) {
		int frames = aacdec_pull(s->aac, s->pcm, ADTS_PCM_CAPACITY);
		if (frames > 0) {
			if (dec->channels <= 0) {
				dec->channels = aacdec_channels(s->aac);
				dec->sample_rate = aacdec_sample_rate(s->aac);
			}
			// The lease's duration is the only clock the stream carries;
			// settle the total once the decoder has named its rate.
			if (!dec->total_pcm_frames && s->duration > 0 && dec->sample_rate > 0) {
				dec->total_pcm_frames = (uint64_t)s->duration * (uint64_t)dec->sample_rate;
			}
			s->pcm_frames = frames;
			s->pcm_read = 0;
			return true;
		}
		if (s->in_used >= s->in_have) {
			size_t got = streambridge_read(s->source, s->in, sizeof(s->in));
			if (got == 0) {
				return false; // the stream ended
			}
			s->in_have = (int)got;
			s->in_used = 0;
		}
		int taken = aacdec_fill(s->aac, s->in + s->in_used, s->in_have - s->in_used);
		if (taken <= 0) {
			return false;
		}
		s->in_used += taken;
	}
}

static void aac_state_free(aac_state_t *s) {
	if (!s)
		return;
	aacdec_close(s->aac);
	mp4_close(s->mp4);
	free(s->au);
	free(s->pcm);
	free(s);
}

// Pulls the next access unit out of the container and pushes it through the
// decoder. Returns false at the end of the file (or on a container error, which
// for a book means the same thing: stop).
static bool aac_fill(decoder_t *dec) {
	aac_state_t *s = dec->impl.aac;

	while (s->frame_index < s->frame_total) {
		int len = mp4_read_audio_frame(s->mp4, s->frame_index, s->au, s->au_capacity);
		if (len < 0) {
			// The buffer was too small; the container said exactly how small,
			// so grow once and take the same frame again.
			uint32_t want = (uint32_t)(-len) + 256;
			unsigned char *grown = realloc(s->au, want);
			if (!grown)
				return false;
			s->au = grown;
			s->au_capacity = want;
			continue;
		}
		if (len == 0)
			return false;

		s->frame_index++;
		int frames = aacdec_decode(s->aac, s->au, len, s->pcm, AAC_PCM_CAPACITY);
		if (frames < 0)
			return false;
		if (frames == 0)
			continue; // the decoder is still priming

		if (dec->channels <= 0) {
			dec->channels = aacdec_channels(s->aac);
			dec->sample_rate = aacdec_sample_rate(s->aac);
		}

		s->pcm_frames = frames;
		s->pcm_read = 0;

		if (s->skip_frames) {
			int drop = (s->skip_frames > (uint64_t)frames) ? frames : (int)s->skip_frames;
			s->pcm_read = drop;
			s->skip_frames -= (uint64_t)drop;
			if (s->pcm_read >= s->pcm_frames)
				continue;
		}
		return true;
	}
	return false;
}

static void alac_state_free(alac_state_t *s) {
	if (!s)
		return;
	alacdec_close(s->alac);
	mp4_close(s->mp4);
	free(s->au);
	free(s->pcm);
	free(s);
}

// Like aac_fill(), without the priming: an ALAC frame does not depend on the
// one before, so the first frame out is already good.
static bool alac_fill(decoder_t *dec) {
	alac_state_t *s = dec->impl.alac;

	if (s->buffered) {
		for (;;) {
			unsigned char lb[4];
			size_t got = 0;
			while (got < 4) {
				size_t n = streambridge_read(s->source, lb + got, 4 - got);
				if (!n) {
					return false;
				}
				got += n;
			}
			uint32_t len = ((uint32_t)lb[0] << 24) | ((uint32_t)lb[1] << 16) |
						   ((uint32_t)lb[2] << 8) | (uint32_t)lb[3];
			if (len == 0 || len > 1024u * 1024u) {
				return false;
			}
			if ((uint32_t)s->au_capacity < len) {
				unsigned char *grown = realloc(s->au, len);
				if (!grown) {
					return false;
				}
				s->au = grown;
				s->au_capacity = len;
			}
			got = 0;
			while (got < len) {
				size_t n = streambridge_read(s->source, s->au + got, len - got);
				if (!n) {
					return false;
				}
				got += n;
			}
			int frames = alacdec_decode(s->alac, s->au, (int)len, s->pcm, s->pcm_capacity_frames);
			if (frames <= 0) {
				continue; // an unreadable record is skipped, not fatal
			}
			if (dec->channels <= 0) {
				dec->channels = alacdec_channels(s->alac);
				dec->sample_rate = alacdec_sample_rate(s->alac);
			}
			if (!dec->total_pcm_frames && s->duration > 0 && dec->sample_rate > 0) {
				dec->total_pcm_frames = (uint64_t)s->duration * (uint64_t)dec->sample_rate;
			}
			s->pcm_frames = frames;
			s->pcm_read = 0;
			return true;
		}
	}

	while (s->frame_index < s->frame_total) {
		int len = mp4_read_audio_frame(s->mp4, s->frame_index, s->au, s->au_capacity);
		if (len < 0) {
			uint32_t want = (uint32_t)(-len) + 256;
			unsigned char *grown = realloc(s->au, want);
			if (!grown)
				return false;
			s->au = grown;
			s->au_capacity = want;
			continue;
		}
		if (len == 0)
			return false;

		s->frame_index++;
		int frames = alacdec_decode(s->alac, s->au, len, s->pcm, s->pcm_capacity_frames);
		if (frames <= 0)
			continue; // empty or unreadable frame: carry on

		s->pcm_frames = frames;
		s->pcm_read = 0;

		if (s->skip_frames) {
			int drop = (s->skip_frames > (uint64_t)frames) ? frames : (int)s->skip_frames;
			s->pcm_read = drop;
			s->skip_frames -= (uint64_t)drop;
			if (s->pcm_read >= s->pcm_frames)
				continue;
		}
		return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
// The MP3 frame index (see the comment above mp3_index_t)
// ---------------------------------------------------------------------------

// How many bytes of the file can be read right now. For an ordinary file its
// size; for one still downloading, how far it has got -- past that there is
// nothing, and reading it would mean waiting.
static long mp3_available_bytes(decoder_t *dec) {
	if (dec->growing) {
		long done = 0, total = 0;
		if (growfile_span(dec->growing, &done, &total) && total > 0) {
			return done;
		}
	}
	FILE *f = fopen(dec->path, "rb");
	if (!f) {
		return 0;
	}
	long size = 0;
	if (fseek(f, 0, SEEK_END) == 0) {
		size = ftell(f);
	}
	fclose(f);
	return size > 0 ? size : 0;
}

// A sliding window over the file, to avoid one fseek+fread of four bytes per
// frame: that is nine thousand pairs of calls on a four-minute track, and the
// library has no way to know the next jump nearly always lands inside the
// buffer it already holds.
typedef struct {
	FILE *f;
	unsigned char buf[64 * 1024];
	long at;	// file position of the buffer's first byte
	size_t len; // how many valid bytes it holds

	// Whether what has been read goes back out of the page cache behind the
	// window. A mix of two hours is three hundred megabytes read in one pass,
	// on a device with sixty-four of RAM: kept in the cache, it pushes out the
	// player's own code, and the playback thread then waits on the card for
	// its next instruction.
	bool drop_cache;
	long dropped; // everything before this has been given back
} mp3_window_t;

#define MP3_DROP_EVERY (1024 * 1024)

// Returns a pointer to the `want` bytes starting at `pos`, or NULL when they
// are not there (end of file, or end of what has been downloaded).
static const unsigned char *mp3_window_at(mp3_window_t *w, long pos, size_t want, long avail) {
	if (want > sizeof(w->buf) || pos < 0 || pos + (long)want > avail) {
		return NULL;
	}
	if (pos < w->at || pos + (long)want > w->at + (long)w->len) {
		if (fseek(w->f, pos, SEEK_SET) != 0) {
			return NULL;
		}
		size_t room = sizeof(w->buf);
		if ((long)room > avail - pos) {
			room = (size_t)(avail - pos);
		}
		w->len = fread(w->buf, 1, room, w->f);
		w->at = pos;
		if (w->drop_cache && pos - w->dropped >= MP3_DROP_EVERY) {
			posix_fadvise(fileno(w->f), (off_t)w->dropped, (off_t)(pos - w->dropped), POSIX_FADV_DONTNEED);
			w->dropped = pos;
		}
		if (w->len < want) {
			return NULL;
		}
	}
	return w->buf + (pos - w->at);
}

// What this frame asks of the reservoir (main_data_begin) and what it leaves
// behind. All of it is in the header and the side info that follows -- no
// decoding.
//
// main_data_begin is the first bits of the side info, which starts right after
// the header (plus two CRC bytes when present): nine bits on MPEG1, eight on
// the other versions.
static void mp3_reservoir_needs(const unsigned char *h, int frame_bytes, int *wants, int *leaves) {
	*wants = 0;
	*leaves = 0;

	// The reservoir exists only in Layer III. The layer bits read 3 for I,
	// 2 for II, 1 for III: the other two layers are self-contained.
	if (DRMP3_HDR_GET_LAYER(h) != 1) {
		*leaves = MP3_RESERVOIR_MAX;
		return;
	}

	int crc = DRMP3_HDR_IS_CRC(h) ? 2 : 0;
	int side = DRMP3_HDR_TEST_MPEG1(h) ? (DRMP3_HDR_IS_MONO(h) ? 17 : 32) : (DRMP3_HDR_IS_MONO(h) ? 9 : 17);
	int off = 4 + crc;

	*wants = DRMP3_HDR_TEST_MPEG1(h) ? ((h[off] << 1) | (h[off + 1] >> 7)) : h[off];
	*leaves = frame_bytes - 4 - crc - side;
	if (*leaves < 0) {
		*leaves = 0;
	}
}

// The arithmetic of a cold restart from a given frame.
typedef struct {
	bool pending;  // a candidate is being followed
	long byte_pos; // where the candidate starts
	int reserv;	   // what is in the reservoir, following minimp3's own rules
	int walked;	   // how many frames have been looked at
} mp3_cold_start_t;

static void mp3_index_free(mp3_index_t *ix) {
	free(ix->points);
	ix->points = NULL;
	ix->count = 0;
	ix->scanned_bytes = 0;
}

// What a scan of the headers needs to know about the stream, and where it is.
typedef struct {
	mp3_window_t *w;
	long avail;				 // how far the file can be read
	unsigned char first[4];	 // the first header, which every other one must match
	uint64_t delay;			 // the encoder's priming samples, as dr_mp3 counts them
	uint64_t spacing;		 // samples between points
	volatile int *cancel;	 // NULL, or set from another thread to stop
	long pos;				 // where the next header is
	uint64_t pcm;			 // samples from the start of the audio to `pos`
} mp3_scan_t;

// Walks the headers from sc->pos, noting a point every sc->spacing samples from
// `next_target` on, until `max` points are noted, the file runs out or the scan
// is cancelled. Returns how many were noted; sc->pos and sc->pcm are left where
// it stopped.
static drmp3_uint32 mp3_scan(mp3_scan_t *sc, uint64_t next_target, drmp3_seek_point *pts, drmp3_uint32 max) {
	drmp3_uint32 count = 0;
	mp3_cold_start_t cold = {0};
	long pos = sc->pos;
	uint64_t pcm = sc->pcm;

	while (count < max && !(sc->cancel && *sc->cancel)) {
		// Eight bytes, not four: besides the header this needs the start of the
		// side info, where main_data_begin decides whether a restart from this
		// frame is possible.
		const unsigned char *h = mp3_window_at(sc->w, pos, 8, sc->avail);
		if (!h) {
			break; // out of what is there
		}

		if (!drmp3_hdr_valid(h) || (sc->first[0] && !drmp3_hdr_compare(sc->first, h))) {
			// A header that does not match nearly always means a tag wedged in
			// the middle (APE, a trailing ID3v1). Try to resynchronise a little
			// further on; failing that, stop and keep what has been indexed so
			// far -- it is still valid.
			long limit = pos + 8192;
			long back = pos;
			bool found = false;
			for (pos++; pos < limit; pos++) {
				const unsigned char *p = mp3_window_at(sc->w, pos, 8, sc->avail);
				if (!p) {
					break;
				}
				if (drmp3_hdr_valid(p) && (!sc->first[0] || drmp3_hdr_compare(sc->first, p))) {
					found = true;
					break;
				}
			}
			if (!found) {
				pos = back;
				break;
			}
			cold.pending = false; // the earlier candidate no longer holds
			continue;
		}

		if (!sc->first[0]) {
			memcpy(sc->first, h, 4);
		}

		int bytes = drmp3_hdr_frame_bytes(h, 0) + drmp3_hdr_padding(h);
		unsigned samples = drmp3_hdr_frame_samples(h);
		if (bytes <= 4 || samples == 0) {
			break; // free format: the length is not in the header
		}

		int wants = 0, leaves = 0;
		mp3_reservoir_needs(h, bytes, &wants, &leaves);

		// Enough music has passed since the last point: take this frame as the
		// candidate to restart the decoder from. Where it will really land is
		// what the loop below works out.
		if (!cold.pending && pcm >= next_target && pcm > sc->delay) {
			cold.pending = true;
			cold.byte_pos = pos;
			cold.reserv = 0;
			cold.walked = 0;
		}

		if (cold.pending) {
			if (cold.reserv >= wants) {
				// The first frame a decoder restarted cold from cold.byte_pos
				// can really decode: that is the one it will end up holding.
				//
				// The `- delay`: dr_mp3 counts the encoder's priming samples in
				// currentPCMFrame, but a read never returns them -- it skips
				// them at the head of the stream silently. A brute-force seek
				// to sample T gets there by reading T output samples, and so
				// ends up `delay` samples further on in the raw count. For the
				// index to land exactly where brute force landed, the point has
				// to be declared on the same scale.
				drmp3_seek_point *p = &pts[count++];
				p->seekPosInBytes = (drmp3_uint64)cold.byte_pos;
				p->pcmFrameIndex = pcm - sc->delay;
				p->mp3FramesToDiscard = MP3_INDEX_DISCARD;
				p->pcmFramesToDiscard = 0;
				next_target = pcm + sc->spacing;
				cold.pending = false;
			} else {
				// It did not make it: minimp3 swallows the frame and moves on,
				// and the reservoir fills with what was there plus what this
				// frame carries (with the decode skipped, all of it stays).
				int have = cold.reserv < wants ? cold.reserv : wants;
				cold.reserv = have + leaves;
				if (cold.reserv > MP3_RESERVOIR_MAX) {
					cold.reserv = MP3_RESERVOIR_MAX;
				}
				if (++cold.walked >= MP3_COLD_MAX_FRAMES) {
					cold.pending = false; // no way out: try again further on
				}
			}
		}

		pcm += samples;
		pos += bytes;
	}

	sc->pos = pos;
	sc->pcm = pcm;
	return count;
}

// The first point of every table: the real start of the audio -- past the ID3
// and past the Xing/Info frame, exactly where dr_mp3 puts zero. Without it, a
// seek before the second point falls into dr_mp3's "no valid point" branch,
// which restarts from byte zero of the file: inside the tag, not the audio.
static drmp3_seek_point mp3_start_point(long start) {
	drmp3_seek_point p;
	p.seekPosInBytes = (drmp3_uint64)start;
	p.pcmFrameIndex = 0;
	p.mp3FramesToDiscard = 0;
	p.pcmFramesToDiscard = 0;
	return p;
}

// Samples between points. Two seconds' worth, or wider on a very long track so
// that the whole of it fits in MP3_INDEX_MAX_POINTS.
static uint64_t mp3_spacing(int sample_rate, uint64_t total_pcm_frames) {
	uint64_t spacing = (uint64_t)sample_rate * MP3_INDEX_SECONDS;
	if (total_pcm_frames > 0) {
		uint64_t widest = total_pcm_frames / MP3_INDEX_MAX_POINTS + 1;
		if (widest > spacing) {
			spacing = widest; // a very long track thins out instead of overflowing
		}
	}
	return spacing;
}

// Reads the file from `start` looking only at headers and notes a point every
// `spacing` samples. The table comes back in *points_out (owned by the caller)
// with its size in *count_out and how far it read in *scanned_out. False when
// no point past the start could be noted.
static bool mp3_index_scan(const char *path, long start, long avail, uint64_t delay, uint64_t spacing,
						   volatile int *cancel, bool drop_cache, drmp3_seek_point **points_out,
						   drmp3_uint32 *count_out, long *scanned_out) {
	mp3_window_t *w = calloc(1, sizeof(*w));
	if (!w) {
		return false;
	}
	w->at = -1;
	w->drop_cache = drop_cache;
	w->dropped = 0;
	w->f = fopen(path, "rb");
	if (!w->f) {
		free(w);
		return false;
	}

	drmp3_seek_point *pts = malloc(sizeof(*pts) * MP3_INDEX_MAX_POINTS);
	if (!pts) {
		fclose(w->f);
		free(w);
		return false;
	}
	pts[0] = mp3_start_point(start);

	mp3_scan_t sc = {.w = w, .avail = avail, .delay = delay, .spacing = spacing, .cancel = cancel, .pos = start};
	drmp3_uint32 count = 1 + mp3_scan(&sc, spacing, pts + 1, MP3_INDEX_MAX_POINTS - 1);

	if (drop_cache && sc.pos > w->dropped) {
		posix_fadvise(fileno(w->f), (off_t)w->dropped, (off_t)(sc.pos - w->dropped), POSIX_FADV_DONTNEED);
	}
	fclose(w->f);
	free(w);

	if (count < 2 || (cancel && *cancel)) {
		// Not one point past the start: useless, and retrying on every touch
		// would cost a read of the file for nothing.
		free(pts);
		return false;
	}

	drmp3_seek_point *shrunk = realloc(pts, sizeof(*pts) * count);
	*points_out = shrunk ? shrunk : pts;
	*count_out = count;
	*scanned_out = sc.pos;
	return true;
}

// Puts a finished table in place. dr_mp3 holds the pointer without owning it,
// so the old table is unbound before it is freed.
static void mp3_index_install(decoder_t *dec, drmp3_seek_point *points, drmp3_uint32 count, long scanned) {
	mp3_index_t *ix = &dec->mp3_index;
	drmp3_bind_seek_table(&dec->impl.mp3, 0, NULL);
	mp3_index_free(ix);
	ix->points = points;
	ix->count = count;
	ix->scanned_bytes = scanned;
	drmp3_bind_seek_table(&dec->impl.mp3, count, points);
}

// Reads the file once looking only at headers and notes a point every
// MP3_INDEX_SECONDS of music, in the calling thread. False when that is
// impossible, which leaves dr_mp3's brute-force search in place: it works, it
// is only slow.
static bool mp3_index_build(decoder_t *dec) {
	mp3_index_t *ix = &dec->mp3_index;
	if (ix->failed || !dec->path[0] || dec->sample_rate <= 0) {
		return false;
	}

	long avail = mp3_available_bytes(dec);
	long start = (long)dec->impl.mp3.streamStartOffset;
	if (avail <= start + 4) {
		return false;
	}

	drmp3_seek_point *pts = NULL;
	drmp3_uint32 count = 0;
	long scanned = 0;
	if (!mp3_index_scan(dec->path, start, avail, dec->impl.mp3.delayInPCMFrames,
						mp3_spacing(dec->sample_rate, dec->total_pcm_frames), NULL, false, &pts, &count, &scanned)) {
		ix->failed = true;
		return false;
	}
	mp3_index_install(dec, pts, count, scanned);
	return true;
}

// ---------------------------------------------------------------------------
// Long files: the index in the background, a quick seek meanwhile
//
// Building the index reads the whole file, and the first seek used to do it in
// the playback thread: on a two-hour mix that is three hundred megabytes from
// the card, twenty seconds with the music stopped and every next and previous
// waiting behind it.
//
// Past MP3_ASYNC_BYTES it is built by a thread of its own at the lowest
// priority, giving the page cache back as it goes, and a seek that comes
// before it is done lands at once through mp3_quick_point(). A file with a
// constant bitrate needs no index at all: where a frame is follows from its
// number.
// ---------------------------------------------------------------------------

#define MP3_ASYNC_BYTES (16L * 1024 * 1024)

typedef struct {
	decoder_t *dec;
	char path[sizeof(((decoder_t *)0)->path)];
	long start, avail;
	uint64_t delay, spacing;
} mp3_async_job_t;

static void *mp3_index_thread(void *arg) {
	mp3_async_job_t *job = arg;
	mp3_index_t *ix = &job->dec->mp3_index;
	thread_be_background("mp3 index");
#ifdef SYS_ioprio_set
	// And the card's idle class, where the kernel's scheduler has one: the
	// decoder's own reads must not queue behind three hundred megabytes of
	// these.
	syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, (3 << 13) /* IOPRIO_CLASS_IDLE */);
#endif

	drmp3_seek_point *pts = NULL;
	drmp3_uint32 count = 0;
	long scanned = 0;
	bool ok = mp3_index_scan(job->path, job->start, job->avail, job->delay, job->spacing, &ix->cancel, true, &pts,
							 &count, &scanned);

	pthread_mutex_lock(&ix->lock);
	if (ok) {
		ix->built_points = pts;
		ix->built_count = count;
		ix->built_scanned = scanned;
	}
	ix->done = true;
	pthread_mutex_unlock(&ix->lock);
	if (ok && !ix->cancel) {
		fprintf(stderr, "decode: mp3 index ready, %u points over %ld bytes\n", (unsigned)count, scanned);
	}
	free(job);
	return NULL;
}

// Starts the background build, once per file.
static void mp3_index_async(decoder_t *dec, long start, long avail) {
	mp3_index_t *ix = &dec->mp3_index;
	if (ix->thread_started) {
		return;
	}
	mp3_async_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	if (!ix->lock_ready) {
		pthread_mutex_init(&ix->lock, NULL);
		ix->lock_ready = true;
	}
	job->dec = dec;
	snprintf(job->path, sizeof(job->path), "%s", dec->path);
	job->start = start;
	job->avail = avail;
	job->delay = dec->impl.mp3.delayInPCMFrames;
	job->spacing = mp3_spacing(dec->sample_rate, dec->total_pcm_frames);
	ix->cancel = 0;
	ix->done = false;
	if (pthread_create(&ix->thread, NULL, mp3_index_thread, job) != 0) {
		free(job);
		return;
	}
	ix->thread_started = true;
	fprintf(stderr, "decode: building the mp3 index of a %ld MB file in the background\n", avail >> 20);
}

// The background table, when it is ready: installed, and true.
static bool mp3_index_take(decoder_t *dec) {
	mp3_index_t *ix = &dec->mp3_index;
	if (!ix->thread_started) {
		return false;
	}
	pthread_mutex_lock(&ix->lock);
	bool done = ix->done;
	drmp3_seek_point *pts = ix->built_points;
	drmp3_uint32 count = ix->built_count;
	long scanned = ix->built_scanned;
	ix->built_points = NULL;
	pthread_mutex_unlock(&ix->lock);
	if (!done) {
		return false;
	}
	pthread_join(ix->thread, NULL);
	ix->thread_started = false;
	if (!pts) {
		ix->failed = true;
		return false;
	}
	mp3_index_install(dec, pts, count, scanned);
	return true;
}

// Stops a background build and frees whatever it left. For decoder_close().
static void mp3_index_stop(mp3_index_t *ix) {
	if (ix->thread_started) {
		ix->cancel = 1;
		pthread_join(ix->thread, NULL);
		ix->thread_started = false;
	}
	if (ix->lock_ready) {
		free(ix->built_points);
		ix->built_points = NULL;
		pthread_mutex_destroy(&ix->lock);
		ix->lock_ready = false;
	}
}

// Finds the frame header at or after `pos` that is followed by another one,
// both matching `first`: one header alone can be a coincidence in the middle
// of the audio data, two in a row practically never are. -1 when there is
// none within a few frames.
static long mp3_resync(mp3_window_t *w, long avail, const unsigned char *first, long pos) {
	long limit = pos + 16 * 1024;
	for (; pos < limit; pos++) {
		const unsigned char *h = mp3_window_at(w, pos, 4, avail);
		if (!h) {
			return -1;
		}
		if (!drmp3_hdr_valid(h) || !drmp3_hdr_compare(first, h)) {
			continue;
		}
		int bytes = drmp3_hdr_frame_bytes(h, 0) + drmp3_hdr_padding(h);
		if (bytes <= 4) {
			continue;
		}
		const unsigned char *next = mp3_window_at(w, pos + bytes, 4, avail);
		if (next && drmp3_hdr_valid(next) && drmp3_hdr_compare(first, next)) {
			return pos;
		}
	}
	return -1;
}

// Whether every frame has the same bitrate, asked of five places spread over
// the file. A VBR file shows a different figure at one of them practically
// always; a Xing tag says VBR outright.
static bool mp3_is_cbr(decoder_t *dec, mp3_window_t *w, long start, long avail, const unsigned char *first) {
	if (dec->impl.mp3.isVBR) {
		return false;
	}
	unsigned kbps = drmp3_hdr_bitrate_kbps(first);
	if (kbps == 0) {
		return false; // free format
	}
	for (int i = 1; i <= 5; i++) {
		long at = start + (long)((double)(avail - start) * (double)i / 6.0);
		long pos = mp3_resync(w, avail, first, at);
		if (pos < 0) {
			return false;
		}
		const unsigned char *h = mp3_window_at(w, pos, 4, avail);
		if (!h || drmp3_hdr_bitrate_kbps(h) != kbps) {
			return false;
		}
	}
	return true;
}

// The table of contents a Xing tag carries: for every hundredth of the
// duration, where it starts in the stream, in 256ths of the stream's length.
// Coarse, but written from the real byte positions by the encoder, so on a VBR
// file with loud and quiet stretches it lands far closer than the share of the
// file does. False when the file has no tag or the tag has no table.
typedef struct {
	unsigned char toc[100];
	long base;	// where the tag's frame starts: the table counts from there
	long bytes; // the length the table is a share of
} mp3_toc_t;

static bool mp3_xing_toc(mp3_window_t *w, long avail, mp3_toc_t *out) {
	long pos = 0;
	const unsigned char *h = mp3_window_at(w, 0, 10, avail);
	if (h && h[0] == 'I' && h[1] == 'D' && h[2] == '3') {
		long size = ((long)(h[6] & 0x7f) << 21) | ((long)(h[7] & 0x7f) << 14) | ((long)(h[8] & 0x7f) << 7) |
					(long)(h[9] & 0x7f);
		pos = 10 + size + ((h[5] & 0x10) ? 10 : 0);
	}
	h = mp3_window_at(w, pos, 4, avail);
	if (!h || !drmp3_hdr_valid(h)) {
		return false;
	}
	int side = DRMP3_HDR_TEST_MPEG1(h) ? (DRMP3_HDR_IS_MONO(h) ? 17 : 32) : (DRMP3_HDR_IS_MONO(h) ? 9 : 17);
	const unsigned char *x = mp3_window_at(w, pos + 4 + side, 8 + 4 + 4 + 100, avail);
	if (!x || !(x[0] == 'X' && x[1] == 'i' && x[2] == 'n' && x[3] == 'g')) {
		return false;
	}
	unsigned flags = ((unsigned)x[4] << 24) | ((unsigned)x[5] << 16) | ((unsigned)x[6] << 8) | x[7];
	const unsigned char *p = x + 8;
	if (flags & 1) {
		p += 4; // the frame count
	}
	long bytes = avail - pos;
	if (flags & 2) {
		bytes = ((long)p[0] << 24) | ((long)p[1] << 16) | ((long)p[2] << 8) | (long)p[3];
		p += 4;
	}
	if (!(flags & 4) || bytes <= 0) {
		return false;
	}
	memcpy(out->toc, p, 100);
	out->base = pos;
	out->bytes = bytes;
	return true;
}

// A seek point near `target` without an index, worked out from a handful of
// headers: on a constant bitrate from the frame's number, where it lands to
// the frame; on a variable one, before the background index is ready, from the
// share of the file, where it lands near the music asked for rather than on
// it. The point is declared a few frames short of the target so that dr_mp3
// decodes forward to it from there.
static bool mp3_quick_point(decoder_t *dec, uint64_t target, drmp3_seek_point *out) {
	mp3_index_t *ix = &dec->mp3_index;
	long avail = mp3_available_bytes(dec);
	long start = (long)dec->impl.mp3.streamStartOffset;
	if (avail <= start + 8) {
		return false;
	}

	mp3_window_t *w = calloc(1, sizeof(*w));
	if (!w) {
		return false;
	}
	w->at = -1;
	w->f = fopen(dec->path, "rb");
	if (!w->f) {
		free(w);
		return false;
	}

	bool ok = false;
	unsigned char first[4];
	const unsigned char *h0 = mp3_window_at(w, start, 4, avail);
	if (h0 && drmp3_hdr_valid(h0)) {
		memcpy(first, h0, 4);
		if (ix->cbr < 0) {
			ix->cbr = mp3_is_cbr(dec, w, start, avail, first) ? 1 : 0;
			fprintf(stderr, "decode: %s bitrate\n", ix->cbr ? "constant" : "variable");
		}

		unsigned spf = drmp3_hdr_frame_samples(first);
		unsigned rate = drmp3_hdr_sample_rate_hz(first);
		uint64_t delay = dec->impl.mp3.delayInPCMFrames;
		// A constant bitrate: the average frame, padding included, is exactly
		// this many bytes.
		double frame_bytes = (double)spf * (double)drmp3_hdr_bitrate_kbps(first) * 125.0 / (double)rate;
		uint64_t total = dec->total_pcm_frames + delay;
		mp3_toc_t toc;
		bool have_toc = !ix->cbr && total > 0 && mp3_xing_toc(w, avail, &toc);

		for (uint64_t back = 3; spf > 0 && frame_bytes > 4.0 && back <= 64 && !ok; back *= 2) {
			uint64_t frame = (target + delay) / spf;
			frame = frame > back ? frame - back : 0;

			double at;
			double share = total ? ((double)frame * spf) / (double)total : 0.0;
			if (ix->cbr) {
				at = (double)start + (double)frame * frame_bytes;
			} else if (have_toc) {
				double percent = share * 100.0;
				int i = percent < 0.0 ? 0 : (percent >= 99.0 ? 99 : (int)percent);
				double a = toc.toc[i];
				double b = i < 99 ? toc.toc[i + 1] : 256.0;
				at = (double)toc.base + (a + (b - a) * (percent - i)) / 256.0 * (double)toc.bytes;
			} else if (total > 0) {
				at = (double)start + (double)(avail - start) * share;
			} else {
				break;
			}
			// A little before the estimate: the real position of frame N can be
			// a byte or so earlier than the average says.
			long pos = mp3_resync(w, avail, first, (long)at > start + 16 ? (long)at - 16 : start);
			if (pos < 0) {
				break;
			}
			if (ix->cbr) {
				frame = (uint64_t)(((double)(pos - start) / frame_bytes) + 0.5);
			}

			mp3_scan_t sc = {.w = w, .avail = avail, .delay = delay, .spacing = 1, .pos = pos, .pcm = frame * spf};
			memcpy(sc.first, first, 4);
			drmp3_seek_point p;
			if (mp3_scan(&sc, sc.pcm, &p, 1) == 1 && p.pcmFrameIndex <= target) {
				*out = p;
				ok = true;
			}
		}
	}

	fclose(w->f);
	free(w);
	return ok;
}

// The bitrate of the first header, plain -- on a VBR file too, where it is not
// "the" bitrate but is still the only figure available without reading
// everything.
static int mp3_first_frame_kbps(decoder_t *dec) {
	FILE *f = fopen(dec->path, "rb");
	if (!f) {
		return 0;
	}
	unsigned char h[4] = {0};
	int kbps = 0;
	if (fseek(f, (long)dec->impl.mp3.streamStartOffset, SEEK_SET) == 0 && fread(h, 1, 4, f) == 4 &&
		drmp3_hdr_valid(h)) {
		kbps = (int)drmp3_hdr_bitrate_kbps(h);
	}
	fclose(f);
	return kbps;
}

// The average bitrate of the first frames, walking header to header inside the
// part already on disk. On a CBR it is the bitrate, identical to the first
// frame's; on a VBR the first frame alone lies -- encoders nearly always start
// on a quiet passage, hence at the bottom of the scale -- and a hundred frames
// are enough not to be badly wrong. Costs one read of 256 KB already
// downloaded.
#define MP3_HEAD_FRAMES 200
#define MP3_HEAD_BYTES (256 * 1024)

// `uniform`, when not NULL, says whether every frame read had the same bitrate.
static int mp3_head_average_kbps(decoder_t *dec, bool *uniform) {
	if (uniform) {
		*uniform = false;
	}
	FILE *f = fopen(dec->path, "rb");
	if (!f) {
		return 0;
	}

	// Borrowed for the length of the scan and given straight back, rather than
	// held in a static: the buffer is a quarter of a megabyte and this runs once
	// per streaming track. MP3_HEAD_BYTES covers the worst case (two hundred
	// frames at 320 kbps is 192 kB).
	unsigned char *head = malloc(MP3_HEAD_BYTES);
	if (!head) {
		fclose(f);
		return 0; // the caller falls back to the first frame's bitrate
	}

	long start = (long)dec->impl.mp3.streamStartOffset;
	size_t got = 0;
	if (fseek(f, start, SEEK_SET) == 0) {
		got = fread(head, 1, MP3_HEAD_BYTES, f);
	}
	fclose(f);

	long total_kbps = 0;
	int frames = 0;
	int first_kbps = 0;
	bool same = true;
	size_t at = 0;
	while (at + 4 <= got && frames < MP3_HEAD_FRAMES) {
		if (!drmp3_hdr_valid(head + at)) {
			at++; // out of sync: look for the next header
			continue;
		}
		int bytes = drmp3_hdr_frame_bytes(head + at, 0) + drmp3_hdr_padding(head + at);
		if (bytes <= 0) {
			break;
		}
		int kbps = (int)drmp3_hdr_bitrate_kbps(head + at);
		if (frames == 0) {
			first_kbps = kbps;
		} else if (kbps != first_kbps) {
			same = false;
		}
		total_kbps += (long)kbps;
		frames++;
		at += (size_t)bytes;
	}

	free(head);

	if (frames == 0) {
		return 0;
	}
	if (uniform) {
		*uniform = same && frames >= 8;
	}
	return (int)(total_kbps / frames);
}

// The bitrate written in the first header. On a constant-bitrate stream -- the
// 320 kbps MP3s the services sell, and nearly everything on a card -- it is the
// bitrate, and does not change from one end of the track to the other. On a VBR
// it is not, so this returns 0: whoever shows the number falls back on the real
// average (bytes over seconds), the only honest thing to say about a VBR.
static int mp3_probe_bitrate(decoder_t *dec) {
	if (dec->impl.mp3.isVBR) {
		return 0;
	}
	return mp3_first_frame_kbps(dec);
}

// How long a still-downloading MP3 is, without reading all of it.
//
// drmp3_get_pcm_frame_count() has two routes. With a Xing/Info header the total
// is written inside and the answer is immediate and exact. Without one, dr_mp3
// reads the stream end to end, frame by frame -- and on a downloading file
// those reads wait for the network, so counting means waiting for the whole
// download, minutes on an hour-long podcast episode (feeds very often carry no
// Xing header). A stalled download makes it worse: the count gives up halfway
// and reports a duration proportional to what had arrived.
//
// So while the file is growing and the total is written nowhere, it is
// estimated: total bytes (the server's Content-Length) divided by the bitrate
// of the first header. Exact on a CBR, an approximation on a VBR without Xing.
static uint64_t mp3_growing_estimate(decoder_t *dec) {
	long done = 0;
	long total = 0;
	long bytes = 0;
	if (growfile_span(dec->growing, &done, &total) && total > 0) {
		bytes = total; // how much there will be, not how much has arrived
	} else {
		bytes = done;
	}

	// The head average, with the first frame as a safety net.
	int kbps = mp3_head_average_kbps(dec, NULL);
	if (kbps <= 0) {
		kbps = mp3_first_frame_kbps(dec);
	}
	long start = (long)dec->impl.mp3.streamStartOffset;
	if (kbps <= 0 || dec->sample_rate <= 0 || bytes <= start) {
		return 0; // unknown: better no duration than an invented one
	}

	double seconds = (double)(bytes - start) * 8.0 / ((double)kbps * 1000.0);
	return (uint64_t)(seconds * (double)dec->sample_rate);
}

// The length of a constant-bitrate MP3 with no Xing/Info header, from its size.
//
// dr_mp3 would count it by reading every frame header of the file, which on the
// card is the whole file read at open -- longer than the queue a gapless change
// of track has to play out. The tags at the end (ID3v1, APEv2) are left out of
// the size. 0 when the stream does not look constant.
static uint64_t mp3_cbr_estimate(decoder_t *dec) {
	bool uniform = false;
	int kbps = mp3_head_average_kbps(dec, &uniform);
	if (!uniform || kbps <= 0 || dec->sample_rate <= 0) {
		return 0;
	}
	FILE *f = fopen(dec->path, "rb");
	if (!f) {
		return 0;
	}
	long end = 0;
	if (fseek(f, 0, SEEK_END) == 0) {
		end = ftell(f);
	}
	unsigned char tail[32];
	if (end > 128 && fseek(f, end - 128, SEEK_SET) == 0 && fread(tail, 1, 3, f) == 3 && memcmp(tail, "TAG", 3) == 0) {
		end -= 128;
	}
	// An APEv2 footer: "APETAGEX", version, then the size of the items and the
	// footer, little-endian, and a header of 32 more bytes when flag bit 31 is set.
	if (end > 32 && fseek(f, end - 32, SEEK_SET) == 0 && fread(tail, 1, 32, f) == 32 &&
		memcmp(tail, "APETAGEX", 8) == 0) {
		uint32_t size = (uint32_t)tail[12] | (uint32_t)tail[13] << 8 | (uint32_t)tail[14] << 16 | (uint32_t)tail[15] << 24;
		uint32_t flags = (uint32_t)tail[20] | (uint32_t)tail[21] << 8 | (uint32_t)tail[22] << 16 | (uint32_t)tail[23] << 24;
		long whole = (long)size + ((flags & 0x80000000u) ? 32 : 0);
		if (whole > 0 && whole < end) {
			end -= whole;
		}
	}
	fclose(f);

	long start = (long)dec->impl.mp3.streamStartOffset;
	if (end <= start) {
		return 0;
	}
	double seconds = (double)(end - start) * 8.0 / ((double)kbps * 1000.0);
	return (uint64_t)(seconds * (double)dec->sample_rate);
}

static decoder_t *decoder_open_file(const char *filepath, decode_format_t format);

// A track of a CUE sheet: open the file the sheet points at, then narrow the
// decoder to that track's stretch of it.
static decoder_t *decoder_open_cue(const char *sheet_path, int track, decode_format_t format) {
	// About eighty kilobytes, on the playback thread's stack and below a decoder
	// open that has its own buffers: the sheet lives on the heap, and only
	// long enough to read the three things wanted from it.
	cue_sheet_t *cue = malloc(sizeof(*cue));
	if (!cue) {
		return NULL;
	}
	if (!cue_parse(sheet_path, cue) || track < 1 || track > cue->track_count) {
		free(cue);
		return NULL;
	}
	uint64_t begin_ms = cue->tracks[track - 1].begin_ms;
	uint64_t end_ms = cue->tracks[track - 1].end_ms;
	char audio_path[sizeof(cue->audio_path)];
	snprintf(audio_path, sizeof(audio_path), "%s", cue->tracks[track - 1].audio_path);
	free(cue);

	decoder_t *dec = decoder_open_file(audio_path, format);
	if (!dec) {
		return NULL;
	}

	int rate = dec->sample_rate;
	if (rate <= 0) {
		decoder_close(dec);
		return NULL;
	}

	uint64_t whole = dec->total_pcm_frames;
	uint64_t begin = (uint64_t)((begin_ms * (uint64_t)rate) / 1000);
	uint64_t end = end_ms ? (uint64_t)((end_ms * (uint64_t)rate) / 1000) : whole;

	if (whole > 0 && begin >= whole) {
		decoder_close(dec); // the sheet points past the end of the file
		return NULL;
	}
	if (whole > 0 && (end == 0 || end > whole)) {
		end = whole;
	}
	if (end <= begin) {
		decoder_close(dec);
		return NULL;
	}

	dec->cue_begin = begin;
	dec->cue_frames = end - begin;
	dec->cue_read = 0;
	// The path stays the virtual one: it is what the caller asked for, and what
	// it will hand back for the next seek.
	snprintf(dec->path, sizeof(dec->path), "%s?track=%d", sheet_path, track);

	if (begin > 0) {
		decoder_seek_to_frame(dec, 0); // seeks to cue_begin, see below
	}
	return dec;
}

static size_t bridge_read(void *source, void *out, size_t bytes) {
	return streambridge_read(source, out, bytes);
}

static drmp3_bool32 bridge_seek_mp3(void *source, int offset, drmp3_seek_origin origin) {
	if (origin == DRMP3_SEEK_END) {
		return DRMP3_FALSE;
	}
	return streambridge_seek(source, offset, origin == DRMP3_SEEK_CUR) ? DRMP3_TRUE : DRMP3_FALSE;
}

static drflac_bool32 bridge_seek_flac(void *source, int offset, drflac_seek_origin origin) {
	if (origin == DRFLAC_SEEK_END) {
		return DRFLAC_FALSE;
	}
	return streambridge_seek(source, offset, origin == DRFLAC_SEEK_CUR) ? DRFLAC_TRUE : DRFLAC_FALSE;
}

static drflac_bool32 bridge_tell_flac(void *source, drflac_int64 *cursor) {
	*cursor = (drflac_int64)streambridge_tell(source);
	return DRFLAC_TRUE;
}

static int bridge_read_opus(void *source, unsigned char *out, int bytes) {
	return bytes > 0 ? (int)streambridge_read(source, out, (size_t)bytes) : 0;
}

static size_t bridge_read_dsd(void *source, void *out, size_t bytes) {
	return streambridge_read(source, out, bytes);
}

static bool bridge_seek_dsd(void *source, uint64_t offset) {
	return offset <= INT64_MAX && streambridge_seek(source, (int64_t)offset, false);
}

// The buffered sources have two owners: the subsonic bridge and the Apple
// Music one. The lease returns to whichever issued it.
static void release_buffered(streambridge_t *source, const char *path) {
	if (ampstream_owns(path)) {
		ampstream_release(source);
	} else {
		subsonicstream_release(source);
	}
}

static decoder_t *decoder_open_buffered(const char *path, decode_format_t format) {
	int duration = 0;
	streambridge_t *source = ampstream_owns(path) ? ampstream_acquire(path, &duration, NULL)
												  : subsonicstream_acquire(path, &duration, NULL);
	if (!source) {
		return NULL;
	}
	if (!streambridge_prime(source)) {
		release_buffered(source, path);
		return NULL;
	}
	// The producer has parsed the init segment by now: Apple Music may have
	// settled on ALAC, which the .aac pseudo-name cannot say.
	ampstream_info_t amp_info = {0};
	bool have_amp_info = ampstream_owns(path) && ampstream_info(path, &amp_info);
	if (have_amp_info && amp_info.alac) {
		format = DECODE_FORMAT_ALAC_MP4;
	}
	// EC-3 has no ADTS header to sniff either: the producer says what it is.
	if (have_amp_info && amp_info.ec3) {
		format = DECODE_FORMAT_EC3_STREAM;
	}
	// Fail fast if a server ignored the requested codec, returned an API error
	// under an unhelpful MIME type, or raw names a different original format.
	// In particular, never scan megabytes of FLAC looking for an MP3 sync word.
	unsigned char head[64];
	size_t bytes = streambridge_peek(source, head, sizeof(head));
	bool signature = false;
	if (format == DECODE_FORMAT_FLAC) {
		signature = bytes >= 4 && memcmp(head, "fLaC", 4) == 0;
	} else if (format == DECODE_FORMAT_MP3) {
		signature = bytes >= 3 && (memcmp(head, "ID3", 3) == 0 ||
			(head[0] == 0xff && (head[1] & 0xe0) == 0xe0 && (head[1] & 6) != 0 &&
			 (head[1] & 0x18) != 8 && (head[2] >> 4) != 0 && (head[2] >> 4) != 15 && (head[2] & 12) != 12));
	} else if (format == DECODE_FORMAT_OPUS && bytes >= 36 && memcmp(head, "OggS", 4) == 0) {
		for (size_t i = 27; i + 8 <= bytes; i++) {
			if (memcmp(head + i, "OpusHead", 8) == 0) {
				signature = true;
				break;
			}
		}
	} else if (format == DECODE_FORMAT_DSD) {
		signature = (bytes >= 4 && memcmp(head, "DSD ", 4) == 0) ||
			(bytes >= 16 && memcmp(head, "FRM8", 4) == 0 && memcmp(head + 12, "DSD ", 4) == 0);
	} else if (format == DECODE_FORMAT_AAC_ADTS) {
		// The sync word alone: the rate and channels sit in every frame.
		signature = bytes >= 2 && head[0] == 0xff && (head[1] & 0xf0) == 0xf0;
	} else if (format == DECODE_FORMAT_ALAC_MP4) {
		// The producer's own records: a four-byte length then the access unit,
		// with the cookie already in hand. Nothing to sniff.
		signature = have_amp_info;
	} else if (format == DECODE_FORMAT_EC3_STREAM) {
		// Marker+length records in the ring; the producer parsed the init
		// segment (the entry is usually `enca` with frma `ec-3`).
		signature = have_amp_info && amp_info.ec3;
	}
	if (!signature) {
		streambridge_fail(source, "subsonic_codec_mismatch");
		release_buffered(source, path);
		return NULL;
	}
	decoder_t *dec = calloc(1, sizeof(*dec));
	if (!dec) {
		streambridge_fail(source, "subsonic_out_of_memory");
		release_buffered(source, path);
		return NULL;
	}
	dec->buffered = source;
	dec->format = format;
	snprintf(dec->path, sizeof(dec->path), "%s", path);
	// No `file`: a waveform/tag/index worker must not try to open a URI.
	switch (format) {
	case DECODE_FORMAT_MP3:
		// Only header seeks: dr_mp3 discards the first ten bytes on a NULL
		// seek callback when no ID3 tag is present, losing the first frame.
		// The bridge can rewind those retained bytes and skip an ID3 header,
		// but must never be scanned to EOF merely to count its frames.
		if (!drmp3_init(&dec->impl.mp3, bridge_read, bridge_seek_mp3, NULL, NULL, source, NULL)) {
			free(dec);
			streambridge_fail(source, "subsonic_codec_mismatch");
			release_buffered(source, path);
			return NULL;
		}
		dec->channels = (int)dec->impl.mp3.channels;
		dec->sample_rate = (int)dec->impl.mp3.sampleRate;
		dec->total_pcm_frames = dec->impl.mp3.totalPCMFrameCount != DRMP3_UINT64_MAX
			? drmp3_get_pcm_frame_count(&dec->impl.mp3) : 0;
		// Known Xing/LAME counts honour encoder delay/padding without a scan.
		break;
	case DECODE_FORMAT_FLAC:
		dec->impl.flac = drflac_open(bridge_read, bridge_seek_flac, bridge_tell_flac, source, NULL);
		if (!dec->impl.flac) {
			free(dec);
			streambridge_fail(source, "subsonic_codec_mismatch");
			release_buffered(source, path);
			return NULL;
		}
		dec->channels = (int)dec->impl.flac->channels;
		dec->sample_rate = (int)dec->impl.flac->sampleRate;
		dec->total_pcm_frames = dec->impl.flac->totalPCMFrameCount;
		break;
	case DECODE_FORMAT_OPUS:
		dec->impl.opus = opusdec_open_stream(source, bridge_read_opus);
		if (!dec->impl.opus) {
			free(dec);
			streambridge_fail(source, "subsonic_codec_mismatch");
			release_buffered(source, path);
			return NULL;
		}
		dec->channels = opusdec_channels(dec->impl.opus);
		dec->sample_rate = opusdec_sample_rate(dec->impl.opus);
		dec->total_pcm_frames = opusdec_total_frames(dec->impl.opus);
		break;
	case DECODE_FORMAT_DSD:
		dec->impl.dsd = dsd_open_stream(source, bridge_read_dsd, bridge_seek_dsd);
		if (!dec->impl.dsd) {
			free(dec);
			streambridge_fail(source, "subsonic_codec_mismatch");
			release_buffered(source, path);
			return NULL;
		}
		dec->channels = dsd_channels(dec->impl.dsd);
		dec->sample_rate = dsd_output_rate(dec->impl.dsd);
		dec->total_pcm_frames = dsd_total_frames(dec->impl.dsd);
		break;
	case DECODE_FORMAT_ALAC_MP4: {
		// Apple Music's ALAC: the init segment supplied the cookie and the
		// sample geometry, and the ring supplies length-prefixed access units.
		if (!have_amp_info || amp_info.cookie_len < 24) {
			free(dec);
			streambridge_fail(source, "subsonic_codec_mismatch");
			release_buffered(source, path);
			return NULL;
		}
		alac_state_t *s = calloc(1, sizeof(*s));
		if (!s) {
			free(dec);
			streambridge_fail(source, "subsonic_out_of_memory");
			release_buffered(source, path);
			return NULL;
		}
		s->buffered = true;
		s->source = source;
		s->duration = duration;
		s->alac = alacdec_open(amp_info.cookie, amp_info.cookie_len);
		if (!s->alac) {
			alac_state_free(s);
			free(dec);
			streambridge_fail(source, "subsonic_codec_mismatch");
			release_buffered(source, path);
			return NULL;
		}
		dec->impl.alac = s;
		dec->channels = alacdec_channels(s->alac);
		dec->sample_rate = alacdec_sample_rate(s->alac);
		s->pcm_capacity_frames = alacdec_frame_samples(s->alac);
		s->au_capacity = 24576; // 24-bit stereo, one maximal ALAC frame
		s->au = malloc(s->au_capacity);
		s->pcm = malloc((size_t)s->pcm_capacity_frames * (size_t)dec->channels *
						sizeof(int32_t));
		if (!s->au || !s->pcm) {
			alac_state_free(s);
			free(dec);
			streambridge_fail(source, "subsonic_out_of_memory");
			release_buffered(source, path);
			return NULL;
		}
		if (duration > 0 && dec->sample_rate > 0) {
			dec->total_pcm_frames = (uint64_t)duration * (uint64_t)dec->sample_rate;
		}
		break;
	}
	case DECODE_FORMAT_AAC_ADTS:
		// Apple Music: ADTS frames off the bridge. The same decoder as the
		// file path, without an index and without seeks; the duration rides
		// on the lease and settles the total when the decoder speaks.
		dec->impl.adtsb = calloc(1, sizeof(adtsb_state_t));
		if (!dec->impl.adtsb) {
			free(dec);
			streambridge_fail(source, "subsonic_out_of_memory");
			release_buffered(source, path);
			return NULL;
		}
		dec->impl.adtsb->source = source;
		dec->impl.adtsb->pcm = malloc(ADTS_PCM_CAPACITY * sizeof(short));
		dec->impl.adtsb->aac = dec->impl.adtsb->pcm ? aacdec_open_adts() : NULL;
		if (!dec->impl.adtsb->aac) {
			adtsb_state_free(dec->impl.adtsb);
			free(dec);
			streambridge_fail(source, "subsonic_out_of_memory");
			release_buffered(source, path);
			return NULL;
		}
		dec->impl.adtsb->duration = duration;
		break;
#ifndef SONIX_NO_EC3
	case DECODE_FORMAT_EC3_STREAM: {
		// Apple Music's E-AC-3: one marker+length record per access unit.
		// The syncframe carries everything, so the decoder opens on the
		// profile the init segment named.
		ec3stream_state_t *s = calloc(1, sizeof(*s));
		if (!s) {
			free(dec);
			streambridge_fail(source, "subsonic_out_of_memory");
			release_buffered(source, path);
			return NULL;
		}
		s->src = source;
		s->duration = duration;
		s->eac3 = amp_info.eac3 ? 1 : 0;
		s->dec = ec3dec_open(s->eac3);
		if (!s->dec) {
			ec3stream_state_free(s);
			free(dec);
			streambridge_fail(source, "subsonic_codec_mismatch");
			release_buffered(source, path);
			return NULL;
		}
		dec->impl.ec3s = s;
		// The init segment's entry is a hint; the first syncframe settles
		// the real rate and channel count.
		dec->channels = amp_info.channels > 2 ? 2 : (amp_info.channels > 0 ? amp_info.channels : 2);
		dec->sample_rate = amp_info.sample_rate;
		if (duration > 0 && dec->sample_rate > 0) {
			dec->total_pcm_frames = (uint64_t)duration * (uint64_t)dec->sample_rate;
		}
		break;
	}
#endif
	default:
		free(dec);
		release_buffered(source, path);
		return NULL;
	}
	if (!dec->total_pcm_frames && duration > 0 && dec->sample_rate > 0) {
		dec->total_pcm_frames = (uint64_t)duration * (uint64_t)dec->sample_rate;
	}
	return dec;
}

bool decoder_is_buffered(const decoder_t *dec) { return dec && dec->buffered; }

bool decoder_wait_buffered(decoder_t *dec, bool (*abort)(void)) {
	return !dec || !dec->buffered || streambridge_wait_decode(dec->buffered, abort);
}

bool decoder_buffered_failed(const decoder_t *dec) {
	return dec && dec->buffered && streambridge_failed(dec->buffered);
}

decoder_t *decoder_open(const char *filepath, decode_format_t format) {
	if (subsonicstream_owns(filepath) || ampstream_owns(filepath)) {
		return decoder_open_buffered(filepath, format);
	}
	char sheet[512];
	int track = cue_split_path(filepath, sheet, sizeof(sheet));
	if (track > 0) {
		return decoder_open_cue(sheet, track, format);
	}
	return decoder_open_file(filepath, format);
}

static decoder_t *decoder_open_file(const char *filepath, decode_format_t format) {
	decoder_t *dec = calloc(1, sizeof(decoder_t));
	if (!dec)
		return NULL;
	dec->format = format;
	snprintf(dec->path, sizeof(dec->path), "%s", filepath ? filepath : "");
	snprintf(dec->file, sizeof(dec->file), "%s", dec->path);

	switch (format) {
	case DECODE_FORMAT_MP3:
		if (growfile_is_growing(filepath)) {
			dec->growing = growfile_open(filepath);
			if (!dec->growing || !drmp3_init(&dec->impl.mp3, grow_read_mp3, grow_seek_mp3, grow_tell_mp3, NULL, dec->growing, NULL)) {
				growfile_close(dec->growing);
				free(dec);
				return NULL;
			}
		} else if (!drmp3_init_file(&dec->impl.mp3, filepath, NULL)) {
			free(dec);
			return NULL;
		}
		dec->channels = (int)dec->impl.mp3.channels;
		dec->sample_rate = (int)dec->impl.mp3.sampleRate;
		dec->mp3_index.cbr = -1; // found out on the first seek, if there is one
		// A totalPCMFrameCount other than UINT64_MAX means one thing: there was
		// a Xing/Info header and the total is already in hand. Only when that
		// is missing and the file is still downloading does this estimate
		// instead of counting -- see mp3_growing_estimate().
		if (dec->growing && dec->impl.mp3.totalPCMFrameCount == DRMP3_UINT64_MAX) {
			dec->total_pcm_frames = mp3_growing_estimate(dec);
		} else if (dec->impl.mp3.totalPCMFrameCount == DRMP3_UINT64_MAX &&
				   (dec->total_pcm_frames = mp3_cbr_estimate(dec)) > 0) {
			// A constant stream with no header: its size says its length.
		} else {
			dec->total_pcm_frames = drmp3_get_pcm_frame_count(&dec->impl.mp3);
		}
		dec->bitrate_kbps = mp3_probe_bitrate(dec);
		break;

	case DECODE_FORMAT_FLAC:
		if (growfile_is_growing(filepath)) {
			dec->growing = growfile_open(filepath);
			dec->impl.flac =
				dec->growing ? drflac_open(grow_read_flac, grow_seek_flac, grow_tell_flac, dec->growing, NULL) : NULL;
		} else {
			dec->impl.flac = drflac_open_file(filepath, NULL);
		}
		if (!dec->impl.flac) {
			growfile_close(dec->growing);
			free(dec);
			return NULL;
		}
		dec->channels = dec->impl.flac->channels;
		dec->sample_rate = (int)dec->impl.flac->sampleRate;
		dec->total_pcm_frames = dec->impl.flac->totalPCMFrameCount;
		break;

	case DECODE_FORMAT_OGG_VORBIS: {
		int error = 0;
		// An ID3v2 header in front of OggS is rare, not unheard of: open the
		// FILE ourselves and position it at the first page so stb_vorbis sees
		// OggS at its stream start and closes the handle with the decoder.
		FILE *vf = fopen(filepath, "rb");
		if (vf) {
			if (!past_id3(vf)) {
				fclose(vf);
				vf = NULL;
			} else {
				dec->impl.vorbis = stb_vorbis_open_file(vf, 1, &error, NULL);
				if (!dec->impl.vorbis)
					fclose(vf);
			}
		}
		if (!dec->impl.vorbis) {
			free(dec);
			return NULL;
		}
		stb_vorbis_info info = stb_vorbis_get_info(dec->impl.vorbis);
		dec->channels = info.channels;
		dec->sample_rate = (int)info.sample_rate;
		dec->total_pcm_frames = stb_vorbis_stream_length_in_samples(dec->impl.vorbis);
		break;
	}

	case DECODE_FORMAT_AAC_ADTS: {
		adts_state_t *s = calloc(1, sizeof(*s));
		if (!s) {
			free(dec);
			return NULL;
		}
		dec->impl.adts = s;

		s->f = fopen(filepath, "rb");
		s->pcm = malloc(ADTS_PCM_CAPACITY * sizeof(short));
		if (!s->f || !s->pcm) {
			adts_state_free(s);
			free(dec);
			return NULL;
		}

		s->first_frame_at = adts_skip_id3(s->f);
		if (!adts_scan(s)) {
			adts_state_free(s);
			free(dec);
			return NULL; // no ADTS header: not a real .aac
		}

		s->aac = aacdec_open_adts();
		if (!s->aac) {
			adts_state_free(s);
			free(dec);
			return NULL; // no libfdk on this device
		}

		// What the header says, pending the first decoded frame: callers look
		// at duration and rate as soon as the file opens, before asking for a
		// single sample.
		dec->sample_rate = s->header_rate;
		dec->channels = s->header_channels > 0 ? s->header_channels : 2;
		dec->total_pcm_frames = (uint64_t)s->frame_total * 1024;

		if (fseek(s->f, s->first_frame_at, SEEK_SET) != 0) {
			adts_state_free(s);
			free(dec);
			return NULL;
		}

		// The nominal bitrate: the stream's bytes over its duration. ADTS
		// declares it nowhere, and this is the number a listener expects to
		// read.
		if (fseek(s->f, 0, SEEK_END) == 0) {
			long end = ftell(s->f);
			double seconds = dec->sample_rate > 0
								 ? (double)dec->total_pcm_frames / (double)dec->sample_rate
								 : 0;
			if (seconds > 0.5 && end > s->first_frame_at) {
				dec->bitrate_kbps = (int)(((double)(end - s->first_frame_at) * 8.0) / seconds / 1000.0);
			}
		}
		if (fseek(s->f, s->first_frame_at, SEEK_SET) != 0) {
			adts_state_free(s);
			free(dec);
			return NULL;
		}
		break;
	}

	case DECODE_FORMAT_SNDFILE:
		dec->impl.snd = sndfile_open(filepath);
		if (!dec->impl.snd) {
			free(dec);
			return NULL;
		}
		dec->channels = sndfile_channels(dec->impl.snd);
		dec->sample_rate = sndfile_sample_rate(dec->impl.snd);
		dec->total_pcm_frames = sndfile_total_frames(dec->impl.snd);
		break;

	case DECODE_FORMAT_DSD: {
		dec->impl.dsd = dsd_open(filepath);
		if (!dec->impl.dsd) {
			free(dec);
			return NULL;
		}
		dec->channels = dsd_channels(dec->impl.dsd);
		dec->sample_rate = dsd_output_rate(dec->impl.dsd);
		dec->total_pcm_frames = dsd_total_frames(dec->impl.dsd);
		break;
	}

	case DECODE_FORMAT_OPUS:
		if (growfile_is_growing(filepath)) {
			dec->growing = growfile_open(filepath);
			dec->impl.opus = dec->growing ? opusdec_open_stream(dec->growing, grow_read_opus) : NULL;
		} else {
			dec->impl.opus = opusdec_open(filepath);
		}
		if (!dec->impl.opus) {
			growfile_close(dec->growing);
			free(dec);
			return NULL;
		}
		dec->channels = opusdec_channels(dec->impl.opus);
		dec->sample_rate = opusdec_sample_rate(dec->impl.opus);
		dec->total_pcm_frames = opusdec_total_frames(dec->impl.opus);
		if (!dec->total_pcm_frames && dec->sample_rate > 0) {
			int secs = sidecar_duration_secs(filepath);
			if (secs > 0) {
				dec->total_pcm_frames = (uint64_t)secs * (uint64_t)dec->sample_rate;
			}
		}
		break;

	case DECODE_FORMAT_WAVPACK:
		dec->impl.wv = wavpackdec_open(filepath);
		if (!dec->impl.wv) {
			free(dec);
			return NULL;
		}
		dec->channels = wavpackdec_channels(dec->impl.wv);
		dec->sample_rate = wavpackdec_sample_rate(dec->impl.wv);
		dec->total_pcm_frames = wavpackdec_total_frames(dec->impl.wv);
		break;

	case DECODE_FORMAT_APE:
		dec->impl.ape = apedec_open(filepath);
		if (!dec->impl.ape) {
			free(dec);
			return NULL;
		}
		dec->channels = apedec_channels(dec->impl.ape);
		dec->sample_rate = apedec_sample_rate(dec->impl.ape);
		dec->total_pcm_frames = apedec_total_frames(dec->impl.ape);
		break;

#ifndef SONIX_NO_EC3
	case DECODE_FORMAT_EC3:
		if (!ec3_open_state(dec, filepath)) {
			free(dec);
			return NULL;
		}
		if (dec->sample_rate > 0 && dec->total_pcm_frames > 0) {
			double seconds = (double)dec->total_pcm_frames / (double)dec->sample_rate;
			if (seconds > 0.5)
				dec->bitrate_kbps = (int)((double)dec->impl.ec3->end_offset * 8.0 / seconds / 1000.0);
		}
		break;
#endif

	case DECODE_FORMAT_AAC_MP4: {
		// The container is opened before deciding which decoder to build: .m4a
		// and .m4b can hold either AAC or ALAC, and the sample entry is the
		// only place that says which.
		mp4_file_t *mp4 = mp4_open(filepath);
		if (!mp4) {
			fprintf(stderr, "decode: %s is not an MP4 with audio we know how to play\n", filepath);
			free(dec);
			return NULL;
		}

		int cfg_len = 0;
		const unsigned char *cfg = mp4_audio_config(mp4, &cfg_len);

		mp4_codec_t codec = mp4_audio_codec(mp4);
#ifndef SONIX_NO_EC3
		if (codec == MP4_CODEC_AC3 || codec == MP4_CODEC_EAC3) {
			mp4ec3_state_t *s = calloc(1, sizeof(*s));
			if (!s) {
				mp4_close(mp4);
				free(dec);
				return NULL;
			}
			s->mp4 = mp4;
			s->frame_total = mp4_audio_frame_count(mp4);
			s->au_cap = mp4_max_frame_size(mp4);
			if (s->au_cap < 4096)
				s->au_cap = 4096;
			s->au = malloc(s->au_cap);
			if (!s->au || s->frame_total == 0) {
				mp4ec3_state_free(s);
				free(dec);
				return NULL;
			}
			int first = mp4_read_audio_frame(mp4, 0, s->au, s->au_cap);
			if (first < 0) {
				unsigned char *grown = realloc(s->au, (size_t)(-first) + 64);
				if (!grown) {
					mp4ec3_state_free(s);
					free(dec);
					return NULL;
				}
				s->au = grown;
				s->au_cap = (uint32_t)(-first) + 64;
				first = mp4_read_audio_frame(mp4, 0, s->au, s->au_cap);
			}
			ec3_info_t info;
			if (first <= 0 || ec3dec_probe(s->au, first, &info) != 0) {
				mp4ec3_state_free(s);
				free(dec);
				return NULL;
			}
			s->dec = ec3dec_open(info.eac3);
			if (!s->dec) {
				mp4ec3_state_free(s);
				free(dec);
				return NULL;
			}
			s->eac3 = info.eac3;
			s->frame_samples = info.samples;
			dec->format = DECODE_FORMAT_EC3_MP4;
			dec->impl.ec3m = s;
			dec->channels = info.channels > 2 ? 2 : info.channels;
			dec->sample_rate = info.sample_rate;
			dec->total_pcm_frames = (uint64_t)s->frame_total * (uint64_t)info.samples;
			break;
		}
#endif

		if (codec == MP4_CODEC_ALAC) {
			alac_state_t *s = calloc(1, sizeof(*s));
			if (!s) {
				mp4_close(mp4);
				free(dec);
				return NULL;
			}
			s->mp4 = mp4;
			dec->impl.alac = s;
			// From here on this is no longer an AAC file, and the rest of the
			// module has to know it.
			dec->format = DECODE_FORMAT_ALAC_MP4;

			s->alac = alacdec_open(cfg, cfg_len);
			if (!s->alac) {
				alac_state_free(s);
				free(dec);
				return NULL;
			}

			dec->channels = alacdec_channels(s->alac);
			dec->sample_rate = alacdec_sample_rate(s->alac);

			s->frame_total = mp4_audio_frame_count(s->mp4);
			s->pcm_capacity_frames = alacdec_frame_samples(s->alac);
			s->au_capacity = 8192;
			s->au = malloc(s->au_capacity);
			s->pcm = malloc((size_t)s->pcm_capacity_frames * (size_t)dec->channels * sizeof(int32_t));
			if (!s->au || !s->pcm) {
				alac_state_free(s);
				free(dec);
				return NULL;
			}

			// ALAC does not misreport its rate the way HE-AAC does, so the
			// duration comes from the container with nothing decoded first.
			dec->total_pcm_frames = (uint64_t)(mp4_duration_seconds(s->mp4) * (double)dec->sample_rate);
			break;
		}

		aac_state_t *s = calloc(1, sizeof(*s));
		if (!s) {
			mp4_close(mp4);
			free(dec);
			return NULL;
		}
		s->mp4 = mp4;
		dec->impl.aac = s;

		int asc_len = cfg_len;
		const unsigned char *asc = cfg;
		s->aac = aacdec_open(asc, asc_len);
		if (!s->aac) {
			fprintf(stderr, "decode: AAC not available (%s)\n", aacdec_last_error());
			aac_state_free(s);
			free(dec);
			return NULL;
		}

		s->frame_total = mp4_audio_frame_count(s->mp4);
		s->au_capacity = 8192;
		s->au = malloc(s->au_capacity);
		s->pcm = malloc(AAC_PCM_CAPACITY * sizeof(short));
		if (!s->au || !s->pcm) {
			aac_state_free(s);
			free(dec);
			return NULL;
		}

		// Decode the first frame now rather than trusting the sample
		// description: HE-AAC declares half its real output rate there, and
		// parametric stereo turns a mono core into two channels. What comes
		// back is kept, not thrown away -- it is the start of the book.
		if (!aac_fill(dec)) {
			fprintf(stderr, "decode: no decodable audio in %s\n", filepath);
			aac_state_free(s);
			free(dec);
			return NULL;
		}

		if (dec->sample_rate <= 0)
			dec->sample_rate = mp4_audio_sample_rate(s->mp4);
		if (dec->channels <= 0)
			dec->channels = mp4_audio_channels(s->mp4);

		// The length has to be counted in the decoder's own output rate, which
		// is why it is worked out from seconds instead of from the container's
		// frame count.
		dec->total_pcm_frames = (uint64_t)(mp4_duration_seconds(s->mp4) * (double)dec->sample_rate);
		dec->bitrate_kbps = mp4_audio_bitrate_kbps(s->mp4);

		// The priming and the padding the encoder added, when the file says
		// how much. Only when the decoder runs at the track's own rate: an
		// HE-AAC stream doubles it, and the numbers would need rescaling by
		// rules that differ between encoders.
		uint64_t priming = 0, length = 0;
		uint32_t timescale = 0;
		if (mp4_audio_gapless(s->mp4, &priming, &length, &timescale) && timescale == (uint32_t)dec->sample_rate &&
			priming < (uint64_t)dec->sample_rate && length > 0 && priming + length <= dec->total_pcm_frames + 4096) {
			s->priming = priming;
			s->limit = length;
			uint64_t queued = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t drop = priming < queued ? priming : queued;
			s->pcm_read += (int)drop;
			s->skip_frames = priming - drop;
			dec->total_pcm_frames = length;
		}
		break;
	}

	default:
		free(dec);
		return NULL;
	}

	if (dec->channels <= 0 || dec->sample_rate <= 0) {
		decoder_close(dec);
		return NULL;
	}

	return dec;
}

decode_format_t decoder_format(const decoder_t *dec) {
	return dec ? dec->format : DECODE_FORMAT_UNKNOWN;
}

void decoder_disable_joc(decoder_t *dec) {
#ifndef SONIX_NO_EC3
	if (!dec) {
		return;
	}
	switch (dec->format) {
	case DECODE_FORMAT_EC3:
		if (dec->impl.ec3 && !dec->impl.ec3->joc) {
			dec->impl.ec3->joc_checked = true;
		}
		break;
	case DECODE_FORMAT_EC3_MP4:
		if (dec->impl.ec3m && !dec->impl.ec3m->joc) {
			dec->impl.ec3m->joc_checked = true;
		}
		break;
	case DECODE_FORMAT_EC3_STREAM:
		if (dec->impl.ec3s && !dec->impl.ec3s->joc) {
			dec->impl.ec3s->joc_checked = true;
		}
		break;
	default:
		break;
	}
#else
	(void)dec;
#endif
}

int decoder_channels(const decoder_t *dec) { return dec->channels; }

int decoder_source_bits(const decoder_t *dec) {
	// MP3 and Vorbis have no fixed source depth; 16 is what everything
	// treats them as. FLAC carries its real one.
	if (dec->format == DECODE_FORMAT_FLAC && dec->impl.flac) {
		return (int)dec->impl.flac->bitsPerSample;
	}
	// DSD goes out as 24-bit words in a 32-bit stream: DoP needs exactly 24,
	// sixteen bits of stream plus the marker byte.
	if (dec->format == DECODE_FORMAT_DSD) {
		return 24;
	}
	// A 24-bit AIFF is a hi-res track and has to reach the DAC as one.
	if (dec->format == DECODE_FORMAT_SNDFILE) {
		return sndfile_bits(dec->impl.snd);
	}
	// The same goes for the two newer lossless formats: a 24-bit ALAC or
	// WavPack is a hi-res track and has to be treated as one.
	if (dec->format == DECODE_FORMAT_ALAC_MP4) {
		return alacdec_bits(dec->impl.alac->alac);
	}
	if (dec->format == DECODE_FORMAT_WAVPACK) {
		return wavpackdec_bits(dec->impl.wv);
	}
	if (dec->format == DECODE_FORMAT_APE) {
		return apedec_bits(dec->impl.ape);
	}
	return 16;
}

bool decoder_is_lossy(const decoder_t *dec) {
	if (!dec) {
		return false;
	}
	switch (dec->format) {
	case DECODE_FORMAT_MP3:
	case DECODE_FORMAT_OGG_VORBIS:
	case DECODE_FORMAT_AAC_MP4:
	case DECODE_FORMAT_AAC_ADTS:
	case DECODE_FORMAT_OPUS:
#ifndef SONIX_NO_EC3
	case DECODE_FORMAT_EC3:
	case DECODE_FORMAT_EC3_MP4:
	case DECODE_FORMAT_EC3_STREAM:
#endif
		return true;
	default:
		return false;
	}
}

int decoder_bitrate_kbps(const decoder_t *dec) { return dec ? dec->bitrate_kbps : 0; }

const char *decoder_codec_name(const decoder_t *dec) {
	if (!dec) {
		return "";
	}
	switch (dec->format) {
	case DECODE_FORMAT_MP3:
		return "MP3";
	case DECODE_FORMAT_FLAC:
		return "FLAC";
	case DECODE_FORMAT_OGG_VORBIS:
		return "Vorbis";
	case DECODE_FORMAT_AAC_MP4:
	case DECODE_FORMAT_AAC_ADTS:
		return "AAC";
#ifndef SONIX_NO_EC3
	case DECODE_FORMAT_EC3:
		return dec->impl.ec3 && dec->impl.ec3->eac3 ? "E-AC-3" : "AC-3";
	case DECODE_FORMAT_EC3_MP4:
		return dec->impl.ec3m && dec->impl.ec3m->eac3 ? "E-AC-3" : "AC-3";
	case DECODE_FORMAT_EC3_STREAM:
		return dec->impl.ec3s && dec->impl.ec3s->eac3 ? "E-AC-3" : "AC-3";
#endif
	case DECODE_FORMAT_ALAC_MP4:
		return "ALAC";
	case DECODE_FORMAT_OPUS:
		return "Opus";
	case DECODE_FORMAT_WAVPACK:
		return "WavPack";
	case DECODE_FORMAT_APE:
		return "APE";
	default:
		// DSD has a line of its own (DSD64/DoP), and for the libsndfile
		// formats the right name is the container's, i.e. the extension: say
		// nothing here and let the caller fall back on it.
		return "";
	}
}

bool decoder_passthrough(const decoder_t *dec) {
	return dec && dec->format == DECODE_FORMAT_DSD && !dsd_is_pcm(dec->impl.dsd);
}

bool decoder_dsd_to_pcm(decoder_t *dec) {
	if (!dec || dec->format != DECODE_FORMAT_DSD || !dsd_to_pcm(dec->impl.dsd)) {
		return false;
	}
	dec->sample_rate = dsd_output_rate(dec->impl.dsd);
	dec->total_pcm_frames = dsd_total_frames(dec->impl.dsd);
	return true;
}

int decoder_dsd_multiple(const decoder_t *dec) {
	return (dec && dec->format == DECODE_FORMAT_DSD) ? dsd_multiple(dec->impl.dsd) : 0;
}

int decoder_sample_rate(const decoder_t *dec) { return dec->sample_rate; }

bool decoder_source_span(const decoder_t *dec, char *file, size_t size, double *begin, double *end) {
	if (!dec || dec->growing || dec->buffered || !dec->file[0] || !file || size == 0) {
		return false;
	}
	snprintf(file, size, "%s", dec->file);
	*begin = 0.0;
	*end = 1.0;
	if (dec->cue_frames && dec->total_pcm_frames > 0) {
		double whole = (double)dec->total_pcm_frames;
		*begin = (double)dec->cue_begin / whole;
		*end = (double)(dec->cue_begin + dec->cue_frames) / whole;
	}
	return true;
}

uint64_t decoder_total_pcm_frames(const decoder_t *dec) {
	return dec->cue_frames ? dec->cue_frames : dec->total_pcm_frames;
}

static uint64_t decoder_read_s16_inner(decoder_t *dec, uint64_t frame_count, short *pBuffer);
static uint64_t decoder_read_s32_inner(decoder_t *dec, uint64_t frame_count, int32_t *pBuffer);

// How many frames the window still owes, and the bookkeeping after a read.
// Outside a CUE track both are transparent.
static uint64_t cue_clamp(const decoder_t *dec, uint64_t frame_count) {
	if (!dec->cue_frames) {
		return frame_count;
	}
	uint64_t left = dec->cue_read < dec->cue_frames ? dec->cue_frames - dec->cue_read : 0;
	return frame_count > left ? left : frame_count;
}

static uint64_t cue_took(decoder_t *dec, uint64_t got) {
	if (dec->cue_frames) {
		dec->cue_read += got;
	}
	return got;
}

uint64_t decoder_read_pcm_frames_s16(decoder_t *dec, uint64_t frame_count, short *pBuffer) {
	frame_count = cue_clamp(dec, frame_count);
	if (frame_count == 0) {
		return 0; // the track ends here, even though the file goes on
	}
	return cue_took(dec, decoder_read_s16_inner(dec, frame_count, pBuffer));
}

static uint64_t decoder_read_s16_inner(decoder_t *dec, uint64_t frame_count, short *pBuffer) {
	switch (dec->format) {
	case DECODE_FORMAT_MP3:
		return drmp3_read_pcm_frames_s16(&dec->impl.mp3, frame_count, pBuffer);

	case DECODE_FORMAT_FLAC:
		return drflac_read_pcm_frames_s16(dec->impl.flac, frame_count, pBuffer);

	case DECODE_FORMAT_OGG_VORBIS: {
		int frames_read = stb_vorbis_get_samples_short_interleaved(
			dec->impl.vorbis,
			dec->channels,
			pBuffer,
			(int)(frame_count * (uint64_t)dec->channels));
		return frames_read > 0 ? (uint64_t)frames_read : 0;
	}

	case DECODE_FORMAT_SNDFILE:
		return sndfile_read_s16(dec->impl.snd, frame_count, pBuffer);

	case DECODE_FORMAT_OPUS:
		return opusdec_read_s16(dec->impl.opus, frame_count, pBuffer);

	case DECODE_FORMAT_WAVPACK:
		return wavpackdec_read_s16(dec->impl.wv, frame_count, pBuffer);

	case DECODE_FORMAT_APE:
		return apedec_read_s16(dec->impl.ape, frame_count, pBuffer);

#ifndef SONIX_NO_EC3
	case DECODE_FORMAT_EC3: {
		ec3_state_t *s = dec->impl.ec3;
		uint64_t written = 0;
		while (written < frame_count) {
			if (s->pcm_read >= s->pcm_frames && !ec3_fill(dec))
				break;
			uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t take = frame_count - written;
			if (take > available)
				take = available;
			memcpy(pBuffer + written * (uint64_t)dec->channels,
				   s->pcm + (size_t)s->pcm_read * dec->channels,
				   (size_t)take * dec->channels * sizeof(short));
			s->pcm_read += (int)take;
			written += take;
		}
		return written;
	}

	case DECODE_FORMAT_EC3_MP4: {
		mp4ec3_state_t *s = dec->impl.ec3m;
		uint64_t written = 0;
		while (written < frame_count) {
			if (s->pcm_read >= s->pcm_frames && !mp4ec3_fill(dec))
				break;
			uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t take = frame_count - written;
			if (take > available)
				take = available;
			memcpy(pBuffer + written * (uint64_t)dec->channels,
				   s->pcm + (size_t)s->pcm_read * dec->channels,
				   (size_t)take * dec->channels * sizeof(short));
			s->pcm_read += (int)take;
			written += take;
		}
		return written;
	}

	case DECODE_FORMAT_EC3_STREAM: {
		ec3stream_state_t *s = dec->impl.ec3s;
		uint64_t written = 0;
		while (written < frame_count) {
			if (s->pcm_read >= s->pcm_frames && !ec3stream_fill(dec))
				break;
			uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t take = frame_count - written;
			if (take > available)
				take = available;
			memcpy(pBuffer + written * (uint64_t)dec->channels,
				   s->pcm + (size_t)s->pcm_read * dec->channels,
				   (size_t)take * dec->channels * sizeof(short));
			s->pcm_read += (int)take;
			written += take;
		}
		return written;
	}
#endif

	case DECODE_FORMAT_ALAC_MP4: {
		// The samples are already left-justified in 32 bits: they are narrowed
		// here, while the S32 route takes them as they are.
		alac_state_t *s = dec->impl.alac;
		uint64_t written = 0;
		while (written < frame_count) {
			if (s->pcm_read >= s->pcm_frames && !alac_fill(dec))
				break;
			uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t take = frame_count - written;
			if (take > available)
				take = available;
			const int32_t *src = s->pcm + (size_t)s->pcm_read * dec->channels;
			short *dst = pBuffer + written * (uint64_t)dec->channels;
			uint64_t samples = take * (uint64_t)dec->channels;
			for (uint64_t i = 0; i < samples; i++) {
				dst[i] = (short)(src[i] >> 16);
			}
			s->pcm_read += (int)take;
			written += take;
		}
		return written;
	}

	case DECODE_FORMAT_AAC_ADTS: {
		uint64_t written = 0;
		if (dec->buffered) {
			adtsb_state_t *s = dec->impl.adtsb;
			while (written < frame_count) {
				if (s->pcm_read >= s->pcm_frames && !adtsb_fill(dec))
					break;
				uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
				uint64_t take = frame_count - written;
				if (take > available)
					take = available;
				memcpy(pBuffer + written * (uint64_t)dec->channels,
					   s->pcm + (size_t)s->pcm_read * dec->channels,
					   (size_t)take * dec->channels * sizeof(short));
				s->pcm_read += (int)take;
				written += take;
			}
			return written;
		}
		adts_state_t *s = dec->impl.adts;
		while (written < frame_count) {
			if (s->pcm_read >= s->pcm_frames && !adts_fill(dec))
				break;
			uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t take = frame_count - written;
			if (take > available)
				take = available;
			memcpy(pBuffer + written * (uint64_t)dec->channels, s->pcm + (size_t)s->pcm_read * dec->channels,
				   (size_t)take * dec->channels * sizeof(short));
			s->pcm_read += (int)take;
			written += take;
		}
		return written;
	}

	case DECODE_FORMAT_AAC_MP4: {
		aac_state_t *s = dec->impl.aac;
		uint64_t written = 0;
		if (s->limit) {
			uint64_t left = s->pos < s->limit ? s->limit - s->pos : 0;
			if (frame_count > left)
				frame_count = left;
		}
		while (written < frame_count) {
			if (s->pcm_read >= s->pcm_frames && !aac_fill(dec))
				break;
			uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t take = frame_count - written;
			if (take > available)
				take = available;
			memcpy(pBuffer + written * (uint64_t)dec->channels, s->pcm + (size_t)s->pcm_read * dec->channels,
				   (size_t)take * dec->channels * sizeof(short));
			s->pcm_read += (int)take;
			written += take;
		}
		s->pos += written;
		return written;
	}

	default:
		return 0;
	}
}

uint64_t decoder_read_pcm_frames_s32(decoder_t *dec, uint64_t frame_count, int32_t *pBuffer) {
	frame_count = cue_clamp(dec, frame_count);
	if (frame_count == 0) {
		return 0;
	}
	return cue_took(dec, decoder_read_s32_inner(dec, frame_count, pBuffer));
}

static uint64_t decoder_read_s32_inner(decoder_t *dec, uint64_t frame_count, int32_t *pBuffer) {
	switch (dec->format) {
	case DECODE_FORMAT_DSD:
		return dsd_read(dec->impl.dsd, frame_count, pBuffer);

	case DECODE_FORMAT_SNDFILE:
		// libsndfile left-justifies into the int, which is the same contract
		// dr_flac keeps and the same one the S32 output path expects.
		return sndfile_read_s32(dec->impl.snd, frame_count, pBuffer);

	case DECODE_FORMAT_FLAC:
		// dr_flac hands the source samples left-justified in 32 bits: a
		// 24-bit stream keeps all 24 bits, exactly what S32 playback wants.
		return drflac_read_pcm_frames_s32(dec->impl.flac, frame_count, pBuffer);

	case DECODE_FORMAT_WAVPACK:
		// Same contract: left-justified by the wrapper.
		return wavpackdec_read_s32(dec->impl.wv, frame_count, pBuffer);

	case DECODE_FORMAT_APE:
		return apedec_read_s32(dec->impl.ape, frame_count, pBuffer);

	case DECODE_FORMAT_ALAC_MP4: {
		// Here the decoder already produces what is wanted, so this is a plain
		// copy -- no widening and no loss of the low bits.
		alac_state_t *s = dec->impl.alac;
		uint64_t written = 0;
		while (written < frame_count) {
			if (s->pcm_read >= s->pcm_frames && !alac_fill(dec))
				break;
			uint64_t available = (uint64_t)(s->pcm_frames - s->pcm_read);
			uint64_t take = frame_count - written;
			if (take > available)
				take = available;
			memcpy(pBuffer + written * (uint64_t)dec->channels, s->pcm + (size_t)s->pcm_read * dec->channels,
				   (size_t)take * dec->channels * sizeof(int32_t));
			s->pcm_read += (int)take;
			written += take;
		}
		return written;
	}

	default: {
		// 16-bit sources: decode into the front of the same buffer, then widen
		// in place from the end backwards -- position i's write only ever lands
		// on narrow slots 2i/2i+1, both at or past everything still unread.
		short *narrow = (short *)pBuffer;
		uint64_t frames_read = decoder_read_pcm_frames_s16(dec, frame_count, narrow);
		uint64_t got = frames_read * (uint64_t)dec->channels;
		for (uint64_t i = got; i-- > 0;) {
			int32_t wide = (int32_t)narrow[i] << 16;
			pBuffer[i] = wide;
		}
		return frames_read;
	}
	}
}

uint64_t decoder_seekable_limit(decoder_t *dec) {
	if (dec && dec->buffered) {
		return 0;
	}
	if (!dec || dec->total_pcm_frames == 0) {
		return 0;
	}
	if (!dec->growing) {
		return dec->total_pcm_frames;
	}

	long done = 0, total = 0;
	if (!growfile_span(dec->growing, &done, &total) || total <= 0) {
		return dec->total_pcm_frames; // no longer growing: it is all there
	}

	// The ratio of bytes to time on a FLAC is not exact -- blocks compress
	// differently -- so a margin is kept: better to stop a little short and
	// succeed than to aim at the limit and fail.
	double share = (double)done / (double)total;
	return (uint64_t)((double)dec->total_pcm_frames * share * 0.90);
}

bool decoder_is_growing(const decoder_t *dec) {
	if (!dec || !dec->growing) {
		return false;
	}
	// `growing` stays attached even once the download has finished: what
	// matters is whether it is still growing now.
	long done = 0, total = 0;
	return growfile_span((growfile_t *)dec->growing, &done, &total) && total > 0;
}

bool decoder_grow_span(decoder_t *dec, long *done, long *total) {
	if (!dec || !dec->growing) {
		return false;
	}
	return growfile_span(dec->growing, done, total);
}

bool decoder_take_starved(decoder_t *dec) {
	if (!dec || !dec->growing) {
		return false;
	}
	return growfile_take_starved(dec->growing);
}

int decoder_seek_to_frame(decoder_t *dec, uint64_t frame_index) {
	if (dec && dec->buffered) {
		return 0; // no network restart/whole-track decode for a RAM stream seek
	}
	if (!dec)
		return 0;

	// Inside a CUE track the caller counts from the start of the TRACK; the
	// decoder counts from the start of the FILE.
	if (dec->cue_frames) {
		if (frame_index > dec->cue_frames) {
			frame_index = dec->cue_frames;
		}
		dec->cue_read = frame_index;
		frame_index += dec->cue_begin;
	}

	// A still-downloading file cannot be seeked past where it has got to, so
	// the request is clamped to the furthest point that can really be served.
	//
	// Needed because the decoders' binary search asks for positions scattered
	// across the whole file, and an unclamped one parks the audio thread waiting
	// for bytes minutes away.
	//
	// Callers should have clamped already (decoder_seekable_limit); this is the
	// second turn of the key, for the ones that forget.
	uint64_t limit = decoder_seekable_limit(dec);
	if (limit > 0 && frame_index > limit) {
		frame_index = limit;
	}

	switch (dec->format) {
	case DECODE_FORMAT_MP3: {
		// The index, built on the first seek. Without it dr_mp3 decodes from
		// where it is to where it was asked, stalling the audio thread for
		// seconds; with it, at most MP3_INDEX_SECONDS are left to decode.
		mp3_index_t *ix = &dec->mp3_index;
		bool stale = ix->count > 0 && dec->growing && frame_index > ix->points[ix->count - 1].pcmFrameIndex &&
					 mp3_available_bytes(dec) > ix->scanned_bytes;
		long start = (long)dec->impl.mp3.streamStartOffset;
		long avail = ix->count == 0 && !dec->growing ? mp3_available_bytes(dec) : 0;
		if (ix->count == 0 && avail - start > MP3_ASYNC_BYTES) {
			// A long file: see mp3_index_async(). The index when the thread has
			// finished it, otherwise a point worked out on the spot.
			if (!mp3_index_take(dec)) {
				drmp3_seek_point p;
				bool quick = frame_index > 0 && mp3_quick_point(dec, frame_index, &p);
				if (ix->cbr == 0 && !ix->failed) {
					mp3_index_async(dec, start, avail);
				}
				if (quick) {
					ix->quick[0] = mp3_start_point(start);
					ix->quick[1] = p;
					drmp3_bind_seek_table(&dec->impl.mp3, 2, ix->quick);
				} else {
					drmp3_bind_seek_table(&dec->impl.mp3, 0, NULL);
				}
			}
		} else if (ix->count == 0 || stale) {
			mp3_index_build(dec);
		}
		return (int)drmp3_seek_to_pcm_frame(&dec->impl.mp3, frame_index);
	}

	case DECODE_FORMAT_FLAC:
		return (int)drflac_seek_to_pcm_frame(dec->impl.flac, frame_index);

	case DECODE_FORMAT_OGG_VORBIS:
		return stb_vorbis_seek(dec->impl.vorbis, (unsigned int)frame_index);

	case DECODE_FORMAT_DSD:
		return dsd_seek(dec->impl.dsd, frame_index) ? 1 : 0;

	case DECODE_FORMAT_SNDFILE:
		return sndfile_seek(dec->impl.snd, frame_index) ? 1 : 0;

	case DECODE_FORMAT_OPUS:
		return opusdec_seek(dec->impl.opus, frame_index) ? 1 : 0;

	case DECODE_FORMAT_WAVPACK:
		return wavpackdec_seek(dec->impl.wv, frame_index) ? 1 : 0;

	case DECODE_FORMAT_APE:
		return apedec_seek(dec->impl.ape, frame_index) ? 1 : 0;

#ifndef SONIX_NO_EC3
	case DECODE_FORMAT_EC3: {
		ec3_state_t *s = dec->impl.ec3;
		if (!s || s->frame_count == 0 || s->joc)
			return 0;
		uint64_t target = frame_index;
		if (target >= dec->total_pcm_frames)
			target = dec->total_pcm_frames ? dec->total_pcm_frames - 1 : 0;
		// The frame that contains `target`; frame_cum[i] is the sample count
		// after frame i, so this is the first whose cumulative count passes it.
		uint32_t lo = 0, hi = s->frame_count;
		while (lo < hi) {
			uint32_t mid = lo + (hi - lo) / 2;
			if ((uint64_t)s->frame_cum[mid] <= target)
				lo = mid + 1;
			else
				hi = mid;
		}
		uint32_t first = lo < s->frame_count ? lo : s->frame_count - 1;
		// Run-up: AC-3 keeps delay and overlap state across frames, and the
		// decoder converges to the reference output after 15 frames (measured
		// against a full decode). Start 16 early and drop the extra samples.
		uint32_t start = first > 16 ? first - 16 : 0;
		uint64_t before = start ? (uint64_t)s->frame_cum[start - 1] : 0;
		s->index = start;
		s->pcm_frames = 0;
		s->pcm_read = 0;
		s->skip = target > before ? (uint32_t)(target - before) : 0;
		return 1;
	}

	case DECODE_FORMAT_EC3_MP4: {
		mp4ec3_state_t *s = dec->impl.ec3m;
		if (!s || s->frame_total == 0 || dec->sample_rate <= 0 || s->joc)
			return 0;
		uint64_t target = frame_index;
		if (target >= dec->total_pcm_frames)
			target = dec->total_pcm_frames ? dec->total_pcm_frames - 1 : 0;
		double secs = (double)target / (double)dec->sample_rate;
		uint32_t at = mp4_frame_at_time(s->mp4, secs);
		if (at >= s->frame_total)
			at = s->frame_total - 1;
		uint32_t start = at > 16 ? at - 16 : 0;
		double start_sec = mp4_frame_time(s->mp4, start);
		uint64_t start_frame = start_sec > 0
					   ? (uint64_t)(start_sec * (double)dec->sample_rate + 0.5)
					   : (uint64_t)start * (uint64_t)s->frame_samples;
		s->frame_index = start;
		s->pcm_frames = 0;
		s->pcm_read = 0;
		s->skip = target > start_frame ? (uint32_t)(target - start_frame) : 0;
		return 1;
	}
#endif

	case DECODE_FORMAT_ALAC_MP4: {
		alac_state_t *s = dec->impl.alac;
		if (s->buffered) {
			return 0; // the ring has no index to seek by, and no rewind
		}
		if (dec->sample_rate <= 0)
			return 0;

		// No run-up, unlike AAC: every ALAC access unit decodes on its own, so
		// this jumps straight to the right one and drops the samples that sit
		// before the requested point.
		double target = (double)frame_index / (double)dec->sample_rate;
		uint32_t at = mp4_frame_at_time(s->mp4, target);

		s->frame_index = at;
		s->pcm_frames = 0;
		s->pcm_read = 0;

		double from_time = mp4_frame_time(s->mp4, at);
		double ahead = target - from_time;
		s->skip_frames = ahead > 0 ? (uint64_t)(ahead * (double)dec->sample_rate) : 0;
		return 1;
	}

	case DECODE_FORMAT_AAC_ADTS: {
		if (dec->buffered) {
			return 0; // the ring has no index to seek by, and no rewind
		}
		adts_state_t *s = dec->impl.adts;
		if (dec->sample_rate <= 0 || s->mark_count == 0) {
			return 0;
		}

		// Samples per frame: the real figure once the decoder has spoken,
		// otherwise the textbook one.
		int per_frame = s->sized ? aacdec_frame_size(s->aac) : 1024;
		if (per_frame <= 0) {
			per_frame = 1024;
		}

		// The frame covering the requested point, and the bookmark just before
		// it: the restart happens there, with a few frames of run-up because a
		// freshly flushed decoder takes a moment to produce correct output.
		uint32_t want = (uint32_t)(frame_index / (uint64_t)per_frame);
		uint32_t run_up = want > ADTS_SEEK_RUNUP ? ADTS_SEEK_RUNUP : want;
		uint32_t from = want - run_up;
		int mark = (int)(from / (uint32_t)s->mark_stride);
		if (mark >= s->mark_count) {
			mark = s->mark_count - 1;
		}
		uint32_t at_frame = (uint32_t)mark * (uint32_t)s->mark_stride;

		if (fseek(s->f, s->marks[mark], SEEK_SET) != 0) {
			return 0;
		}

		aacdec_flush(s->aac);
		s->in_have = 0;
		s->in_used = 0;
		s->pcm_frames = 0;
		s->pcm_read = 0;

		// Samples remain between the bookmark and the requested point: they are
		// decoded and thrown away, as on the MP4 route.
		uint64_t from_sample = (uint64_t)at_frame * (uint64_t)per_frame;
		s->skip_frames = frame_index > from_sample ? frame_index - from_sample : 0;
		return 1;
	}

	case DECODE_FORMAT_AAC_MP4: {
		aac_state_t *s = dec->impl.aac;
		if (dec->sample_rate <= 0)
			return 0;

		// The container's clock includes the priming.
		double target = (double)(frame_index + s->priming) / (double)dec->sample_rate;
		s->pos = frame_index;
		uint32_t at = mp4_frame_at_time(s->mp4, target);
		// Two access units of run-up: a decoder that has just been cleared
		// needs a frame or two before its output is right, and the overlap
		// window of the one before matters as well.
		uint32_t from = at > 2 ? at - 2 : 0;

		aacdec_flush(s->aac);
		s->frame_index = from;
		s->pcm_frames = 0;
		s->pcm_read = 0;

		double from_time = mp4_frame_time(s->mp4, from);
		double ahead = target - from_time;
		s->skip_frames = ahead > 0 ? (uint64_t)(ahead * (double)dec->sample_rate) : 0;
		return 1;
	}

	default:
		return 0;
	}
}

void decoder_close(decoder_t *dec) {
	if (!dec)
		return;

	// The decoder first, the file handle after: while the decoder is alive it
	// keeps reading through it.
	growfile_t *growing = dec->growing;

	switch (dec->format) {
	case DECODE_FORMAT_MP3:
		// The seek table belongs to this module: dr_mp3 holds the pointer and
		// never frees it. Unbind before closing, then free.
		drmp3_bind_seek_table(&dec->impl.mp3, 0, NULL);
		mp3_index_stop(&dec->mp3_index); // the background build reads the same file
		drmp3_uninit(&dec->impl.mp3);
		mp3_index_free(&dec->mp3_index);
		break;
	case DECODE_FORMAT_FLAC:
		drflac_close(dec->impl.flac);
		break;
	case DECODE_FORMAT_OGG_VORBIS:
		stb_vorbis_close(dec->impl.vorbis);
		break;
	case DECODE_FORMAT_AAC_MP4:
		aac_state_free(dec->impl.aac);
		break;
	case DECODE_FORMAT_AAC_ADTS:
		if (dec->buffered) {
			adtsb_state_free(dec->impl.adtsb);
		} else {
			adts_state_free(dec->impl.adts);
		}
		break;
	case DECODE_FORMAT_ALAC_MP4:
		alac_state_free(dec->impl.alac);
		break;
	case DECODE_FORMAT_OPUS:
		opusdec_close(dec->impl.opus);
		break;
	case DECODE_FORMAT_WAVPACK:
		wavpackdec_close(dec->impl.wv);
		break;
	case DECODE_FORMAT_APE:
		apedec_close(dec->impl.ape);
		break;
#ifndef SONIX_NO_EC3
	case DECODE_FORMAT_EC3:
		ec3_state_free(dec->impl.ec3);
		break;
	case DECODE_FORMAT_EC3_MP4:
		mp4ec3_state_free(dec->impl.ec3m);
		break;
	case DECODE_FORMAT_EC3_STREAM:
		ec3stream_state_free(dec->impl.ec3s);
		break;
#endif
	case DECODE_FORMAT_DSD:
		dsd_close(dec->impl.dsd);
		break;
	case DECODE_FORMAT_SNDFILE:
		sndfile_close(dec->impl.snd);
		break;
	default:
		break;
	}

	growfile_close(growing);
	if (dec->buffered) {
		release_buffered(dec->buffered, dec->path);
	}
	free(dec);
}
