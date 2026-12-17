#include "ampfp4.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// box walking
// ---------------------------------------------------------------------------

typedef struct {
	uint32_t type;
	size_t box_offset; // of the box header
	size_t size;	   // whole box, header included
	size_t header_size;
} amp_box_t;

static uint32_t be32(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t be64(const uint8_t *p) {
	return ((uint64_t)be32(p) << 32) | be32(p + 4);
}

static int32_t be32s(const uint8_t *p) {
	return (int32_t)be32(p);
}

// Steps to the next box inside [offset, end). False at the end or on a box
// that overruns it.
static bool next_box(const uint8_t *data, size_t len, size_t offset, amp_box_t *out) {
	if (offset + 8 > len) {
		return false;
	}
	uint32_t raw = be32(data + offset);
	out->box_offset = offset;
	out->type = be32(data + offset + 4);
	out->header_size = 8;
	uint64_t size = raw;
	if (raw == 1) {
		if (offset + 16 > len) {
			return false;
		}
		out->header_size = 16;
		size = be64(data + offset + 8);
	} else if (raw == 0) {
		size = len - offset;
	}
	if (size < out->header_size || offset + size > len) {
		return false;
	}
	out->size = (size_t)size;
	return true;
}

// The first box named `type` inside `data` (a whole box's payload range),
// searched from `from`. Returns its payload extent, or false.
static bool find_box(const uint8_t *data, size_t len, size_t from, uint32_t type, size_t *payload,
					 size_t *payload_len) {
	size_t offset = from;
	amp_box_t box;
	while (next_box(data, len, offset, &box)) {
		if (box.type == type) {
			*payload = box.box_offset + box.header_size;
			*payload_len = box.size - box.header_size;
			return true;
		}
		offset = box.box_offset + box.size;
	}
	return false;
}

// The track whose hdlr handler_type matches, as a payload range in the moov.
static bool find_track_by_handler(const uint8_t *moov, size_t moov_len, uint32_t handler,
								  size_t *trak, size_t *trak_len) {
	size_t offset = 0;
	amp_box_t box;
	while (next_box(moov, moov_len, offset, &box)) {
		if (box.type == 0x7472616bu) { // "trak"
			const uint8_t *t = moov + box.box_offset + box.header_size;
			size_t tlen = box.size - box.header_size;
			// hdlr sits a few boxes down; a byte search then a 12-byte skip is
			// how the reference client finds it, and it has held up.
			for (size_t i = 0; i + 16 <= tlen; i++) {
				if (t[i] == 'h' && t[i + 1] == 'd' && t[i + 2] == 'l' && t[i + 3] == 'r') {
					if (i + 16 <= tlen && be32(t + i + 12) == handler) {
						*trak = box.box_offset + box.header_size;
						*trak_len = tlen;
						return true;
					}
				}
			}
		}
		offset = box.box_offset + box.size;
	}
	return false;
}

static size_t sample_entry_header_size(uint32_t type) {
	switch (type) {
	case 0x656e6376u: // encv
	case 0x61766331u: // avc1
	case 0x68766331u: // hvc1
		return 86;
	case 0x656e6361u: // enca
	case 0x6d703461u: // mp4a
	case 0x616c6163u: // alac
		return 36;
	default:
		return 36;
	}
}

// ---------------------------------------------------------------------------
// the init segment
// ---------------------------------------------------------------------------

// Reads the AudioSpecificConfig out of an esds payload: the descriptor chain
// (0x03 -> 0x04 -> 0x05) with its variable-length sizes.
static int parse_asc_from_esds(const uint8_t *esds, size_t len, unsigned char *asc, int asc_cap) {
	if (len < 4) {
		return 0;
	}
	size_t at = 4; // version/flags
	// ES_Descriptor
	if (at >= len || esds[at] != 0x03) {
		return 0;
	}
	at++;
	size_t dlen = 0;
	for (int i = 0; i < 4 && at < len; i++) {
		dlen = (dlen << 7) | (esds[at] & 0x7f);
		at++;
		if (!(esds[at - 1] & 0x80)) {
			break;
		}
	}
	if (at + 3 > len) {
		return 0;
	}
	at += 3; // ES_ID + stream priority
	// DecoderConfigDescriptor
	if (at >= len || esds[at] != 0x04) {
		return 0;
	}
	at++;
	dlen = 0;
	for (int i = 0; i < 4 && at < len; i++) {
		dlen = (dlen << 7) | (esds[at] & 0x7f);
		at++;
		if (!(esds[at - 1] & 0x80)) {
			break;
		}
	}
	if (at + 13 > len) {
		return 0;
	}
	at += 13; // objectTypeIndication + streamType/bufferSizeDB/bitrates
	// DecoderSpecificInfo -- the AudioSpecificConfig
	if (at >= len || esds[at] != 0x05) {
		return 0;
	}
	at++;
	dlen = 0;
	for (int i = 0; i < 4 && at < len; i++) {
		dlen = (dlen << 7) | (esds[at] & 0x7f);
		at++;
		if (!(esds[at - 1] & 0x80)) {
			break;
		}
	}
	if (dlen > (size_t)asc_cap) {
		dlen = (size_t)asc_cap;
	}
	if (at + dlen > len) {
		return 0;
	}
	memcpy(asc, esds + at, dlen);
	return (int)dlen;
}

bool ampfp4_parse_init(const uint8_t *data, size_t len, ampfp4_init_t *out, char *error,
					   size_t error_size) {
	memset(out, 0, sizeof(*out));
	// Top-level: ftyp, then moov (the init segment is exactly these).
	size_t moov = 0, moov_len = 0;
	if (!find_box(data, len, 0, 0x6d6f6f76u, &moov, &moov_len)) { // "moov"
		snprintf(error, error_size, "ampfp4_init_no_moov");
		return false;
	}
	size_t trak = 0, trak_len = 0;
	if (!find_track_by_handler(data + moov, moov_len, 0x736f756eu, &trak, &trak_len)) { // "soun"
		snprintf(error, error_size, "ampfp4_init_no_sound_track");
		return false;
	}
	const uint8_t *t = data + moov + trak;
	// trak -> mdia -> minf -> stbl -> stsd
	size_t mdia, mdia_len, minf, minf_len, stbl, stbl_len, stsd, stsd_len;
	if (!find_box(t, trak_len, 0, 0x6d646961u, &mdia, &mdia_len) ||
		!find_box(t + mdia, mdia_len, 0, 0x6d696e66u, &minf, &minf_len) ||
		!find_box(t + mdia + minf, minf_len, 0, 0x7374626cu, &stbl, &stbl_len) ||
		!find_box(t + mdia + minf + stbl, stbl_len, 0, 0x73747364u, &stsd, &stsd_len)) {
		snprintf(error, error_size, "ampfp4_init_no_stsd");
		return false;
	}
	const uint8_t *sd = t + mdia + minf + stbl + stsd;
	out->stsd_offset = (size_t)(sd - data);
	out->stsd_len = stsd_len;
	if (stsd_len < 16) {
		snprintf(error, error_size, "ampfp4_init_short_stsd");
		return false;
	}
	// The stsd payload is a fullbox: four bytes of version/flags, then the
	// entry count, then the sample entries.
	int entry_count = (int)be32(sd + 4);
	size_t at = 8;
	if (entry_count > 4) {
		entry_count = 4;
	}
	for (int i = 0; i < entry_count && at + 8 <= stsd_len; i++) {
		uint32_t esize = be32(sd + at);
		if (esize < 8 || at + esize > stsd_len) {
			break;
		}
		const uint8_t *entry = sd + at;
		uint32_t etype = be32(entry + 4);
		size_t hs = sample_entry_header_size(etype);
		// The original codec of an encrypted entry lives in sinf/frma.
		// Apple guards EC-3 tracks behind an `enca` entry like the rest.
		uint32_t real = etype;
		{
			size_t sinfh = 0, sinfh_len = 0;
			if (find_box(entry, esize, hs, 0x73696e66u, &sinfh,
				     &sinfh_len)) {
				size_t fr = 0, fr_len = 0;
				if (find_box(entry + sinfh, sinfh_len, 0,
					     0x66726d61u, &fr, &fr_len) && fr_len >= 4)
					real = be32(entry + sinfh + fr);
			}
		}
		if (real == 0x65632d33u || real == 0x61632d33u) {
			out->is_ec3 = 1;
			out->eac3 = real == 0x65632d33u;
			out->audio_object_type = 0;
			out->base_rate = 0;
		}
		// AudioSampleEntry: six reserved bytes and the data reference index,
		// then more reserved, then channelcount (2), samplesize (2) and the
		// sample rate as a 16.16 at the end of the fixed 36 bytes.
		int channels = 0, rate = 0;
		if (esize >= 36) {
			channels = (entry[24] << 8) | entry[25];
			rate = be32(entry + 32) >> 16;
		}
		// esds: wherever the entry carries it (plain mp4a: after the header;
		// encv: after the header too, beside the sinf).
		size_t esds = 0, esds_len = 0;
		if (find_box(entry, esize, hs, 0x65736473u, &esds, &esds_len)) {
			out->asc_len =
				parse_asc_from_esds(entry + esds, esds_len, out->asc, (int)sizeof(out->asc));
		}
		// ALAC: the sample entry carries an `alac` box -- an enca entry too,
		// which is why the search starts past the entry header, after the
		// sinf. Payload: four bytes of version/flags, then the 24-byte
		// ALACSpecificConfig the decoder wants verbatim.
		size_t alac = 0, alac_len = 0;
		if (find_box(entry, esize, hs, 0x616c6163u, &alac, &alac_len) && alac_len >= 4 + 24) {
			const uint8_t *ap = entry + alac; // payload: version/flags + config
			const uint8_t *cfg = ap + 4;
			memcpy(out->alac_cookie, cfg, 24);
			out->alac_cookie_len = 24;
			out->is_alac = 1;
			out->bit_depth = cfg[5];
			out->channels = cfg[9];
			out->sample_rate = (int)be32(cfg + 20);
			out->audio_object_type = 0; // no AudioSpecificConfig
			out->base_rate = out->sample_rate;
		}
		// The AudioSpecificConfig, decoded: 3 bits object type, 4 bits rate
		// index, 4 bits channels. HE-AAC (type 5) signals the doubled rate in
		// those 4 bits; the ADTS header carries the base rate, which the
		// decoder then doubles again, so base_rate remembers the half.
		if (out->asc_len >= 2) {
			int aot = out->asc[0] >> 3;
			static const int rates[16] = {96000, 88200, 64000, 48000, 44100, 32000,
										  24000, 22050, 16000, 12000, 11025, 8000,
										  7350,  0,	   0,	 0};
			int index = ((out->asc[0] & 0x07) << 1) | (out->asc[1] >> 7);
			int freq = (index >= 0 && index < 13) ? rates[index] : 0;
			int ch = (out->asc[1] >> 3) & 0x0f;
			out->audio_object_type = aot;
			out->sample_rate = freq;
			out->channels = ch ? ch : 2;
			out->base_rate = (aot == 5 || aot == 29) && freq >= 2 ? freq / 2 : freq;
		}
		if (channels) {
			out->channels = channels;
		}
		if (rate) {
			out->sample_rate = out->sample_rate ? out->sample_rate : rate;
		}
		// The encryption description, when the entry is an enc*.
		size_t sinf = 0, sinf_len = 0;
		if (find_box(entry, esize, hs, 0x73696e66u, &sinf, &sinf_len)) {
			const uint8_t *sf = entry + sinf;
			if (out->desc_count < (int)(sizeof(out->desc) / sizeof(out->desc[0]))) {
				ampfp4_init_t *o = out;
				int d = o->desc_count++;
				memset(&o->desc[d], 0, sizeof(o->desc[d]));
				// frma names the real codec; schm names the scheme; tenc the
				// pattern and the IV shape.
				size_t schm = 0, schm_len = 0, schi = 0, schi_len = 0, tenc = 0, tenc_len = 0;
				if (find_box(sf, sinf_len, 0, 0x7363686du, &schm, &schm_len) &&
					schm_len >= 8) {
					const uint8_t *sp = sf + schm;
					// The scheme's fullbox header sits before the scheme type.
					snprintf(o->desc[d].scheme_type, sizeof(o->desc[d].scheme_type), "%.4s",
							 (const char *)sp + 4);
				}
				if (find_box(sf, sinf_len, 0, 0x73636869u, &schi, &schi_len) &&
					find_box(sf + schi, schi_len, 0, 0x74656e63u, &tenc, &tenc_len) &&
					tenc_len >= 20) {
					const uint8_t *tp = sf + schi + tenc;
					// tenc payload: version/flags, reserved (1), then for
					// version 1 the 1:9 pattern (1) before isEncrypted (1)
					// and the IV size (1). Version 0 drops the pattern byte;
					// the key id is not needed, the key cache is by URI.
					int version = tp[0];
					int iv_pos = version ? 7 : 6;
					if (version > 0) {
						o->desc[d].crypt_byte_block = tp[5] >> 4;
						o->desc[d].skip_byte_block = tp[5] & 0x0f;
					}
					o->desc[d].per_sample_iv_size = tp[iv_pos];
					if (o->desc[d].per_sample_iv_size == 0) {
						int iv_len = tp[iv_pos + 1 + 16];
						if (iv_len > 16) {
							iv_len = 16;
						}
						if (iv_pos + 1 + 16 + iv_len <= (int)tenc_len) {
							memcpy(o->desc[d].constant_iv, tp + iv_pos + 1 + 16, (size_t)iv_len);
							o->desc[d].constant_iv_len = iv_len;
						}
					}
				}
			}
		} else {
			// A plain (unencrypted) description: still record it, with a zero
			// scheme, so desc indexing stays aligned.
			if (out->desc_count < (int)(sizeof(out->desc) / sizeof(out->desc[0]))) {
				memset(&out->desc[out->desc_count], 0, sizeof(out->desc[0]));
				out->desc_count++;
			}
		}
		// The track id, from tkhd, once.
		if (out->track_id == 0) {
			size_t tkhd = 0, tkhd_len = 0;
			if (find_box(t, trak_len, 0, 0x746b6864u, &tkhd, &tkhd_len) && tkhd_len >= 20) {
				const uint8_t *tp = t + tkhd;
				out->track_id = (int)be32(tp + 12);
			}
		}
		at += esize;
	}
	if (out->track_id == 0 || out->desc_count == 0) {
		snprintf(error, error_size, "ampfp4_init_incomplete");
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// media segments
// ---------------------------------------------------------------------------

typedef struct {
	uint32_t track_id;
	int desc_index;
	uint32_t default_duration;
	size_t default_size;
	uint32_t default_flags;
	int has_base_data_offset;
	uint64_t base_data_offset;
} tfhd_t;

static void parse_tfhd(const uint8_t *p, size_t len, tfhd_t *info) {
	if (len < 8) {
		return;
	}
	uint32_t flags = ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
	info->track_id = (int)be32(p + 4);
	size_t at = 8;
	if (flags & 0x01 && at + 8 <= len) {
		info->has_base_data_offset = 1;
		info->base_data_offset = be64(p + at);
		at += 8;
	}
	if (flags & 0x02 && at + 4 <= len) {
		info->desc_index = (int)be32(p + at);
		at += 4;
	}
	if (flags & 0x08 && at + 4 <= len) {
		info->default_duration = be32(p + at);
		at += 4;
	}
	if (flags & 0x10 && at + 4 <= len) {
		info->default_size = be32(p + at);
		at += 4;
	}
	if (flags & 0x20 && at + 4 <= len) {
		info->default_flags = be32(p + at);
	}
}

// The samples of one trun. Sizes default from tfhd; the flags come from the
// trun's per-sample field or, for the first sample, from first_sample_flags.
typedef struct {
	int has_duration, has_size, has_flags;
	uint32_t duration, size, flags;
	int32_t cts;
} trun_entry_t;

static int parse_trun(const uint8_t *p, size_t len, trun_entry_t *out, int out_cap,
					  int64_t *data_offset, uint32_t *first_flags) {
	if (len < 8) {
		return 0;
	}
	int version = p[0];
	uint32_t flags = ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
	int count = (int)be32(p + 4);
	if (count > out_cap) {
		count = out_cap;
	}
	size_t at = 8;
	if (flags & 0x01 && at + 4 <= len) {
		*data_offset = be32s(p + at);
		at += 4;
	}
	if (flags & 0x04 && at + 4 <= len) {
		*first_flags = be32(p + at);
		at += 4;
	}
	for (int i = 0; i < count; i++) {
		out[i].has_duration = out[i].has_size = out[i].has_flags = 0;
		out[i].cts = 0;
		if (flags & 0x100 && at + 4 <= len) {
			out[i].has_duration = 1;
			out[i].duration = be32(p + at);
			at += 4;
		}
		if (flags & 0x200 && at + 4 <= len) {
			out[i].has_size = 1;
			out[i].size = be32(p + at);
			at += 4;
		}
		if (flags & 0x400 && at + 4 <= len) {
			out[i].has_flags = 1;
			out[i].flags = be32(p + at);
			at += 4;
		} else if (i == 0) {
			out[i].flags = *first_flags;
		}
		if (flags & 0x800 && at + 4 <= len) {
			out[i].cts = version == 1 ? be32s(p + at) : (int32_t)be32(p + at);
			at += 4;
		}
	}
	return count;
}

// The senc payload: per-sample IVs (when the description says so) and
// subsample entries. The IV size is tried from the description first, then
// the shapes other stream variants use -- the reference client does the same
// walk, because a few streams omit what their own boxes claim.
typedef struct {
	unsigned char iv[16];
	int iv_len;
	int sub_count;
	int sub_clear[32];
	int sub_enc[32];
} senc_entry_t;

static bool parse_senc_strict(const uint8_t *p, size_t len, int iv_size,
							  const size_t *sample_sizes, int sample_count, senc_entry_t *out) {
	if (len < 8) {
		return false;
	}
	uint32_t flags = ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
	int count = (int)be32(p + 4);
	if (count > sample_count) {
		return false;
	}
	size_t at = 8;
	for (int i = 0; i < count; i++) {
		memset(&out[i], 0, sizeof(out[i]));
		if (iv_size > 0) {
			if (at + (size_t)iv_size > len) {
				return false;
			}
			memcpy(out[i].iv, p + at, (size_t)iv_size);
			out[i].iv_len = iv_size;
			at += (size_t)iv_size;
		}
		if (flags & 0x02) {
			if (at + 2 > len) {
				return false;
			}
			int pairs = (p[at] << 8) | p[at + 1];
			at += 2;
			if (pairs > 32) {
				return false;
			}
			int total = 0;
			for (int j = 0; j < pairs; j++) {
				if (at + 6 > len) {
					return false;
				}
				int clear = (p[at] << 8) | p[at + 1];
				int enc = (int)be32(p + at + 2);
				at += 6;
				total += clear + enc;
				if (total > (int)sample_sizes[i]) {
					return false;
				}
				out[i].sub_clear[j] = clear;
				out[i].sub_enc[j] = enc;
			}
			out[i].sub_count = pairs;
		}
	}
	return true;
}

static int parse_senc(const uint8_t *p, size_t len, int preferred_iv_size,
					  const size_t *sample_sizes, int sample_count, senc_entry_t *out) {
	int tried[4] = {preferred_iv_size, 8, 16, 0};
	int seen = 0;
	for (int t = 0; t < 4; t++) {
		bool dup = false;
		for (int i = 0; i < t; i++) {
			if (tried[i] == tried[t]) {
				dup = true;
			}
		}
		if (dup || tried[t] < 0) {
			continue;
		}
		if (parse_senc_strict(p, len, tried[t], sample_sizes, sample_count, out)) {
			seen = 1;
			break;
		}
	}
	return seen;
}

bool ampfp4_parse_fragment(const uint8_t *seg, size_t seg_len, uint32_t track_id,
						   const ampfp4_init_t *init, ampfp4_fragment_t *out, char *error,
						   size_t error_size) {
	memset(out, 0, sizeof(*out));
	if (error && error_size) {
		error[0] = '\0';
	}

	// Walk the top level: every moof needs the mdat that follows it.
	size_t offset = 0;
	int capacity = 0;
	for (;;) {
		amp_box_t moof_box;
		if (!next_box(seg, seg_len, offset, &moof_box)) {
			break;
		}
		offset = moof_box.box_offset + moof_box.size;
		if (moof_box.type != 0x6d6f6f66u) { // "moof"
			continue;
		}
		// The mdat (or several) between this moof and the next one.
		size_t mdat_payload = 0, mdat_payload_len = 0;
		size_t scan = moof_box.box_offset + moof_box.size;
		uint64_t mdat_data_offset = 0;
		while (scan < seg_len) {
			amp_box_t b;
			if (!next_box(seg, seg_len, scan, &b)) {
				break;
			}
			if (b.type == 0x6d646174u) { // "mdat"
				mdat_payload = b.box_offset + b.header_size;
				mdat_payload_len = b.size - b.header_size;
				mdat_data_offset = mdat_payload; // file offsets == buffer offsets here
				scan = b.box_offset + b.size;
				break;
			}
			if (b.type == 0x6d6f6f66u) { // the next moof: no mdat for this one
				break;
			}
			scan = b.box_offset + b.size;
		}
		(void)mdat_data_offset;

		const uint8_t *moof = seg + moof_box.box_offset + moof_box.header_size;
		size_t moof_len = moof_box.size - moof_box.header_size;
		size_t traf = 0, traf_len = 0;
		if (!find_box(moof, moof_len, 0, 0x74726166u, &traf, &traf_len)) {
			continue;
		}

		tfhd_t info = {0};
		info.default_size = 0;
		const uint8_t *tf = moof + traf;
		size_t inner = 0;
		const uint8_t *senc_payload = NULL;
		size_t senc_len = 0;
		int64_t data_offset = -1;
		uint32_t first_flags = 0;
		trun_entry_t *entries = NULL;
		int entry_cap = 0, entry_count = 0;
		bool has_trun = false;
		bool has_senc = false;
		bool oom = false;
		amp_box_t ib;
		while (next_box(tf, traf_len, inner, &ib)) {
			const uint8_t *ip = tf + ib.box_offset + ib.header_size;
			size_t ilen = ib.size - ib.header_size;
			if (ib.type == 0x74666864u) { // tfhd
				parse_tfhd(ip, ilen, &info);
			} else if (ib.type == 0x7472756eu) { // trun
				// Room for what the trun declares. A hi-res fragment carries
				// more access units than the fixed 512 this parser once
				// capped at, and the music past the cap was silently gone.
				if (ilen >= 8) {
					int want = (int)be32(ip + 4);
					if (want > 0 && want <= 1 << 18 && entry_cap - entry_count < want) {
						int cap = entry_count + want;
						trun_entry_t *grown = realloc(entries, (size_t)cap * sizeof(*grown));
						if (grown) {
							entries = grown;
							entry_cap = cap;
						} else {
							oom = true;
						}
					}
					if (!oom) {
						entry_count += parse_trun(ip, ilen, entries + entry_count,
												  entry_cap - entry_count, &data_offset,
												  &first_flags);
					}
				}
				has_trun = true;
			} else if (ib.type == 0x73656e63u) { // senc
				senc_payload = ip;
				senc_len = ilen;
				has_senc = true;
			}
			inner = ib.box_offset + ib.size;
		}
		if (oom) {
			free(entries);
			ampfp4_free_fragment(out);
			snprintf(error, error_size, "ampfp4_out_of_memory");
			return false;
		}
		if (!has_trun || (uint32_t)info.track_id != track_id) {
			free(entries);
			continue;
		}
		// The description this fragment's samples use, 1-based in tfhd.
		int desc = info.desc_index > 0 ? info.desc_index - 1 : 0;
		const ampfp4_init_t *o = init;
		int iv_size = desc < o->desc_count ? o->desc[desc].per_sample_iv_size : 0;

		// Sizes first, for the senc walk.
		size_t *sizes = malloc((size_t)entry_count * sizeof(*sizes));
		senc_entry_t *senc = has_senc ? malloc((size_t)entry_count * sizeof(*senc)) : NULL;
		if (entry_count > 0 && (!sizes || (has_senc && !senc))) {
			free(sizes);
			free(senc);
			free(entries);
			ampfp4_free_fragment(out);
			snprintf(error, error_size, "ampfp4_out_of_memory");
			return false;
		}
		for (int i = 0; i < entry_count; i++) {
			sizes[i] = entries[i].has_size ? entries[i].size : info.default_size;
		}
		int senc_count = 0;
		if (has_senc) {
			senc_count = parse_senc(senc_payload, senc_len, iv_size, sizes, entry_count, senc)
							 ? entry_count
							 : 0;
		}

		// Sample data: the trun's data_offset is relative to the default base,
		// which for these streams is the moof start (default-base-is-moof).
		int64_t pos = data_offset >= 0 ? (int64_t)info.has_base_data_offset
											 ? (int64_t)info.base_data_offset + data_offset
											 : (int64_t)moof_box.box_offset + data_offset
									   : -1;
		if (pos < 0) {
			pos = (int64_t)mdat_payload;
		}
		(void)mdat_data_offset;
		for (int i = 0; i < entry_count; i++) {
			size_t size = entries[i].has_size ? entries[i].size : info.default_size;
			uint32_t duration = entries[i].has_duration ? entries[i].duration
														: info.default_duration;
			if (size > 0 && (size_t)pos + size <= (mdat_payload ? mdat_payload + mdat_payload_len
																: seg_len)) {
				if (out->count == capacity) {
					capacity = capacity ? capacity * 2 : 64;
					ampfp4_sample_t *grown = realloc(out->samples, (size_t)capacity * sizeof(*grown));
					if (!grown) {
						free(sizes);
						free(senc);
						free(entries);
						ampfp4_free_fragment(out);
						snprintf(error, error_size, "ampfp4_out_of_memory");
						return false;
					}
					out->samples = grown;
				}
				ampfp4_sample_t *s = &out->samples[out->count++];
				memset(s, 0, sizeof(*s));
				s->data = seg + pos;
				s->size = size;
				s->duration = duration;
				s->desc_index = desc;
				if (senc_count > i) {
					memcpy(s->iv, senc[i].iv, 16);
					s->iv_len = senc[i].iv_len;
					int pairs = senc[i].sub_count < 32 ? senc[i].sub_count : 32;
					for (int j = 0; j < pairs; j++) {
						s->sub[j].clear = senc[i].sub_clear[j];
						s->sub[j].enc = senc[i].sub_enc[j];
					}
					s->sub_count = pairs;
				}
				pos += (int64_t)size;
			}
		}
		free(sizes);
		free(senc);
		free(entries);
	}
	if (out->count == 0) {
		snprintf(error, error_size, "ampfp4_fragment_no_samples");
		return false;
	}
	return true;
}

void ampfp4_free_fragment(ampfp4_fragment_t *frag) {
	if (!frag) {
		return;
	}
	free(frag->samples);
	frag->samples = NULL;
	frag->count = 0;
}

// ---------------------------------------------------------------------------
// the decrypt batch's view of a sample
// ---------------------------------------------------------------------------

bool ampfp4_cbcs_split(const ampfp4_sample_t *s, ampfp4_cbcs_t *out) {
	memset(out, 0, sizeof(*out));
	if (s->sub_count == 0) {
		size_t aligned = s->size & ~(size_t)0x0f;
		if (aligned == 0) {
			return false;
		}
		out->aligned = s->data;
		out->aligned_len = aligned;
		out->tail = s->data + aligned;
		out->tail_len = s->size - aligned;
		return true;
	}
	// The protected ranges concatenated; the split needs its own storage, so
	// the caller provides it through the sample's scratch -- this writes into
	// a buffer the CALLER owns. To keep the API allocation-free, the caller
	// passes the sample whose data already sits in a writable scratch and
	// reads the result from there via the lengths this returns in out.
	// (The concatenation happens in ampstream.c, which owns scratch space.)
	size_t total = 0;
	for (int i = 0; i < s->sub_count; i++) {
		total += (size_t)s->sub[i].enc;
	}
	if (total == 0) {
		return false;
	}
	out->aligned_len = total & ~(size_t)0x0f;
	out->tail_len = total - out->aligned_len;
	return out->aligned_len > 0;
}

void ampfp4_concatenate_protected(const ampfp4_sample_t *s, uint8_t *dst, size_t dst_size) {
	size_t offset = 0, at = 0;
	for (int i = 0; i < s->sub_count && at < dst_size; i++) {
		offset += (size_t)s->sub[i].clear;
		size_t n = (size_t)s->sub[i].enc;
		if (n > dst_size - at) {
			n = dst_size - at;
		}
		if (offset + n > s->size) {
			break;
		}
		memcpy(dst + at, s->data + offset, n);
		at += n;
		offset += n;
	}
}

void ampfp4_reassemble(const ampfp4_sample_t *s, const uint8_t *plain, size_t plain_len,
					   const uint8_t *tail, size_t tail_len, uint8_t *out) {
	size_t at = 0, offset = 0, dec = 0;
	if (s->sub_count == 0) {
		memcpy(out, plain, plain_len);
		memcpy(out + plain_len, tail, tail_len);
		return;
	}
	for (int i = 0; i < s->sub_count; i++) {
		size_t clear = (size_t)s->sub[i].clear;
		size_t enc = (size_t)s->sub[i].enc;
		if (clear && offset + clear <= s->size) {
			memcpy(out + at, s->data + offset, clear);
			at += clear;
			offset += clear;
		}
		if (enc) {
			// The plaintext covers only the encrypted span the batch carried
			// -- the 16-byte-aligned part. A single sub-sample spanning the
			// whole frame announces enc = frame size, of which the last
			// partial block rode clear in the tail: clamp to what the
			// plaintext holds and let the tail complete the frame.
			size_t take = plain_len - dec;
			if (take > enc) {
				take = enc;
			}
			if (take && offset + take <= s->size) {
				memcpy(out + at, plain + dec, take);
				at += take;
				dec += take;
				offset += take;
			}
		}
	}
	if (offset < s->size) {
		// The tail the split kept: everything past the aligned region.
		size_t rest = s->size - offset;
		if (rest > tail_len) {
			rest = tail_len;
		}
		memcpy(out + at, tail, rest);
		at += rest;
	}
	(void)plain_len;
}

