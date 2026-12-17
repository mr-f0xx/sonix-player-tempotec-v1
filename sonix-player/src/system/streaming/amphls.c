#include "amphls.h"

#include "src/system/core/config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

// Resolves a playlist URI against the URL it came from. Apple's URLs carry
// their credentials in the path, so the join is purely lexical: everything up
// to the last '/', then the fragment, with "../" walked and absolute
// fragments taken as they are. The master's query string is deliberately
// dropped -- that is how every HLS client joins, and the segments carry their
// own parameters.
static void resolve_url(const char *base, const char *uri, char *out, size_t size) {
	if (!uri || !uri[0]) {
		out[0] = '\0';
		return;
	}
	if (strncmp(uri, "http://", 7) == 0 || strncmp(uri, "https://", 8) == 0) {
		snprintf(out, size, "%s", uri);
		return;
	}
	if (uri[0] == '/') {
		// Root-relative: scheme and authority of the base, then the fragment.
		const char *sep = strstr(base, "://");
		const char *rest = sep ? sep + 3 : base;
		const char *slash = strchr(rest, '/');
		size_t prefix = slash ? (size_t)(slash - base) : strlen(base);
		snprintf(out, size, "%.*s%s", (int)prefix, base, uri);
		return;
	}
	const char *slash = strrchr(base, '/');
	if (!slash) {
		snprintf(out, size, "%s", uri);
		return;
	}
	size_t dir = (size_t)(slash + 1 - base);
	if (dir >= size) {
		out[0] = '\0';
		return;
	}
	memcpy(out, base, dir);
	size_t at = dir;
	// Walk "../" against the base's directories; ordinary names append.
	const char *p = uri;
	while (strncmp(p, "../", 3) == 0) {
		if (at > 0 && out[at - 1] == '/') {
			at--;
		}
		while (at > 0 && out[at - 1] != '/') {
			at--;
		}
		p += 3;
	}
	snprintf(out + at, size - at, "%s", p);
}

// The attribute value of `name` inside a tag line ("URI=\"...\""), quotes
// stripped. False when the attribute is not there.
static bool tag_attribute(const char *line, const char *name, char *out, size_t size) {
	size_t name_len = strlen(name);
	for (const char *p = line; (p = strstr(p, name)) != NULL; p += name_len) {
		// A real attribute boundary: start of line, or the colon after the
		// tag name itself (#EXT-X-MAP:URI), or a comma between attributes.
		if (p != line && p[-1] != ',' && p[-1] != ':') {
			continue;
		}
		const char *v = p + name_len;
		if (*v != '=') {
			continue;
		}
		v++;
		if (*v == '"') {
			v++;
			const char *close = strchr(v, '"');
			if (!close) {
				return false;
			}
			size_t n = (size_t)(close - v) < size - 1 ? (size_t)(close - v) : size - 1;
			memcpy(out, v, n);
			out[n] = '\0';
			return true;
		}
		const char *end = strchr(v, ',');
		size_t n = end ? (size_t)(end - v) : strlen(v);
		if (n >= size) {
			n = size - 1;
		}
		memcpy(out, v, n);
		out[n] = '\0';
		return true;
	}
	return false;
}

// ---------------------------------------------------------------------------
// codec classification
// ---------------------------------------------------------------------------

// The AUDIO group of an enhanced-HLS variant ("audio-stereo-256") or the
// CODECS attribute of a plain one ("mp4a.40.2"). The device plays AAC-LC,
// HE-AAC, ALAC and (through the vendored AC-3 front end) E-AC-3/AC-3, so all
// four are named here; the Atmos group is the E-AC-3 one with a JOC object
// layer this decoder ignores and the spatial filter virtualises.
static amphls_codec_t classify(const char *value) {
	if (strstr(value, "atmos") || strncmp(value, "audio-ec3", 9) == 0 ||
		strncmp(value, "audio-ac3", 9) == 0 || strstr(value, "ec-3") ||
		strstr(value, "ac-3")) {
		return AMPHLS_CODEC_EC3;
	}
	if (strncmp(value, "audio-HE-stereo", 15) == 0) {
		return AMPHLS_CODEC_HE_AAC;
	}
	if (strncmp(value, "audio-stereo", 12) == 0) {
		return AMPHLS_CODEC_AAC;
	}
	if (strncmp(value, "audio-alac", 10) == 0) {
		return AMPHLS_CODEC_ALAC;
	}
	if (strstr(value, "mp4a.40.2")) {
		return AMPHLS_CODEC_AAC;
	}
	if (strstr(value, "mp4a.40.5")) {
		return AMPHLS_CODEC_HE_AAC;
	}
	return AMPHLS_CODEC_COUNT; // everything else: video, subtitles
}

