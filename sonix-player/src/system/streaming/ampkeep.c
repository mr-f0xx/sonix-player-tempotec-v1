#include "ampkeep.h"
#include "ampstream.h"

#include "amphls.h"
#include "ampfp4.h"
#include "ampfairplay.h"
#include "ampkey.h"
#include "ampnative.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/gui/shell/gui.h"
#include "src/system/net/http.h"
#include "src/system/streaming/podcastdl.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// The Apple twin of streamkeep's copy: the hard part is that there is no
// file to copy. Every piece of the finished track arrives encrypted, so the
// download is an assembly line: dispatch -> playlist -> init rewrite ->
// segment fetch -> native sample decrypt (SPC->CKC->key/IV)
// -> splice back -> append. See ampkeep.h for the destination layout.

#define AMPKEEP_PART_SUFFIX ".part"
// One batch of ciphertext runs; 128 samples is the WV2D frame budget, and a
// segment's worth of protected ranges stays far under this.
#define AMPKEEP_BATCH_MAX 128
// The batch's protected-range scratch: a lossless ALAC frame is ~16 KB, so
// 2 MB still fills a whole 128-sample batch while keeping the download's
// working set inside the device's scratch budget.
#define AMPKEEP_CONCAT_SIZE (2 * 1024 * 1024)
// A media segment is a few seconds of AAC -- a few hundred kilobytes -- or
// fifteen seconds of 24-bit ALAC: 5.8 MB at 96 kHz. Downloads run one
// segment at a time, so a generous ceiling keeps every fetch bounded.
#define AMPKEEP_SEG_MAX (8 * 1024 * 1024)
// The file's reserved table area: stsz dominates at 4 bytes per sample, so
// 64 KB carries ~16k samples -- a 22-minute 24/192 track. Finalization
// overwrites the region; an overflow fails the download honestly rather
// than shipping boxes that lie about their sizes.
#define AMPKEEP_TABLES_RESERVE (64 * 1024)

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static bool running;
static char last_error_text[192];

static void remember_error(const char *message) {
	pthread_mutex_lock(&lock);
	snprintf(last_error_text, sizeof(last_error_text), "%s", message ? message : "");
	pthread_mutex_unlock(&lock);
}

bool ampkeep_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = running;
	pthread_mutex_unlock(&lock);
	return busy;
}

bool ampkeep_last_error(char *out, size_t out_size) {
	pthread_mutex_lock(&lock);
	bool have = last_error_text[0] != '\0';
	if (have) {
		snprintf(out, out_size, "%s", last_error_text);
		last_error_text[0] = '\0';
	}
	pthread_mutex_unlock(&lock);
	return have;
}

// ---------------------------------------------------------------------------
// small pieces
// ---------------------------------------------------------------------------

// Every folder on the way to the path, made. The card may never have held an
// Apple Music album, so <sd>/Music/Apple Music/<artist>/<album> is four
// levels of nothing. The path itself is the file and stops one level short.
static bool make_dirs(const char *path) {
	char work[768];
	snprintf(work, sizeof(work), "%s", path);
	char *leaf = strrchr(work, '/');
	if (!leaf || leaf == work) {
		return false;
	}
	*leaf = '\0';
	for (char *p = work + 1; *p; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		if (mkdir(work, 0755) != 0 && errno != EEXIST) {
			return false;
		}
		*p = '/';
	}
	return mkdir(work, 0755) == 0 || errno == EEXIST;
}

// <card>/Music/Apple Music/<artist>/<album>/<nn> <title>.m4a
static bool destination_path(const ampapi_song_t *song, char *out, size_t size) {
	const char *sd = storage_sd_root();
	if (!sd || !sd[0]) {
		out[0] = '\0';
		return false;
	}
	char name_artist[160], name_album[160], name_title[160];
	podcastdl_safe_name(song->artist[0] ? song->artist : "Unknown artist", "Unknown",
						name_artist, sizeof(name_artist));
	podcastdl_safe_name(song->album[0] ? song->album : "Unknown album", "Unknown",
						name_album, sizeof(name_album));
	podcastdl_safe_name(song->title[0] ? song->title : "Track", "Track", name_title,
						sizeof(name_title));
	snprintf(out, size, "%s/Music/Apple Music/%s/%s/%s.m4a", sd, name_artist, name_album,
			 name_title);
	return out[0] != '\0';
}

// The dispatch points at P<adam>_lossy.m3u8, whose variant list has no ALAC
// or Atmos rendition; the same directory's P<adam>_default.m3u8 carries them.
// Rewrites only the basename, leaving scheme, host and directory untouched.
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

// One bounded HTTP fetch into a malloc'd buffer.
static bool fetch_url_range(const char *url, const char *content_type, const char *extra_headers,
							size_t cap, uint8_t **out, size_t *out_len, char *error,
							size_t error_size);

static bool fetch_url(const char *url, const char *content_type, size_t cap, uint8_t **out,
					  size_t *out_len, char *error, size_t error_size) {
	return fetch_url_range(url, content_type, NULL, cap, out, out_len, error, error_size);
}

// The same fetch with an optional Range header: the init segment of an
// Apple playlist is a byte range of the _m.mp4 like every media slice --
// a plain GET returns the whole file, fragments and all.
static bool fetch_url_range(const char *url, const char *content_type, const char *extra_headers,
							size_t cap, uint8_t **out, size_t *out_len, char *error,
							size_t error_size) {
	http_req_t req = {.method = "GET",
					  .content_type = content_type,
					  .extra_headers = extra_headers,
					  .no_https_downgrade = true};
	int status = 0;
	if (!http_request(url, &req, (char **)out, out_len, cap, 30, &status) ||
		(status != 200 && status != 206)) {
		snprintf(error, error_size, "amp_fetch_http_%d", status);
		return false;
	}
	return *out != NULL;
}

// ---------------------------------------------------------------------------
// the plain init segment: swap the encrypted sample entry for a bare mp4a
// ---------------------------------------------------------------------------

// Box walkers for the init segment. The entry we are after:
//   moov/trak/mdia/minf/stbl/stsd/<entry>  -- an 'mp4a' whose children carry
//   'sinfr' (Apple's FairPlay scheme info) instead of an 'esds'. The rewrite
//   keeps the entry's 36 fixed bytes and appends a plain esds built from the
//   AudioSpecificConfig ampfp4 already parsed. Sample sizes and offsets are
//   untouched: the media segments splice back byte-for-byte.
typedef struct {
	const uint8_t *data;
	size_t len;
} box_t;

__attribute__((unused)) static bool box_at(const uint8_t *p, size_t avail, box_t *out, size_t *consumed) {
	if (avail < 8) {
		return false;
	}
	uint32_t size = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
					p[3];
	if (size < 8 || size > avail) {
		return false;
	}
	out->data = p;
	out->len = size;
	*consumed = size;
	return memcmp(p + 4, "moov", 4) == 0 || memcmp(p + 4, "trak", 4) == 0 ||
		   memcmp(p + 4, "mdia", 4) == 0 || memcmp(p + 4, "minf", 4) == 0 ||
		   memcmp(p + 4, "stbl", 4) == 0 || memcmp(p + 4, "stsd", 4) == 0;
}