// ---------------------------------------------------------------------------
// master playlist
// ---------------------------------------------------------------------------

// Apple slices every rendition on about fifteen seconds, which is how a
// variant's bandwidth translates into the bytes one fragment weighs.
#define AMPHLS_FRAGMENT_SECS 15

// The ALAC tier a rendition belongs to: Apple names the group
// "audio-alac-stereo-<rate>-<depth>", so the rate is the first number in
// the group that reads as one. 0 when the name does not say.
int amphls_alac_rate(const char *audio_group) {
	const char *p = audio_group ? strstr(audio_group, "alac") : NULL;
	if (!p) {
		return 0;
	}
	for (p += 4; *p; p++) {
		if (*p < '0' || *p > '9') {
			continue;
		}
		long v = strtol(p, (char **)&p, 10);
		if (v >= 8000) {
			return (int)v; // a rate, not a depth or a channel count
		}
	}
	return 0;
}

bool amphls_pick_variant(const char *master_text, const char *master_url, amphls_codec_t codec,
						 char *variant_url, size_t variant_size, size_t max_fragment_bytes,
						 int alac_rate_cap, int alac_rate_floor) {
	if (!master_text || !variant_url || variant_size == 0) {
		return false;
	}
	char best[640] = "";
	long best_bw = -1;
	const char *line = master_text;
	while (line && *line) {
		const char *eol = strchr(line, '\n');
		size_t len = eol ? (size_t)(eol - line) : strlen(line);
		char tag[512];
		if (len < sizeof(tag)) {
			memcpy(tag, line, len);
			tag[len] = '\0';
			if (strncmp(tag, "#EXT-X-STREAM-INF", 17) == 0) {
				// The variant URI is the next non-comment line.
				const char *uri_line = eol ? eol + 1 : NULL;
				while (uri_line && *uri_line == '#') {
					const char *next = strchr(uri_line, '\n');
					uri_line = next ? next + 1 : NULL;
				}
				if (uri_line) {
					const char *uri_end = strchr(uri_line, '\n');
					char uri[512];
					size_t uri_len = uri_end ? (size_t)(uri_end - uri_line) : strlen(uri_line);
					while (uri_len && (uri_line[uri_len - 1] == '\r' || uri_line[uri_len - 1] == ' ')) {
						uri_len--;
					}
					if (uri_len < sizeof(uri)) {
						memcpy(uri, uri_line, uri_len);
						uri[uri_len] = '\0';
						char audio[128] = "", codecs[128] = "";
						tag_attribute(tag, "AUDIO", audio, sizeof(audio));
						tag_attribute(tag, "CODECS", codecs, sizeof(codecs));
						int rate = amphls_alac_rate(audio);
						long bw = 0, peak_bw = 0;
						{
							char bw_str[32];
							if (tag_attribute(tag, "AVERAGE-BANDWIDTH", bw_str, sizeof(bw_str))) {
								bw = atol(bw_str);
							}
							if (tag_attribute(tag, "BANDWIDTH", bw_str, sizeof(bw_str))) {
								peak_bw = atol(bw_str);
							}
							if (bw == 0) {
								bw = peak_bw;
							}
							if (peak_bw == 0) {
								peak_bw = bw;
							}
						}
						amphls_codec_t got = AMPHLS_CODEC_COUNT;
						if (audio[0]) {
							got = classify(audio);
						} else if (codecs[0]) {
							got = classify(codecs);
						}
						// The fragment weight: Apple slices on ~15 seconds, so
						// the peak bandwidth says what one slice weighs. A
						// variant whose slice busts the scratch budget is not
						// a pick -- the one under it plays instead.
						bool fits = !max_fragment_bytes ||
									(uint64_t)peak_bw * AMPHLS_FRAGMENT_SECS / 8 <=
										max_fragment_bytes;
						// The ALAC tier window: Lossless keeps the rate at or
						// under 48 kHz, Hi-Res asks for more than it.
						bool in_tier = codec != AMPHLS_CODEC_ALAC ||
									   ((alac_rate_cap <= 0 || rate <= alac_rate_cap) &&
										(alac_rate_floor <= 0 || rate >= alac_rate_floor));
						if (fits && in_tier && got == codec && bw > best_bw) {
							best_bw = bw;
							char absolute[640];
							resolve_url(master_url, uri, absolute, sizeof(absolute));
							snprintf(best, sizeof(best), "%s", absolute);
						}
					}
				}
			}
		}
		line = eol ? eol + 1 : NULL;
	}
	if (!best[0]) {
		return false;
	}
	snprintf(variant_url, variant_size, "%s", best);
	return true;
}