// Finds the first sample entry inside stsd (children start after the
// full-box header and the entry count).
static bool stsd_entry(const box_t *stsd, box_t *entry) {
	// stsd payload: version/flags (4), entry_count (4), then entries. The
	// first entry is the sample entry -- "encv" for a FairPlay stream, so
	// the container-whitelist box_at() would reject it; the size field is
	// trusted after the ampfp4 parse already validated the box tree.
	if (stsd->len < 24) {
		return false;
	}
	uint32_t size = ((uint32_t)stsd->data[16] << 24) |
					((uint32_t)stsd->data[17] << 16) |
					((uint32_t)stsd->data[18] << 8) |
					stsd->data[19];
	if (size < 8 || (size_t)size + 16 > stsd->len) {
		return false;
	}
	entry->data = stsd->data + 16;
	entry->len = size;
	return true;
}

// Appends the esds box for `asc` to a growable buffer: the plain description
// the decoder reads once the FairPlay scheme info is gone.
static void append_esds(uint8_t **buf, size_t *len, size_t *cap, const unsigned char *asc,
						int asc_len, int track_id) {
	// DecoderSpecificInfo (tag 0x05) wraps the ASC.
	size_t dsi_len = (size_t)asc_len;
	// DecoderConfigDescriptor (tag 0x04): header fields + the DSI child.
	size_t dcd_len = 13 + 2 + dsi_len;
	// ES_Descriptor (tag 0x03): ES_ID + flags + the DCD child.
	size_t es_len = 3 + 2 + dcd_len;
	// esds box: header + version/flags + the ES descriptor.
	size_t need = 8 + 4 + 2 + es_len + 8; // +8 slack for length overflows
	if (*len + need > *cap) {
		*cap = (*len + need) * 2;
		*buf = realloc(*buf, *cap);
	}
	uint8_t *p = *buf + *len;
	uint8_t *at = p;
	uint32_t box_size = (uint32_t)(8 + 4 + 2 + es_len);
	*at++ = (uint8_t)(box_size >> 24);
	*at++ = (uint8_t)(box_size >> 16);
	*at++ = (uint8_t)(box_size >> 8);
	*at++ = (uint8_t)box_size;
	memcpy(at, "esds", 4);
	at += 4;
	*at++ = 0; // version/flags
	*at++ = 0;
	*at++ = 0;
	*at++ = 0;
	*at++ = 0x03;							  // ES_Descriptor tag
	*at++ = (uint8_t)es_len;				  // one length byte: all inside
	*at++ = (uint8_t)(track_id >> 8);		  // ES_ID
	*at++ = (uint8_t)track_id;
	*at++ = 0;								  // flags
	*at++ = 0x04;							  // DecoderConfigDescriptor tag
	*at++ = (uint8_t)dcd_len;
	*at++ = 0x40;							  // objectTypeIndication: MPEG-4 Audio
	*at++ = 0x15;							  // streamType: audio << 2 | reserved
	*at++ = 0; *at++ = 0; *at++ = 0;		  // bufferSizeDB
	*at++ = 0; *at++ = 0; *at++ = 0; *at++ = 0; // maxBitrate
	*at++ = 0; *at++ = 0; *at++ = 0; *at++ = 0; // avgBitrate
	*at++ = 0x05;							  // DecoderSpecificInfo tag
	*at++ = (uint8_t)dsi_len;
	memcpy(at, asc, (size_t)asc_len);
	*len += (size_t)(box_size);
	(void)p;
}