// "length@offset", the shape EXT-X-BYTERANGE and EXT-X-MAP's BYTERANGE
// attribute use. An omitted @offset continues where the previous sub-range
// ended, which is how a segment tag without an explicit offset reads.
static bool parse_byterange(const char *text, uint64_t fallback_offset, uint64_t *offset,
							uint64_t *length) {
	while (*text == ' ' || *text == '\t') {
		text++;
	}
	char *end = NULL;
	errno = 0;
	unsigned long long len = strtoull(text, &end, 10);
	if (errno || end == text || len == 0) {
		return false;
	}
	uint64_t off = fallback_offset;
	if (*end == '@') {
		const char *p = end + 1;
		errno = 0;
		unsigned long long o = strtoull(p, &end, 10);
		if (errno || end == p) {
			return false;
		}
		off = o;
	}
	*offset = off;
	*length = len;
	return true;
}

// ---------------------------------------------------------------------------
// variant playlist
// ---------------------------------------------------------------------------

bool amphls_parse_variant(const char *variant_text, const char *variant_url,
						  amphls_playlist_t *out, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	memset(out, 0, sizeof(*out));
	if (!variant_text || !variant_url) {
		return false;
	}
	size_t cap = 16;
	out->segments = malloc(cap * sizeof(*out->segments));
	if (!out->segments) {
		return false;
	}

	int current_key = -1;
	const char *line = variant_text;
	while (line && *line) {
		const char *eol = strchr(line, '\n');
		size_t len = eol ? (size_t)(eol - line) : strlen(line);
		char tag[1024];
		if (len >= sizeof(tag)) {
			line = eol ? eol + 1 : NULL;
			continue;
		}
		memcpy(tag, line, len);
		tag[len] = '\0';
		// Trim the trailing CR; the URI lines below trim their own.
		size_t tlen = strlen(tag);
		while (tlen && (tag[tlen - 1] == '\r' || tag[tlen - 1] == ' ')) {
			tag[--tlen] = '\0';
		}

		if (strncmp(tag, "#EXT-X-KEY", 10) == 0) {
			char method[32] = "";
			tag_attribute(tag, "METHOD", method, sizeof(method));
			char uri[512] = "";
			tag_attribute(tag, "URI", uri, sizeof(uri));
			char keyformat[64] = "";
			tag_attribute(tag, "KEYFORMAT", keyformat, sizeof(keyformat));
			if (strcmp(method, "NONE") == 0) {
				current_key = -1; // a clear stretch: nothing here decrypts to audio
			} else if (uri[0] && (!keyformat[0] || strcmp(keyformat, "com.apple.streamingkeydelivery") == 0)) {
				if (out->key_count < (int)(sizeof(out->keys) / sizeof(out->keys[0]))) {
					snprintf(out->keys[out->key_count].uri, sizeof(out->keys[0].uri), "%s", uri);
					current_key = out->key_count;
					out->key_count++;
				}
			}
		} else if (strncmp(tag, "#EXT-X-MAP", 10) == 0) {
			char uri[512] = "";
			tag_attribute(tag, "URI", uri, sizeof(uri));
			if (uri[0]) {
				resolve_url(variant_url, uri, out->init_url, sizeof(out->init_url));
			}
			char br[64] = "";
			if (tag_attribute(tag, "BYTERANGE", br, sizeof(br))) {
				out->init_has_range = parse_byterange(br, 0, &out->init_range_offset,
													  &out->init_range_length);
			}
		} else if (strncmp(tag, "#EXTINF", 7) == 0) {
			double duration = atof(tag + 8 > tag ? tag + 8 : tag);
			// The segment URI is the next non-comment, non-empty line. The
			// byte range travels with it in an EXT-X-BYTERANGE tag in between.
			uint64_t fallback = 0;
			if (out->count > 0) {
				const amphls_segment_t *prev = &out->segments[out->count - 1];
				fallback = prev->has_range ? prev->range_offset + prev->range_length : 0;
			}
			int seg_has_range = 0;
			uint64_t seg_offset = 0, seg_length = 0;
			const char *uri_line = eol ? eol + 1 : NULL;
			while (uri_line && *uri_line == '#') {
				const char *next = strchr(uri_line, '\n');
				size_t n = next ? (size_t)(next - uri_line) : strlen(uri_line);
				while (n > 17 && (uri_line[n - 1] == '\r' || uri_line[n - 1] == ' ')) {
					n--;
				}
				if (n > 17 && strncmp(uri_line, "#EXT-X-BYTERANGE:", 17) == 0) {
					char value[64];
					if (n - 17 < sizeof(value)) {
						memcpy(value, uri_line + 17, n - 17);
						value[n - 17] = '\0';
						seg_has_range =
							parse_byterange(value, fallback, &seg_offset, &seg_length);
					}
				}
				uri_line = next ? next + 1 : NULL;
			}
			if (uri_line) {
				const char *uri_end = strchr(uri_line, '\n');
				size_t uri_len = uri_end ? (size_t)(uri_end - uri_line) : strlen(uri_line);
				while (uri_len && (uri_line[uri_len - 1] == '\r' || uri_line[uri_len - 1] == ' ')) {
					uri_len--;
				}
				if (uri_len == 0) {
					line = eol ? eol + 1 : NULL;
					continue;
				}
				if (out->count == (int)cap) {
					cap *= 2;
					amphls_segment_t *grown =
						realloc(out->segments, cap * sizeof(*out->segments));
					if (!grown) {
						break;
					}
					out->segments = grown;
				}
				amphls_segment_t *seg = &out->segments[out->count];
				memset(seg, 0, sizeof(*seg));
				char uri[512];
				if (uri_len < sizeof(uri)) {
					memcpy(uri, uri_line, uri_len);
					uri[uri_len] = '\0';
					resolve_url(variant_url, uri, seg->url, sizeof(seg->url));
				}
				seg->duration = duration;
				seg->key_index = current_key;
				seg->has_range = seg_has_range;
				seg->range_offset = seg_offset;
				seg->range_length = seg_length;
				out->total_duration += duration > 0 ? duration : 0;
				out->count++;
			}
		}
		line = eol ? eol + 1 : NULL;
	}

	if (out->count == 0) {
		snprintf(error, error_size, "amphls_no_segments");
		amphls_free_playlist(out);
		return false;
	}
	return true;
}