// Rewrites the init segment: the audio sample entry loses its FairPlay
// children and gains a plain esds. Everything else (ftyp, mvhd, the track
// header, the tfdt machinery the segments rely on) is copied verbatim.
static bool plain_init(const uint8_t *init, size_t init_len, const ampfp4_init_t *parsed,
					   const ampapi_song_t *song, uint8_t **out, size_t *out_len,
					   char *error, size_t error_size) {
	(void)song;
	/* ampfp4_parse_init already walked trak/mdia/minf/stbl and recorded
	 * where the stsd box lives -- the top-level walk here could never
	 * see it (the stsd sits five boxes deep). The recorded offset points
	 * at the stsd payload (after the 8-byte box header); the box_t here
	 * wants the box, header included. */
	if (parsed->stsd_offset < 8 || parsed->stsd_len < 8 ||
		parsed->stsd_offset + parsed->stsd_len > init_len) {
		snprintf(error, error_size, "amp_init_no_stsd");
		return false;
	}
	box_t stsd = {init + parsed->stsd_offset - 8, parsed->stsd_len + 8};
	box_t entry;
	if (!stsd_entry(&stsd, &entry) || entry.len < 36) {
		snprintf(error, error_size, "amp_init_no_entry");
		return false;
	}

	// The rewritten entry: same 8+36 header bytes, plain esds child.
	size_t entry_header = 36; // box header + AudioSampleEntry fixed fields
	uint8_t *children = NULL;
	size_t children_len = 0, children_cap = 0;
	if (parsed->is_ec3) {
		// E-AC-3 and AC-3 are self-describing: the syncframes carry the
		// configuration, so the plain entry has no esds or dac3/dec3 child.
		// The type is the one the frma named, not the `enca` wrapper.
	} else if (parsed->is_alac) {
		// The ALAC stream: the plain sample entry carries the 24-byte
		// ALACSpecificConfig in an `alac` box (version/flags + config),
		// not an esds.
		size_t alac_box_len = 8 + 4 + 24;
		children = malloc(alac_box_len);
		if (!children) {
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		children_len = alac_box_len;
		uint32_t be = (uint32_t)alac_box_len;
		children[0] = (uint8_t)(be >> 24);
		children[1] = (uint8_t)(be >> 16);
		children[2] = (uint8_t)(be >> 8);
		children[3] = (uint8_t)be;
		memcpy(children + 4, "alac", 4);
		memset(children + 8, 0, 4); // version/flags
		memcpy(children + 12, parsed->alac_cookie, 24);
	} else {
		append_esds(&children, &children_len, &children_cap, parsed->asc,
					parsed->asc_len, parsed->track_id);
	}
	size_t new_entry_len = entry_header + children_len;

	// The stsd carries two descriptions on Apple's streams: the prefetch
	// one (entry.data) and the FairPlay one right behind it. The plain
	// rewrite keeps exactly one entry, so the second description's bytes
	// leave with it.
	// The delta comes from the stsd box itself: the new box = the header(8)
	// + the ver/flags(4) + the count(4) + the one plain entry; the old box =
	// stsd.len (the header + the ver/flags + the count + the N entries).
	size_t new_stsd_len = 8 + 8 + new_entry_len;
	int64_t delta = (int64_t)new_stsd_len - (int64_t)stsd.len;

	size_t new_len = init_len + (size_t)delta;
	uint8_t *buf = malloc(new_len);
	if (!buf) {
		free(children);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	const uint8_t *entry_begin = entry.data;
	size_t before = (size_t)(entry_begin - init);
	memcpy(buf, init, before);
	// entry header: size + type + the fixed fields, copied as they are --
	// but the type drops its encryption marker ("enca"/"drms" -> "mp4a"),
	// otherwise the decoder refuses the plain stream
	memcpy(buf + before, entry_begin, entry_header);
	if (memcmp(buf + before + 4, "enca", 4) == 0 ||
		memcmp(buf + before + 4, "drms", 4) == 0) {
		const char *plain = parsed->is_alac ? "alac"
						   : parsed->is_ec3 ? (parsed->eac3 ? "ec-3" : "ac-3")
											: "mp4a";
		memcpy(buf + before + 4, plain, 4);
	}
	// patch the entry size
	uint32_t be_size = (uint32_t)new_entry_len;
	buf[before + 0] = (uint8_t)(be_size >> 24);
	buf[before + 1] = (uint8_t)(be_size >> 16);
	buf[before + 2] = (uint8_t)(be_size >> 8);
	buf[before + 3] = (uint8_t)be_size;
	memcpy(buf + before + entry_header, children, children_len);
	// The tail resumes past the second description: the entry count is
	// rewritten to 1 below, and the second entry's bytes are gone.
	size_t old_stsd_end = (size_t)(stsd.data - init) + stsd.len;
	size_t tail_src = old_stsd_end;
	memcpy(buf + before + new_entry_len, init + tail_src,
		   init_len - tail_src);
	free(children);

	// The moov/trak sizes above the entries shrink by the same delta; walk
	// the container hierarchy and patch each level's size. The init segment
	// opens with the ftyp, then the moov nests the rest.
	size_t level[7];
	uint32_t lsize[7];
	memset(level, 0, sizeof(level));
	memset(lsize, 0, sizeof(lsize));
	static const char *chain[] = {"moov", "trak", "mdia", "minf", "stbl", "stsd"};
	// level 0: the ftyp (the size unchanged), level 1: the moov...
	{
		uint32_t fsz = ((uint32_t)buf[0] << 24) | ((uint32_t)buf[1] << 16) |
					   ((uint32_t)buf[2] << 8) | buf[3];
		level[0] = 0;
		lsize[0] = fsz;
	}
	size_t parent_payload = lsize[0]; // the moov starts right after the ftyp
	int depth = 1;
	int max_set = 0; // the deepest level the walk actually recorded
	while (depth <= 6) {
		size_t at = parent_payload;
		uint32_t sz = ((uint32_t)buf[at] << 24) | ((uint32_t)buf[at + 1] << 16) |
					  ((uint32_t)buf[at + 2] << 8) | buf[at + 3];
		// The bounds are the ORIGINAL init's: every box the walk touches
		// sits before the stsd, where the copy still has the original
		// layout. The moov's own size only shrinks after the walk, so
		// testing it against new_len here would break the walk before it
		// recorded anything.
		if (sz < 8 || at + sz > init_len) {
			break;
		}
		bool in_chain = memcmp(buf + at + 4, chain[depth - 1], 4) == 0;
		if (!in_chain) {
			break;
		}
		level[depth] = at;
		lsize[depth] = sz;
		max_set = depth;
		if (depth == 6) {
			break;
		}
		// descend: the child's payload = this box's payload, and its first
		// child may be the next chain link; walk the children until found
		size_t child_at = at + 8;
		size_t child_end = at + sz;
		int found = 0;
		while (child_at + 8 <= child_end) {
			uint32_t csz = ((uint32_t)buf[child_at] << 24) |
						   ((uint32_t)buf[child_at + 1] << 16) |
						   ((uint32_t)buf[child_at + 2] << 8) |
						   buf[child_at + 3];
			if (csz < 8 || child_at + csz > child_end) {
				break;
			}
			if (memcmp(buf + child_at + 4, chain[depth], 4) == 0) {
				found = 1;
				break;
			}
			child_at += csz;
		}
		if (!found) {
			break;
		}
		parent_payload = child_at;
		depth++;
	}
	// patch the sizes top-down: every level the walk recorded shrinks by
	// the same amount (the entry replacement happened at the deepest
	// level). The walk must reach the stsd: the copy has already dropped
	// the second entry's bytes, and a walk that stopped short would leave
	// the entry count and the container sizes describing the old layout.
	if (max_set < 6) {
		snprintf(error, error_size, "amp_init_structure");
		free(buf);
		return false;
	}
	for (int d = 1; d <= max_set; d++) {
		uint32_t patched = (uint32_t)((int64_t)lsize[d] + delta);
		buf[level[d] + 0] = (uint8_t)(patched >> 24);
		buf[level[d] + 1] = (uint8_t)(patched >> 16);
		buf[level[d] + 2] = (uint8_t)(patched >> 8);
		buf[level[d] + 3] = (uint8_t)patched;
		if (d == 6) {
			// The entry count drops to 1: the second description
			// is gone with its bytes.
			buf[level[d] + 12] = 0;
			buf[level[d] + 13] = 0;
			buf[level[d] + 14] = 0;
			buf[level[d] + 15] = 1;
		}
	}
	*out = buf;
	*out_len = new_len;
	return true;
}

// ---------------------------------------------------------------------------
// the segment assembly
// ---------------------------------------------------------------------------

// The key cache for one download: a track's segments mostly share one key
// URI, with the prefetch description on a second. Fetching once per URI keeps
// a whole album to one license round trip per track.
typedef struct {
	bool valid;
	char uri[512];
	ampfairplay_key_t key;
} ampkeep_key_t;

// Decrypts one fetched media segment in place. `key_uri` is the FairPlay key
// guarding the segment; `key_cache` saves the license round trip across
// segments. `tables_out`, when non-NULL, receives the parsed fragment --
// sizes, durations, IVs -- so the caller can build sample tables without a
// second parse; it must then call ampfp4_free_fragment() on it.
static bool decrypt_segment(const char *adam_id, const char *key_uri, uint8_t *resource,
							size_t resource_len, const ampfp4_init_t *init,
							ampkeep_key_t *key_cache, ampfp4_fragment_t *tables_out,
							char *error, size_t error_size) {
	ampfp4_fragment_t frag;
	if (!ampfp4_parse_fragment(resource, resource_len, init->track_id, init, &frag, error,
							   error_size)) {
		// A plain segment (no moof/senc) passes through untouched.
		return true;
	}
	if (!key_cache->valid || strcmp(key_cache->uri, key_uri) != 0) {
		if (!ampkey_fetch(adam_id, key_uri, &key_cache->key, error, error_size)) {
			ampfp4_free_fragment(&frag);
			return false;
		}
		snprintf(key_cache->uri, sizeof(key_cache->uri), "%s", key_uri);
		key_cache->valid = true;
	}

	// Collect the batch: every protected sample the segment carries.
	size_t lens[AMPKEEP_BATCH_MAX];
	ampfp4_cbcs_t cbcs[AMPKEEP_BATCH_MAX];
	ampfp4_sample_t *batch_samples[AMPKEEP_BATCH_MAX];
	uint8_t *concat = malloc(AMPKEEP_CONCAT_SIZE);
	if (!concat) {
		snprintf(error, error_size, "amp_out_of_memory");
		ampfp4_free_fragment(&frag);
		return false;
	}
	size_t concat_used = 0;
	int batch = 0;
	bool ok = true;
	for (int i = 0; ok && i <= frag.count; i++) {
		bool flush_now = false;
		if (i < frag.count && batch > 0 && batch < AMPKEEP_BATCH_MAX) {
			ampfp4_sample_t *s = &frag.samples[i];
			size_t want = s->sub_count == 0 ? (s->size & ~(size_t)0xf) : 0;
			for (int j = 0; j < s->sub_count; j++) {
				want += (size_t)s->sub[j].enc;
			}
			if (want > AMPKEEP_CONCAT_SIZE - concat_used) {
				flush_now = true;
			}
		}
		if (i == frag.count || batch == AMPKEEP_BATCH_MAX || flush_now) {
			if (batch == 0) {
				if (i == frag.count) {
					break;
				}
				continue;
			}
			for (int j = 0; j < batch; j++) {
				size_t n = lens[j];
				uint8_t *plain = malloc(n ? n : 1);
				if (!plain) {
					snprintf(error, error_size, "amp_out_of_memory");
					ok = false;
					break;
				}
				if (n) {
					memcpy(plain, cbcs[j].aligned, n);
				}
				ampfairplay_decrypt_sample(&key_cache->key, plain, n);
				ampfp4_reassemble(batch_samples[j], plain, n, cbcs[j].tail,
								  cbcs[j].tail_len, (uint8_t *)batch_samples[j]->data);
				free(plain);
			}
			concat_used = 0;
			batch = 0;
			if (!ok || i == frag.count) {
				break;
			}
		}
		ampfp4_sample_t *s = &frag.samples[i];
		ampfp4_cbcs_t cbc;
		if (!ampfp4_cbcs_split(s, &cbc)) {
			continue; // plain bytes already
		}
		if (batch >= AMPKEEP_BATCH_MAX) {
			snprintf(error, error_size, "amp_batch_overflow");
			ok = false;
			break;
		}
		if (!cbc.aligned) {
			size_t total = 0;
			for (int j = 0; j < s->sub_count; j++) {
				total += (size_t)s->sub[j].enc;
			}
			if (concat_used + total > AMPKEEP_CONCAT_SIZE) {
				snprintf(error, error_size, "amp_batch_overflow");
				ok = false;
				break;
			}
			ampfp4_concatenate_protected(s, concat + concat_used, total);
			cbc.aligned = concat + concat_used;
			cbc.tail = concat + concat_used + cbc.aligned_len;
			concat_used += total;
		}
		cbcs[batch] = cbc;
		batch_samples[batch] = s;
		lens[batch] = cbc.aligned_len;
		batch++;
	}

	free(concat);
	if (tables_out && ok) {
		*tables_out = frag; // the caller owns (and frees) it now
	} else {
		ampfp4_free_fragment(&frag);
	}
	return ok;
}

// Writes the .tags sidecar and the .jpg cover the library scan reads.
static bool write_sidecars(const ampapi_song_t *song, const char *path, char *error,
						   size_t error_size) {
	char sidecar[800];
	snprintf(sidecar, sizeof(sidecar), "%.700s.tags", path);
	FILE *f = fopen(sidecar, "w");
	if (!f) {
		snprintf(error, error_size, "amp_keep_sidecar_failed");
		return false;
	}
	fprintf(f, "title=%s\n", song->title);
	fprintf(f, "artist=%s\n", song->artist);
	fprintf(f, "album=%s\n", song->album);
	fclose(f);

	if (song->artwork[0]) {
		char art_url[600];
		ampapi_artwork_url(song->artwork, 300, art_url, sizeof(art_url));
		uint8_t *jpg = NULL;
		size_t jpg_len = 0;
		char fetch_err[192] = "";
		if (fetch_url(art_url, NULL, 2 * 1024 * 1024, &jpg, &jpg_len, fetch_err,
					  sizeof(fetch_err)) &&
			jpg_len > 0) {
			char cover[800];
			char stem[700];
			snprintf(stem, sizeof(stem), "%.650s", path);
			char *dot = strrchr(stem, '.');
			if (dot) {
				*dot = '\0';
			}
			snprintf(cover, sizeof(cover), "%.650s.jpg", stem);
			FILE *c = fopen(cover, "wb");
			if (c) {
				fwrite(jpg, 1, jpg_len, c);
				fclose(c);
			}
		}
		free(jpg);
		// A missing cover is not a failed keep: the scan falls back cleanly.
	}
	return true;
}

// ---------------------------------------------------------------------------
// the worker
// ---------------------------------------------------------------------------

// The worker's argument: the song plus whether the caller wants a toast.
typedef struct {
	ampapi_song_t song;
	bool notify_result;
} ampkeep_job_t;

static void *keep_worker(void *arg) {
	ampkeep_job_t *job = arg;
	ampapi_song_t song = job->song;
	bool notify_result = job->notify_result;
	free(job);

	char error[192] = "";
	char path[768];
	bool ok = destination_path(&song, path, sizeof(path)) && make_dirs(path);
	if (!ok) {
		snprintf(error, sizeof(error), "amp_keep_path_failed");
	}
	// Never overwrite: a finished download is the user's property now.
	char final_path[768];
	snprintf(final_path, sizeof(final_path), "%s", path);
	struct stat st;
	if (ok && stat(final_path, &st) == 0) {
		ok = false;
		snprintf(error, sizeof(error), "amp_keep_exists");
	}
	char part_path[800];
	snprintf(part_path, sizeof(part_path), "%.700s%s", path, AMPKEEP_PART_SUFFIX);

	amphls_playlist_t list = {0};
	ampfp4_init_t init;
	memset(&init, 0, sizeof(init));
	uint8_t *init_plain = NULL;
	size_t init_plain_len = 0;
	ampkeep_key_t keep_key;
	memset(&keep_key, 0, sizeof(keep_key));
	FILE *f = NULL;

	// 1. the native playback dispatch -> master -> variant -> parse
	char master_url[640] = "";
	if (ok) {
		ampnative_me_t me;
		memset(&me, 0, sizeof(me));
		if (!ampnative_me(&me, error, sizeof(error))) {
			ok = false;
		} else {
			const char *play_id = song.play_id[0] ? song.play_id : song.id;
			ok = ampapi_playback(me.dev_token, me.music_user_token, play_id, master_url,
								 sizeof(master_url), NULL, 0, error, sizeof(error)) == 0 &&
				 master_url[0];
			memset(&me, 0, sizeof(me));
		}
	}
	uint8_t *body = NULL;
	size_t body_len = 0;
	if (ok) {
		ok = fetch_url(master_url, NULL, AMPKEEP_SEG_MAX, &body, &body_len, error,
					   sizeof(error));
	}
	char variant_url[640];
	// The fragment ceiling: the download holds a slice and a straddling
	// pair at once, so the budget loses the batch scratch and one more
	// buffer before splitting in two. A card short on room steps a kept
	// track down the same ladder playback walks; AMPKEEP_SEG_MAX stays the
	// absolute ceiling for the fetch gate below.
	size_t fragment_cap = AMPKEEP_SEG_MAX;
	{
		size_t budget = ampstream_pick_budget();
		size_t own = (budget - AMPKEEP_CONCAT_SIZE - (size_t)1024 * 1024) / 2;
		if (own < fragment_cap) {
			fragment_cap = own;
		}
		if (fragment_cap < 256 * 1024) {
			fragment_cap = 256 * 1024; // AAC slices still fit
		}
	}
	if (ok) {
		int tier_cap = 0, tier_floor = 0;
		amphls_alac_tier(&tier_cap, &tier_floor);
		amphls_codec_t preferred = amphls_preferred_codec();
		// Lossless and Dolby Atmos live in the sibling _default master.
		// Probe it when the dispatch master does not carry the preferred
		// rendition, then pick again from the full master (falling back to
		// the selected quality if the preferred one is still absent).
		if (preferred == AMPHLS_CODEC_ALAC || preferred == AMPHLS_CODEC_EC3) {
			char probe[640];
			int probe_cap = preferred == AMPHLS_CODEC_ALAC ? tier_cap : 0;
			int probe_floor = preferred == AMPHLS_CODEC_ALAC ? tier_floor : 0;
			if (!amphls_pick_variant((const char *)body, master_url, preferred, probe,
									 sizeof(probe), fragment_cap, probe_cap,
									 probe_floor)) {
				char alt[640];
				if (default_master_url(master_url, alt, sizeof(alt))) {
					uint8_t *alt_body = NULL;
					size_t alt_len = 0;
					char alt_err[192] = "";
					if (fetch_url(alt, NULL, AMPKEEP_SEG_MAX, &alt_body, &alt_len, alt_err,
								  sizeof(alt_err)) &&
						alt_body) {
						free(body);
						body = alt_body;
						body_len = alt_len;
						snprintf(master_url, sizeof(master_url), "%s", alt);
					} else {
						free(alt_body);
					}
				}
			}
		}
		if (!amphls_pick_preferred((const char *)body, master_url, variant_url,
								   sizeof(variant_url), fragment_cap, tier_cap,
								   tier_floor)) {
			if (body && strstr((const char *)body, "#EXT-X-KEY") &&
				strstr((const char *)body, "#EXTINF")) {
				snprintf(variant_url, sizeof(variant_url), "%s", master_url);
			} else {
				snprintf(error, sizeof(error), "amp_no_variant");
				ok = false;
			}
		}
	}
	bool reused_playlist = ok && strcmp(variant_url, master_url) == 0 && body != NULL;
	if (!reused_playlist) {
		free(body);
		body = NULL;
	}
	if (ok && !reused_playlist) {
		ok = fetch_url(variant_url, NULL, AMPKEEP_SEG_MAX, &body, &body_len, error,
					   sizeof(error));
	}
	char variant_copy[640];
	snprintf(variant_copy, sizeof(variant_copy), "%s", variant_url);
	if (ok && (!amphls_parse_variant((const char *)body, variant_copy, &list, error,
									 sizeof(error)) ||
			   list.count == 0)) {
		ok = false;
		if (!error[0]) {
			snprintf(error, sizeof(error), "amp_no_segments");
		}
	}
	free(body);
	body = NULL;

	// 2. the init segment, rewritten to plain. The EXT-X-MAP carries a
	// byterange: without it the GET returns the whole _m.mp4, fragments
	// included, and the "init" would be megabytes of fragments.
	if (ok && list.init_url[0]) {
		char init_range[96] = {0};
		const char *init_extra = NULL;
		if (list.init_has_range && list.init_range_length > 0) {
			snprintf(init_range, sizeof(init_range), "Range: bytes=%llu-%llu\r\n",
					 (unsigned long long)list.init_range_offset,
					 (unsigned long long)(list.init_range_offset +
										  list.init_range_length - 1));
			init_extra = init_range;
		}
		ok = fetch_url_range(list.init_url, NULL, init_extra, AMPKEEP_SEG_MAX, &body, &body_len,
							 error, sizeof(error));
		if (ok) {
			ok = ampfp4_parse_init(body, body_len, &init, error, sizeof(error));
		}
		if (ok) {
			ok = plain_init(body, body_len, &init, &song, &init_plain, &init_plain_len,
							error, sizeof(error));
		}
	} else if (ok) {
		snprintf(error, sizeof(error), "amp_no_init_segment");
		ok = false;
	}
	free(body);
	body = NULL;

	// 3. The file streams. The whole resource never sits in memory -- on the
	// 64 MB device that is the difference between a download and a reboot.
	// The shape:
	//   [scaffold init]  the plain init with the mvex dropped and Apple's
	//                    four empty placeholder tables (stts/stsc/stsz/stco,
	//                    contiguous behind the stsd) replaced by one `free`
	//                    box reserving AMPKEEP_TABLES_RESERVE bytes; the
	//                    container sizes are patched once, here
	//   [mdat header]    its size is patched when the last payload lands
	//   [payloads]       one decrypted moof+mdat pair at a time, as the
	//                    byte-range slices deliver each pair whole
	// Finalization rewrites only the reserved region: stts (run-length
	// durations), stsc and stco (one chunk per fragment, the offsets are
	// known as the payloads land), stsz (per-sample sizes), free padding.
	if (ok) {
		f = fopen(part_path, "wb");
		if (!f) {
			snprintf(error, sizeof(error), "amp_keep_open_failed");
			ok = false;
		}
	}
	//
	// Walk the plain init once for the anchors the scaffold and the
	// finalization both need.
	size_t moov_at = 0, trak_at = 0, mdia_at = 0, minf_at = 0;
	size_t stbl_at = 0, stbl_len = 0;
	size_t tables_at = 0, tables_end = 0;
	size_t moov_end = 0, mvex_at = 0, mvex_len = 0;
	if (ok) {
		static const char *want[] = {"ftyp", "moov", "trak", "mdia", "minf", "stbl"};
		size_t *const slots[] = {NULL, &moov_at, &trak_at, &mdia_at, &minf_at, &stbl_at};
		size_t at = 0;
		for (int depth = 0; depth < 6; depth++) {
			int found = 0;
			while (at + 8 <= init_plain_len) {
				uint32_t bs = ((uint32_t)init_plain[at] << 24) |
							  ((uint32_t)init_plain[at + 1] << 16) |
							  ((uint32_t)init_plain[at + 2] << 8) |
							  init_plain[at + 3];
				if (bs < 8 || at + bs > init_plain_len) {
					break;
				}
				if (memcmp(init_plain + at + 4, want[depth], 4) == 0) {
					found = 1;
					break;
				}
				at += bs; // the next sibling
			}
			if (!found) {
				break;
			}
			uint32_t bs = ((uint32_t)init_plain[at] << 24) |
						  ((uint32_t)init_plain[at + 1] << 16) |
						  ((uint32_t)init_plain[at + 2] << 8) |
						  init_plain[at + 3];
			if (slots[depth]) {
				*slots[depth] = at;
			}
			if (depth == 5) {
				stbl_len = bs;
			}
			at += (depth == 0) ? bs : 8;
		}
	}
	if (ok && moov_at) {
		moov_end = moov_at + ((uint32_t)init_plain[moov_at] << 24 |
							  (uint32_t)init_plain[moov_at + 1] << 16 |
							  (uint32_t)init_plain[moov_at + 2] << 8 |
							  init_plain[moov_at + 3]);
		if (moov_end > init_plain_len) {
			moov_end = 0;
		}
		// the mvex = a child of the moov
		size_t at = moov_at + 8;
		while (at + 8 <= moov_end) {
			uint32_t bs = ((uint32_t)init_plain[at] << 24) |
						  ((uint32_t)init_plain[at + 1] << 16) |
						  ((uint32_t)init_plain[at + 2] << 8) |
						  init_plain[at + 3];
			if (bs < 8 || at + bs > moov_end) {
				break;
			}
			if (memcmp(init_plain + at + 4, "mvex", 4) == 0) {
				mvex_at = at;
				mvex_len = bs;
				break;
			}
			at += bs;
		}
		// the four placeholder tables sit behind the stsd in the stbl
		if (stbl_at) {
			size_t at = stbl_at + 8;
			size_t stbl_end = stbl_at + stbl_len;
			int seen = 0;
			static const char *names[] = {"stts", "stsc", "stsz", "stco"};
			while (at + 8 <= stbl_end) {
				uint32_t bs = ((uint32_t)init_plain[at] << 24) |
							  ((uint32_t)init_plain[at + 1] << 16) |
							  ((uint32_t)init_plain[at + 2] << 8) |
							  init_plain[at + 3];
				if (bs < 8 || at + bs > stbl_end) {
					break;
				}
				if (seen < 4 && memcmp(init_plain + at + 4, names[seen], 4) == 0) {
					if (seen == 0) {
						tables_at = at;
					}
					tables_end = at + bs;
					seen++;
					at += bs;
					continue;
				}
				if (seen == 0) {
					at += bs; // the stsd (or other children) sits first
					continue;
				}
				break;
			}
			if (seen != 4 || tables_end > moov_end) {
				snprintf(error, sizeof(error), "amp_init_structure");
				ok = false;
			}
		} else {
			snprintf(error, sizeof(error), "amp_init_structure");
			ok = false;
		}
	} else if (ok) {
		snprintf(error, sizeof(error), "amp_init_structure");
		ok = false;
	}

	uint8_t *scaffold = NULL;
	size_t scaffold_len = 0;
	if (ok) {
		size_t old_tables = tables_end - tables_at;
		int64_t delta = (int64_t)AMPKEEP_TABLES_RESERVE - (int64_t)old_tables;
		scaffold_len = (size_t)((int64_t)tables_at + (int64_t)AMPKEEP_TABLES_RESERVE +
								(int64_t)(moov_end - tables_end) - (int64_t)mvex_len);
		scaffold = malloc(scaffold_len);
		if (!scaffold) {
			snprintf(error, sizeof(error), "amp_out_of_memory");
			ok = false;
		} else {
			memcpy(scaffold, init_plain, tables_at);
			// the reserve: one `free` box the finalization overwrites
			uint32_t be = (uint32_t)AMPKEEP_TABLES_RESERVE;
			scaffold[tables_at] = (uint8_t)(be >> 24);
			scaffold[tables_at + 1] = (uint8_t)(be >> 16);
			scaffold[tables_at + 2] = (uint8_t)(be >> 8);
			scaffold[tables_at + 3] = (uint8_t)be;
			memcpy(scaffold + tables_at + 4, "free", 4);
			memset(scaffold + tables_at + 8, 0, AMPKEEP_TABLES_RESERVE - 8);
			// the tail after the old stco up to the moov's end, minus the mvex
			size_t w = tables_at + AMPKEEP_TABLES_RESERVE;
			for (size_t t = tables_end; t < moov_end;) {
				uint32_t bs = ((uint32_t)init_plain[t] << 24) |
							  ((uint32_t)init_plain[t + 1] << 16) |
							  ((uint32_t)init_plain[t + 2] << 8) |
							  init_plain[t + 3];
				if (bs < 8 || t + bs > moov_end) {
					break;
				}
				if (mvex_len && t == mvex_at) {
					t += bs;
					continue;
				}
				memcpy(scaffold + w, init_plain + t, bs);
				w += bs;
				t += bs;
			}
			// the container sizes: the stbl, the minf, the mdia and the
			// trak each grow by the reserve delta; the moov also sheds
			// the mvex
			const size_t chain_at[] = {moov_at, trak_at, mdia_at, minf_at, stbl_at};
			for (int d = 0; d < 5; d++) {
				int64_t grow = (d == 0) ? delta - (int64_t)mvex_len : delta;
				uint32_t old = ((uint32_t)scaffold[chain_at[d]] << 24) |
							   ((uint32_t)scaffold[chain_at[d] + 1] << 16) |
							   ((uint32_t)scaffold[chain_at[d] + 2] << 8) |
							   scaffold[chain_at[d] + 3];
				uint32_t ns = (uint32_t)((int64_t)old + grow);
				scaffold[chain_at[d]] = (uint8_t)(ns >> 24);
				scaffold[chain_at[d] + 1] = (uint8_t)(ns >> 16);
				scaffold[chain_at[d] + 2] = (uint8_t)(ns >> 8);
				scaffold[chain_at[d] + 3] = (uint8_t)ns;
			}
			if (f) {
				fwrite(scaffold, 1, scaffold_len, f);
				// the mdat header: the size lands when the last payload does
				unsigned char mh[8] = {0, 0, 0, 0, 'm', 'd', 'a', 't'};
				fwrite(mh, 1, 8, f);
			}
			free(scaffold);
			scaffold = NULL;
		}
	}
	free(init_plain);
	init_plain = NULL;
	init_plain_len = 0;

	// 4. The streaming assembly. Slices arrive as arbitrary byte ranges of
	// the _m.mp4 -- their boundaries do not respect box edges -- so each
	// slice appends to a carry buffer and complete moof+mdat pairs are
	// decrypted and written out as soon as they form.
	if (ok && !amphls_key_for(&list, 0)[0]) {
		snprintf(error, sizeof(error), "amp_segment_unkeyed");
		ok = false;
	}
	size_t cap_samples = 8192, count_samples = 0;
	uint32_t *durs = malloc(cap_samples * sizeof(uint32_t));
	uint32_t *sizes = malloc(cap_samples * sizeof(uint32_t));
	// one chunk offset per fragment: where its first sample lands in the
	// output file
	size_t cap_chunks = 256, count_chunks = 0;
	uint32_t *chunks = malloc(cap_chunks * sizeof(uint32_t));
	uint32_t *chunk_samples = malloc(cap_chunks * sizeof(uint32_t));
	uint8_t *carry = NULL;
	size_t carry_len = 0, carry_cap = 0;
	uint64_t payload_total = 0;
	if (!durs || !sizes || !chunks || !chunk_samples) {
		snprintf(error, sizeof(error), "amp_out_of_memory");
		ok = false;
	}
	for (int i = 0; ok && i < list.count; i++) {
		const char *key_uri = amphls_key_for(&list, i);
		if (!key_uri[0]) {
			snprintf(error, sizeof(error), "amp_segment_unkeyed");
			ok = false;
			break;
		}
		char range_hdr[96] = {0};
		const char *extra = NULL;
		if (list.segments[i].has_range && list.segments[i].range_length > 0) {
			snprintf(range_hdr, sizeof(range_hdr), "Range: bytes=%llu-%llu\r\n",
					 (unsigned long long)list.segments[i].range_offset,
					 (unsigned long long)(list.segments[i].range_offset +
										  list.segments[i].range_length - 1));
			extra = range_hdr;
		}
		http_req_t freq = {.method = "GET",
						   .extra_headers = extra,
						   .no_https_downgrade = true};
		int fstatus = 0;
		ok = http_request(list.segments[i].url, &freq, (char **)&body, &body_len,
						  fragment_cap, 30, &fstatus) &&
			 (fstatus == 200 || fstatus == 206) && body_len <= fragment_cap;
		if (!ok) {
			snprintf(error, sizeof(error), "amp_fetch_http_%d", fstatus);
			break;
		}
		if (carry_len + body_len > carry_cap) {
			size_t want = carry_cap ? carry_cap : 256 * 1024;
			while (want < carry_len + body_len) {
				want *= 2;
			}
			uint8_t *grown = realloc(carry, want);
			if (!grown) {
				free(body);
				snprintf(error, sizeof(error), "amp_out_of_memory");
				ok = false;
				break;
			}
			carry = grown;
			carry_cap = want;
		}
		memcpy(carry + carry_len, body, body_len);
		carry_len += body_len;
		free(body);
		body = NULL;

		// process every complete moof+mdat pair in the carry
		size_t scan = 0;
		while (ok && scan + 8 <= carry_len) {
			uint32_t bs = ((uint32_t)carry[scan] << 24) |
						  ((uint32_t)carry[scan + 1] << 16) |
						  ((uint32_t)carry[scan + 2] << 8) |
						  carry[scan + 3];
			if (bs < 8) {
				snprintf(error, sizeof(error), "amp_resource_corrupt");
				ok = false;
				break;
			}
			if (scan + bs > carry_len) {
				break; // a partial box: the next slice completes it
			}
			if (memcmp(carry + scan + 4, "moof", 4) != 0) {
				scan += bs; // not a fragment header: skip it
				continue;
			}
			// the fragment's mdat: scan forward to the next mdat, stopping
			// at the next moof (the same walk the parser does)
			size_t mdat_at = 0, mdat_bs = 0, at = scan + bs;
			while (at + 8 <= carry_len) {
				uint32_t b2 = ((uint32_t)carry[at] << 24) |
							  ((uint32_t)carry[at + 1] << 16) |
							  ((uint32_t)carry[at + 2] << 8) |
							  carry[at + 3];
				if (b2 < 8) {
					break;
				}
				if (memcmp(carry + at + 4, "mdat", 4) == 0) {
					mdat_at = at;
					mdat_bs = b2;
					break;
				}
				if (memcmp(carry + at + 4, "moof", 4) == 0) {
					break; // this moof carries no mdat: malformed
				}
				at += b2;
			}
			if (!mdat_at) {
				snprintf(error, sizeof(error), "amp_resource_corrupt");
				ok = false;
				break;
			}
			if (mdat_at + mdat_bs > carry_len) {
				break; // the mdat straddles the slice edge: wait for more
			}
			// a whole pair in hand: decrypt it, write its payload out
			ampfp4_fragment_t frag;
			memset(&frag, 0, sizeof(frag));
			if (!decrypt_segment(song.play_id[0] ? song.play_id : song.id, key_uri, carry + scan,
								 mdat_at + mdat_bs - scan, &init, &keep_key, &frag,
								 error, sizeof(error))) {
				ok = false;
				break;
			}
			if (frag.count > 0) {
				size_t payload_off = mdat_at + 8;
				size_t payload_len = mdat_bs - 8;
				// where the fragment's first sample sits inside its payload
				size_t gap = (size_t)(frag.samples[0].data - (carry + payload_off));
				if (count_chunks == cap_chunks) {
					cap_chunks *= 2;
					uint32_t *gc = realloc(chunks, cap_chunks * sizeof(uint32_t));
					uint32_t *gs2 = realloc(chunk_samples, cap_chunks * sizeof(uint32_t));
					if (!gc || !gs2) {
						free(gc);
						free(gs2);
						ampfp4_free_fragment(&frag);
						snprintf(error, sizeof(error), "amp_out_of_memory");
						ok = false;
						break;
					}
					chunks = gc;
					chunk_samples = gs2;
				}
				chunks[count_chunks] = (uint32_t)(scaffold_len + 8 + payload_total + gap);
				chunk_samples[count_chunks] = (uint32_t)frag.count;
				count_chunks++;
				for (int j = 0; j < frag.count; j++) {
					if (count_samples == cap_samples) {
						cap_samples *= 2;
						uint32_t *gd = realloc(durs, cap_samples * sizeof(uint32_t));
						uint32_t *gs = realloc(sizes, cap_samples * sizeof(uint32_t));
						if (!gd || !gs) {
							free(gd);
							free(gs);
							ampfp4_free_fragment(&frag);
							snprintf(error, sizeof(error), "amp_out_of_memory");
							ok = false;
							break;
						}
						durs = gd;
						sizes = gs;
					}
					durs[count_samples] = frag.samples[j].duration;
					sizes[count_samples] = frag.samples[j].size;
					count_samples++;
				}
				if (!ok) {
					break;
				}
				if (f) {
					fwrite(carry + payload_off, 1, payload_len, f);
					payload_total += payload_len;
				}
			} else {
				// no samples for this track in the pair: it leaves no bytes
				// and no table rows behind
				error[0] = '\0';
			}
			ampfp4_free_fragment(&frag);
			scan = mdat_at + mdat_bs;
		}
		if (ok && scan > 0) {
			memmove(carry, carry + scan, carry_len - scan);
			carry_len -= scan;
		}
	}
	// a leftover partial box at the end = a stream that stopped mid-box
	if (ok && carry_len > 0) {
		snprintf(error, sizeof(error), "amp_resource_corrupt");
		ok = false;
	}
	free(carry);
	if (ok && count_samples == 0) {
		snprintf(error, sizeof(error), "amp_no_samples");
		ok = false;
	}

	// 5. Finalization: the mdat's size, then the reserved table region.
	if (ok && f) {
		if (fseeko(f, (off_t)scaffold_len, SEEK_SET) != 0) {
			snprintf(error, sizeof(error), "amp_keep_seek_failed");
			ok = false;
		} else {
			uint32_t be = (uint32_t)(8 + payload_total);
			unsigned char mh[8];
			mh[0] = (uint8_t)(be >> 24); mh[1] = (uint8_t)(be >> 16);
			mh[2] = (uint8_t)(be >> 8); mh[3] = (uint8_t)be;
			memcpy(mh + 4, "mdat", 4);
			fwrite(mh, 1, 8, f);
		}
	}
	uint8_t *tables = NULL;
	if (ok) {
		// the stts runs, the stsc runs (one per fragment), the stsz, the stco
		size_t runs = 0;
		for (size_t i = 0; i < count_samples; i++) {
			if (i == 0 || durs[i] != durs[i - 1]) {
				runs++;
			}
		}
		size_t stts_len = 16 + 8 * runs;
		size_t stsc_len = 16 + 12 * count_chunks;
		size_t stsz_len = 20 + 4 * count_samples;
		size_t stco_len = 16 + 4 * count_chunks;
		size_t need = stts_len + stsc_len + stsz_len + stco_len;
		if (need > AMPKEEP_TABLES_RESERVE - 8) {
			// the reserve did not fit the tables: an honest failure beats a
			// file whose boxes lie about their sizes
			snprintf(error, sizeof(error), "amp_keep_tables_overflow");
			ok = false;
		} else {
			tables = calloc(1, AMPKEEP_TABLES_RESERVE);
			if (!tables) {
				snprintf(error, sizeof(error), "amp_out_of_memory");
				ok = false;
			} else {
				size_t w = 0;
				// stts
				{
					uint32_t be = (uint32_t)stts_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stts", 4);
					be = (uint32_t)runs;
					tables[w + 12] = (uint8_t)(be >> 24); tables[w + 13] = (uint8_t)(be >> 16);
					tables[w + 14] = (uint8_t)(be >> 8); tables[w + 15] = (uint8_t)be;
					size_t r = w + 16;
					for (size_t i = 0; i < count_samples; i++) {
						if (i == 0 || durs[i] != durs[i - 1]) {
							uint32_t n = 1;
							while (i + n < count_samples && durs[i + n] == durs[i]) {
								n++;
							}
							be = n;
							tables[r] = (uint8_t)(be >> 24); tables[r + 1] = (uint8_t)(be >> 16);
							tables[r + 2] = (uint8_t)(be >> 8); tables[r + 3] = (uint8_t)be;
							be = durs[i];
							tables[r + 4] = (uint8_t)(be >> 24); tables[r + 5] = (uint8_t)(be >> 16);
							tables[r + 6] = (uint8_t)(be >> 8); tables[r + 7] = (uint8_t)be;
							r += 8;
							i += n - 1;
						}
					}
				}
				w += stts_len;
				// stsc: one run per fragment -- chunk i+1 carries chunk_
				// samples[i] samples, sample description 1
				{
					uint32_t be = (uint32_t)stsc_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stsc", 4);
					be = (uint32_t)count_chunks;
					tables[w + 12] = (uint8_t)(be >> 24); tables[w + 13] = (uint8_t)(be >> 16);
					tables[w + 14] = (uint8_t)(be >> 8); tables[w + 15] = (uint8_t)be;
					for (size_t i = 0; i < count_chunks; i++) {
						be = (uint32_t)(i + 1); // first chunk (1-based)
						tables[w + 16 + i * 12 + 0] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 12 + 1] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 12 + 2] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 12 + 3] = (uint8_t)be;
						be = chunk_samples[i]; // samples in this chunk
						tables[w + 16 + i * 12 + 4] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 12 + 5] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 12 + 6] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 12 + 7] = (uint8_t)be;
						be = 1; // sample description index
						tables[w + 16 + i * 12 + 8] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 12 + 9] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 12 + 10] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 12 + 11] = (uint8_t)be;
					}
				}
				w += stsc_len;
				// stsz
				{
					uint32_t be = (uint32_t)stsz_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stsz", 4);
					be = (uint32_t)count_samples;
					tables[w + 16] = (uint8_t)(be >> 24); tables[w + 17] = (uint8_t)(be >> 16);
					tables[w + 18] = (uint8_t)(be >> 8); tables[w + 19] = (uint8_t)be;
					for (size_t i = 0; i < count_samples; i++) {
						be = sizes[i];
						tables[w + 20 + i * 4 + 0] = (uint8_t)(be >> 24);
						tables[w + 20 + i * 4 + 1] = (uint8_t)(be >> 16);
						tables[w + 20 + i * 4 + 2] = (uint8_t)(be >> 8);
						tables[w + 20 + i * 4 + 3] = (uint8_t)be;
					}
				}
				w += stsz_len;
				// stco
				{
					uint32_t be = (uint32_t)stco_len;
					tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
					tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
					memcpy(tables + w + 4, "stco", 4);
					be = (uint32_t)count_chunks;
					tables[w + 12] = (uint8_t)(be >> 24); tables[w + 13] = (uint8_t)(be >> 16);
					tables[w + 14] = (uint8_t)(be >> 8); tables[w + 15] = (uint8_t)be;
					for (size_t i = 0; i < count_chunks; i++) {
						be = chunks[i];
						tables[w + 16 + i * 4 + 0] = (uint8_t)(be >> 24);
						tables[w + 16 + i * 4 + 1] = (uint8_t)(be >> 16);
						tables[w + 16 + i * 4 + 2] = (uint8_t)(be >> 8);
						tables[w + 16 + i * 4 + 3] = (uint8_t)be;
					}
				}
				w += stco_len;
				// the free box pads the rest of the reserve
				uint32_t be = (uint32_t)(AMPKEEP_TABLES_RESERVE - w);
				tables[w] = (uint8_t)(be >> 24); tables[w + 1] = (uint8_t)(be >> 16);
				tables[w + 2] = (uint8_t)(be >> 8); tables[w + 3] = (uint8_t)be;
				memcpy(tables + w + 4, "free", 4);
				if (f && fseeko(f, (off_t)tables_at, SEEK_SET) != 0) {
					snprintf(error, sizeof(error), "amp_keep_seek_failed");
					ok = false;
				} else if (f) {
					fwrite(tables, 1, AMPKEEP_TABLES_RESERVE, f);
					// back to the end for the flush/rename below
					fseeko(f, 0, SEEK_END);
				}
				free(tables);
				tables = NULL;
			}
		}
	}
	free(durs);
	free(sizes);
	free(chunks);
	free(chunk_samples);

	// the file closes before the sidecars: the rename below must move a
	// complete file, not a still-open part one
	if (f) {
		fflush(f);
		fclose(f);
		f = NULL;
	}

	memset(&keep_key, 0, sizeof(keep_key));
	amphls_free_playlist(&list);
	// 4. sidecars, then the rename that makes it a finished track
	if (ok) {
		ok = write_sidecars(&song, path, error, sizeof(error));
	}
	sync();
	if (ok) {
		ok = rename(part_path, final_path) == 0;
		if (!ok) {
			snprintf(error, sizeof(error), "amp_keep_rename_failed");
		}
	} else {
		unlink(part_path);
	}

	if (!ok) {
		fprintf(stderr, "ampkeep: could not save '%s': %s\n", song.title, error);
	}
	remember_error(ok ? "" : error);
	pthread_mutex_lock(&lock);
	running = false;
	pthread_mutex_unlock(&lock);
	if (notify_result) {
		gui_notify_popup(ok ? "amp_keep_done" : (error[0] ? error : "amp_keep_failed"));
	}
	return NULL;
}