void amphls_free_playlist(amphls_playlist_t *list) {
	if (!list) {
		return;
	}
	free(list->segments);
	list->segments = NULL;
	list->count = 0;
}

const char *amphls_key_for(const amphls_playlist_t *list, int index) {
	if (!list || index < 0 || index >= list->count) {
		return "";
	}
	int key = list->segments[index].key_index;
	if (key < 0 || key >= list->key_count) {
		return "";
	}
	return list->keys[key].uri;
}

// ---------------------------------------------------------------------------
// the quality setting
// ---------------------------------------------------------------------------

// [applemusic] quality: 0 = AAC 256 (the master's default pick), 1 = the
// data-saver HE-AAC 64, 2/3 = the lossless ALAC variants. Dolby Atmos is its
// own switch ([applemusic] atmos): when it is on and a track has the E-AC-3 /
// JOC rendition, that rendition is preferred; otherwise the selected quality
// plays. quality=4 was the old Atmos pill, so it still behaves as Atmos on
// with Lossless as its fallback until the UI migrates the saved value.
bool amphls_atmos_enabled(void) {
	const char *toggle = config_get("applemusic", "atmos", NULL);
	if (toggle && toggle[0]) {
		return toggle[0] == '1' || toggle[0] == 't' || toggle[0] == 'T' ||
			   toggle[0] == 'y' || toggle[0] == 'Y';
	}
	return config_get_int("applemusic", "quality", 0) == 4;
}