// The album batch: the keep worker one track at a time. The per-track
// worker posts its own toasts; the album run suppresses them and posts one
// summary when the last track lands (or the first hard failure stops it).
static void *album_worker(void *arg);

typedef struct {
	ampapi_song_t *songs;
	int count;
	int done;
	int failed;
} ampkeep_album_t;

static ampkeep_album_t g_album;
static pthread_t g_album_thread;
static bool g_album_running;

bool ampkeep_album(const ampapi_song_t *songs, int count) {
	if (!songs || count <= 0) {
		return false;
	}
	pthread_mutex_lock(&lock);
	if (running || g_album_running) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	g_album_running = true;
	g_album.songs = malloc((size_t)count * sizeof(ampapi_song_t));
	if (!g_album.songs) {
		g_album_running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	memcpy(g_album.songs, songs, (size_t)count * sizeof(ampapi_song_t));
	g_album.count = count;
	g_album.done = 0;
	g_album.failed = 0;
	pthread_mutex_unlock(&lock);
	if (pthread_create(&g_album_thread, NULL, album_worker, NULL) != 0) {
		pthread_mutex_lock(&lock);
		free(g_album.songs);
		g_album_running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	pthread_detach(g_album_thread);
	return true;
}

static void *album_worker(void *arg) {
	(void)arg;
	thread_be_low_priority("Apple Music album download");
	int done = 0, failed = 0;
	for (int i = 0; i < g_album.count; i++) {
		// The per-track keep owns its own worker thread and toasts; wait it
		// out and count the outcomes.
		while (!ampkeep_keep(&g_album.songs[i], false)) {
			usleep(200 * 1000);
		}
		while (ampkeep_busy()) {
			usleep(200 * 1000);
		}
		char path[768];
		if (destination_path(&g_album.songs[i], path, sizeof(path)) &&
			access(path, F_OK) == 0) {
			done++;
		} else {
			failed++;
		}
		gui_notify_popup(failed ? "amp_keep_failed" : "amp_keep_done");
	}
	gui_notify_popup(failed ? "amp_album_done_failed" : "amp_album_done");
	fprintf(stderr, "ampkeep: album batch finished (%d ok, %d failed)\n", done, failed);
	pthread_mutex_lock(&lock);
	free(g_album.songs);
	g_album.songs = NULL;
	g_album_running = false;
	pthread_mutex_unlock(&lock);
	return NULL;
}

bool ampkeep_keep(const ampapi_song_t *song, bool notify_result) {
	if (!song || (!song->id[0] && !song->play_id[0])) {
		return false;
	}
	pthread_mutex_lock(&lock);
	if (running) {
		pthread_mutex_unlock(&lock);
		return false;
	}
	running = true;
	pthread_mutex_unlock(&lock);

	ampkeep_job_t *job = malloc(sizeof(*job));
	if (!job) {
		pthread_mutex_lock(&lock);
		running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	memset(job, 0, sizeof(*job));
	job->song = *song;
	job->notify_result = notify_result;
	pthread_t thread;
	if (pthread_create(&thread, NULL, keep_worker, job) != 0) {
		free(job);
		pthread_mutex_lock(&lock);
		running = false;
		pthread_mutex_unlock(&lock);
		return false;
	}
	pthread_detach(thread);
	return true;
}