static int selected_quality(void) {
	int q = (int)config_get_int("applemusic", "quality", 0);
	if (q == 4) {
		return 2; // legacy Atmos pill: Fall back to Lossless, not Atmos again
	}
	if (q < 0 || q > 3) {
		return 0;
	}
	return q;
}

amphls_codec_t amphls_preferred_codec(void) {
	if (amphls_atmos_enabled()) {
		return AMPHLS_CODEC_EC3;
	}
	int q = selected_quality();
	if (q == 1) {
		return AMPHLS_CODEC_HE_AAC;
	}
	if (q == 2 || q == 3) {
		return AMPHLS_CODEC_ALAC; // the tier (rate window) rides amphls_alac_tier()
	}
	return AMPHLS_CODEC_AAC;
}

void amphls_alac_tier(int *cap, int *floor) {
	int q = selected_quality();
	if (q == 3) {
		*floor = 48001; // Hi-Res: more than 48 kHz
		*cap = 0;
		return;
	}
	*cap = 48000; // Lossless: at or under 48 kHz
	*floor = 0;
}

bool amphls_pick_preferred(const char *master_text, const char *master_url, char *variant_url,
		size_t variant_size, size_t max_fragment_bytes,
		int alac_rate_cap, int alac_rate_floor) {
	// The tier ladder: when Atmos is on it is tried first, then the selected
	// sound quality, then the lower rungs. Hi-Res steps down to Lossless
	// before AAC; Lossless steps to AAC; Atmos falls back to whatever quality
	// the user selected when the track has no Atmos rendition.
	amphls_codec_t ladder[6];
	int caps[6];
	int floors[6];
	int n = 0;
	int q = selected_quality();
	if (amphls_atmos_enabled()) {
		ladder[n] = AMPHLS_CODEC_EC3;
		caps[n] = 0;
		floors[n] = 0;
		n++;
	}
	if (q == 2 || q == 3) {
		ladder[n] = AMPHLS_CODEC_ALAC;
		caps[n] = alac_rate_cap;
		floors[n] = alac_rate_floor;
		n++;
		if (q == 3 && alac_rate_floor > 0) {
			ladder[n] = AMPHLS_CODEC_ALAC;
			caps[n] = 48000;
			floors[n] = 0;
			n++;
		}
		ladder[n] = AMPHLS_CODEC_AAC;
		caps[n] = 48000;
		floors[n] = 0;
		n++;
		ladder[n] = AMPHLS_CODEC_HE_AAC;
		caps[n] = 0;
		floors[n] = 0;
		n++;
	} else if (q == 1) {
		ladder[n] = AMPHLS_CODEC_HE_AAC;
		caps[n] = 0;
		floors[n] = 0;
		n++;
		ladder[n] = AMPHLS_CODEC_AAC;
		caps[n] = 0;
		floors[n] = 0;
		n++;
	} else {
		ladder[n] = AMPHLS_CODEC_AAC;
		caps[n] = 0;
		floors[n] = 0;
		n++;
		ladder[n] = AMPHLS_CODEC_HE_AAC;
		caps[n] = 0;
		floors[n] = 0;
		n++;
	}
	for (int i = 0; i < n; i++) {
		if (amphls_pick_variant(master_text, master_url, ladder[i], variant_url,
								variant_size, max_fragment_bytes, caps[i], floors[i])) {
			return true;
		}
	}
	return false;
}
