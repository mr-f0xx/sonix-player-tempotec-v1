// Apple Music ALAC end to end on the host: a canned HTTP daemon hands the
// producer an init segment with an `alac` box and one media fragment whose
// access units are real ALAC frames (uncompressed ones, which the decoder
// implements), and the decoder reads the ring back as PCM. What is under test
// is the ALAC half of the pipeline: the init parse and cookie, the four-byte
// length framing instead of ADTS, the codec hand-off through ampstream_info(),
// and alac_fill()'s buffered path. No Apple anything, no wrapper, no files.
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/ampfp4.h"
#include "src/system/streaming/amphls.h"
#include "src/system/streaming/ampkey.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/decode/decode.h"
#include "src/system/core/config.h"
#include "src/system/net/http.h"

#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// a tiny big-endian box writer
// ---------------------------------------------------------------------------

typedef struct {
	uint8_t *buf;
	size_t len;
	size_t cap;
} fbuf_t;

static void fpush(fbuf_t *b, const void *data, size_t n) {
	if (b->len + n > b->cap) {
		size_t want = b->cap ? b->cap * 2 : 8192;
		while (want < b->len + n) {
			want *= 2;
		}
		b->buf = realloc(b->buf, want);
		assert(b->buf);
		b->cap = want;
	}
	memcpy(b->buf + b->len, data, n);
	b->len += n;
}
static void fu32(fbuf_t *b, uint32_t v) {
	uint8_t x[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v};
	fpush(b, x, 4);
}
static void fu16(fbuf_t *b, uint16_t v) {
	uint8_t x[2] = {(uint8_t)(v >> 8), (uint8_t)v};
	fpush(b, x, 2);
}
static void fu8(fbuf_t *b, uint8_t v) { fpush(b, &v, 1); }

static size_t fbox(fbuf_t *b, const char *type) {
	size_t at = b->len;
	fu32(b, 0); // size, patched by fbox_end
	fpush(b, type, 4);
	return at;
}
static void fbox_end(fbuf_t *b, size_t at) {
	uint32_t size = (uint32_t)(b->len - at);
	b->buf[at] = (uint8_t)(size >> 24);
	b->buf[at + 1] = (uint8_t)(size >> 16);
	b->buf[at + 2] = (uint8_t)(size >> 8);
	b->buf[at + 3] = (uint8_t)size;
}

// ---------------------------------------------------------------------------
// the ALAC fixtures: an uncompressed access unit and the init that describes it
// ---------------------------------------------------------------------------

// The fragment is deliberately larger than the four megabytes the producer
// once hard-coded: Apple's 24/96 slices weigh 5.8 MB, and the scratch has to
// grow to what the playlist announced rather than refuse them. 20000 access
// units of 64 frames at 16-bit stereo land just over five megabytes.
#define AU_COUNT 20000
#define AU_FRAMES 64

// ALAC bit writer: MSB first, as alac.c's readbits() reads.
typedef struct {
	uint8_t *buf;
	size_t len;
	unsigned bits;
} bw_t;

static void bw_bits(bw_t *w, uint32_t v, int n) {
	for (int i = n - 1; i >= 0; i--) {
		if ((w->bits & 7u) == 0) {
			w->buf[w->len++] = 0;
		}
		if ((v >> i) & 1u) {
			w->buf[w->len - 1] |= (uint8_t)(0x80u >> (w->bits & 7u));
		}
		w->bits++;
	}
}

static short expected_pcm[AU_COUNT * AU_FRAMES * 2];

// One access unit, built straight into the segment buffer: the header bits,
// then the samples verbatim. alac.c reads left/right pairs and deinterlaces
// with a zero weight, so the decoded PCM is exactly these numbers.
static size_t build_au(fbuf_t *b, int au) {
	uint8_t tmp[512];
	bw_t w = {.buf = tmp, .len = 0, .bits = 0};
	bw_bits(&w, 1, 3);	// two channels
	bw_bits(&w, 0, 4);	// unused
	bw_bits(&w, 0, 12); // unused
	bw_bits(&w, 0, 1);	// no explicit sample count: frameLength applies
	bw_bits(&w, 0, 2);	// no partially uncompressed bytes
	bw_bits(&w, 1, 1);	// uncompressed
	short *e = expected_pcm + au * AU_FRAMES * 2;
	for (int i = 0; i < AU_FRAMES; i++) {
		short left = (short)(au * 1000 + i * 37);
		short right = (short)(-(au * 1000 + i * 37) - 7);
		bw_bits(&w, (uint16_t)left, 16);
		bw_bits(&w, (uint16_t)right, 16);
		e[i * 2] = left;
		e[i * 2 + 1] = right;
	}
	fpush(b, tmp, w.len);
	return w.len;
}

// moov/trak/tkhd/hdlr/mdia/minf/stbl/stsd/{enca + alac}. The ALACSpecificConfig
// is copied verbatim by ampfp4_parse_init(), so its 24 bytes are the contract.
static void build_init(fbuf_t *b) {
	size_t ftyp = fbox(b, "ftyp");
	fpush(b, "M4A ", 4);
	fu32(b, 0);
	fpush(b, "M4A mp42isom", 12);
	fbox_end(b, ftyp);

	size_t moov = fbox(b, "moov");
	size_t trak = fbox(b, "trak");
	size_t tkhd = fbox(b, "tkhd");
	fu32(b, 0x00000007); // version 0, enabled | in movie | in preview
	fu32(b, 0);			 // creation
	fu32(b, 0);			 // modification
	fu32(b, 1);			 // track id: tkhd payload +12
	fu32(b, 0);			 // reserved
	fu32(b, 1000);		 // duration
	fbox_end(b, tkhd);

	size_t hdlr = fbox(b, "hdlr");
	fu32(b, 0);			  // version/flags
	fu32(b, 0);			  // pre_defined
	fpush(b, "soun", 4); // handler: hdlr type + 12
	fu32(b, 0);
	fu32(b, 0);
	fu32(b, 0);
	fbox_end(b, hdlr);

	size_t mdia = fbox(b, "mdia");
	size_t minf = fbox(b, "minf");
	size_t stbl = fbox(b, "stbl");
	size_t stsd = fbox(b, "stsd");
	fu32(b, 0); // version/flags
	fu32(b, 1); // one entry
	size_t entry = fbox(b, "enca");
	for (int i = 0; i < 6; i++) {
		fu8(b, 0); // reserved
	}
	fu16(b, 1); // data reference index
	fu32(b, 0); // version/revision
	fu32(b, 0); // vendor
	fu16(b, 2); // channel count
	fu16(b, 16); // sample size
	fu16(b, 0); // pre_defined
	fu16(b, 0); // reserved
	fu32(b, 44100u << 16); // sample rate 16.16

	size_t alac = fbox(b, "alac");
	fu32(b, 0); // version/flags
	// ALACSpecificConfig
	fu32(b, AU_FRAMES); // frameLength
	fu8(b, 0);			// compatibleVersion
	fu8(b, 16);			// bitDepth
	fu8(b, 40);			// pb
	fu8(b, 10);			// mb
	fu8(b, 14);			// kb
	fu8(b, 2);			// numChannels
	fu16(b, 255);		// maxRun
	fu32(b, 0);			// maxFrameBytes
	fu32(b, 0);			// avgBitRate
	fu32(b, 44100);		// sampleRate
	fbox_end(b, alac);
	fbox_end(b, entry);
	fbox_end(b, stsd);
	fbox_end(b, stbl);
	fbox_end(b, minf);
	fbox_end(b, mdia);
	fbox_end(b, trak);
	fbox_end(b, moov);
}

// An `enca` entry whose sinf/frma says `ec-3`: Apple's Atmos rendition has no
// esds and no AudioSpecificConfig, and the sample entry is where the codec is
// learned before the first syncframe arrives.
static void build_ec3_init(fbuf_t *b) {
	size_t ftyp = fbox(b, "ftyp");
	fpush(b, "M4A ", 4);
	fu32(b, 0);
	fpush(b, "M4A mp42isom", 12);
	fbox_end(b, ftyp);

	size_t moov = fbox(b, "moov");
	size_t trak = fbox(b, "trak");
	size_t tkhd = fbox(b, "tkhd");
	fu32(b, 0x00000007);
	fu32(b, 0);
	fu32(b, 0);
	fu32(b, 1); // track id
	fu32(b, 0);
	fu32(b, 1000);
	fbox_end(b, tkhd);

	size_t hdlr = fbox(b, "hdlr");
	fu32(b, 0);
	fu32(b, 0);
	fpush(b, "soun", 4);
	fu32(b, 0);
	fu32(b, 0);
	fu32(b, 0);
	fbox_end(b, hdlr);

	size_t mdia = fbox(b, "mdia");
	size_t minf = fbox(b, "minf");
	size_t stbl = fbox(b, "stbl");
	size_t stsd = fbox(b, "stsd");
	fu32(b, 0);
	fu32(b, 1);
	size_t entry = fbox(b, "enca");
	for (int i = 0; i < 6; i++) {
		fu8(b, 0);
	}
	fu16(b, 1);
	fu32(b, 0);
	fu32(b, 0);
	fu16(b, 6); // channel count, as Apple writes the 5.1 bed
	fu16(b, 16);
	fu16(b, 0);
	fu16(b, 0);
	fu32(b, 48000u << 16);

	size_t sinf = fbox(b, "sinf");
	size_t frma = fbox(b, "frma");
	fpush(b, "ec-3", 4);
	fbox_end(b, frma);
	fbox_end(b, sinf);
	fbox_end(b, entry);
	fbox_end(b, stsd);
	fbox_end(b, stbl);
	fbox_end(b, minf);
	fbox_end(b, mdia);
	fbox_end(b, trak);
	fbox_end(b, moov);
}

static void ec3_init_parse_check(void) {
	fbuf_t b = {0};
	build_ec3_init(&b);
	ampfp4_init_t init;
	char error[128] = "";
	assert(ampfp4_parse_init(b.buf, b.len, &init, error, sizeof(error)));
	assert(init.is_ec3);
	assert(init.eac3);
	assert(!init.is_alac);
	assert(init.channels == 6);
	assert(init.sample_rate == 48000);
	free(b.buf);
	puts("PASS E-AC-3 init: frma ec-3 recognised, 5.1/48 kHz kept for the stereo fold");
}

// moof{mfhd,traf{tfhd,trun}} followed by mdat. No senc: the samples are clear,
// and the init's only description has a zero scheme, so the producer copies
// them through instead of asking the wrapper.
static void build_segment(fbuf_t *b) {
	// The AUs first, into a scratch of their own: the sample table needs
	// every size before the moof can be written.
	fbuf_t aus = {0};
	size_t sizes[AU_COUNT];
	for (int i = 0; i < AU_COUNT; i++) {
		sizes[i] = build_au(&aus, i);
	}

	size_t moof = fbox(b, "moof");
	size_t mfhd = fbox(b, "mfhd");
	fu32(b, 0);
	fu32(b, 1);
	fbox_end(b, mfhd);

	size_t traf = fbox(b, "traf");
	size_t tfhd = fbox(b, "tfhd");
	fu32(b, 0); // no optional fields
	fu32(b, 1); // track id
	fbox_end(b, tfhd);

	size_t trun = fbox(b, "trun");
	fu32(b, 0x000201); // version 0, data-offset + sample-size present
	fu32(b, AU_COUNT);
	size_t data_offset_at = b->len;
	fu32(b, 0); // patched below
	for (int i = 0; i < AU_COUNT; i++) {
		fu32(b, (uint32_t)sizes[i]);
	}
	fbox_end(b, trun);
	fbox_end(b, traf);
	fbox_end(b, moof);

	uint32_t data_offset = (uint32_t)(b->len + 8); // mdat payload, from moof start
	b->buf[data_offset_at] = (uint8_t)(data_offset >> 24);
	b->buf[data_offset_at + 1] = (uint8_t)(data_offset >> 16);
	b->buf[data_offset_at + 2] = (uint8_t)(data_offset >> 8);
	b->buf[data_offset_at + 3] = (uint8_t)data_offset;
	(void)trun;

	size_t mdat = fbox(b, "mdat");
	(void)mdat;
	fpush(b, aus.buf, aus.len);
	fbox_end(b, mdat);
	free(aus.buf);
}

// ---------------------------------------------------------------------------
// the fake HTTP daemon and the decrypt door
// ---------------------------------------------------------------------------

static fbuf_t g_init, g_seg, g_track;
static char g_master[512], g_variant[512];
static int g_http_port;

// The variant names one resource and selects init and fragment with byte
// ranges, exactly as Apple's renditions do. The server below answers the init
// range with a 200 (the whole file, which the producer has to slice itself)
// and the fragment range with the real 206, so both branches are exercised.
static void build_playlists(void) {
	snprintf(g_master, sizeof(g_master),
			 "#EXTM3U\n"
			 "#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=1000000,"
			 "AUDIO=\"audio-alac-stereo-48000-24\"\n"
			 "variant.m3u8\n");
	snprintf(g_variant, sizeof(g_variant),
			 "#EXTM3U\n"
			 "#EXT-X-VERSION:7\n"
			 "#EXT-X-MAP:URI=\"track.mp4\",BYTERANGE=\"%zu@0\"\n"
			 "#EXT-X-KEY:METHOD=SAMPLE-AES,URI=\"skd://unit.test/k\","
			 "KEYFORMAT=\"com.apple.streamingkeydelivery\"\n"
			 "#EXTINF:1.0,\n"
			 "#EXT-X-BYTERANGE:%zu@%zu\n"
			 "track.mp4\n",
			 g_init.len, g_seg.len, g_init.len);
}

// Native session/playback/license stand-ins: the local daemon serves the
// playlists and clear ALAC samples; no license is needed for plain samples.
bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	(void)error;
	(void)error_size;
	memset(out, 0, sizeof(*out));
	snprintf(out->dev_token, sizeof(out->dev_token), "dev");
	snprintf(out->music_user_token, sizeof(out->music_user_token), "mus");
	out->authenticated = true;
	return true;
}

int ampapi_playback(const char *dev_token, const char *music_user_token, const char *adam_id,
					char *playlist_url, size_t playlist_size, char *key_server,
					size_t key_server_size, char *error, size_t error_size) {
	(void)dev_token;
	(void)music_user_token;
	(void)adam_id;
	(void)key_server;
	(void)key_server_size;
	(void)error;
	(void)error_size;
	snprintf(playlist_url, playlist_size, "http://127.0.0.1:%d/master.m3u8", g_http_port);
	return 0;
}

bool ampkey_fetch(const char *adam_id, const char *key_uri, ampfairplay_key_t *out, char *error,
				  size_t error_size) {
	(void)adam_id;
	(void)key_uri;
	(void)out;
	if (error && error_size) {
		snprintf(error, error_size, "not needed");
	}
	return false;
}

static int listen_port(int *out) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 4) != 0) {
		close(fd);
		return -1;
	}
	socklen_t len = sizeof(addr);
	getsockname(fd, (struct sockaddr *)&addr, &len);
	*out = ntohs(addr.sin_port);
	return fd;
}

static void *http_serve(void *arg) {
	int lfd = (int)(intptr_t)arg;
	for (;;) {
		int fd = accept(lfd, NULL, NULL);
		if (fd < 0) {
			return NULL;
		}
		char req[2048];
		size_t got = 0;
		bool whole = false;
		while (!whole && got < sizeof(req) - 1) {
			ssize_t r = read(fd, req + got, sizeof(req) - 1 - got);
			if (r <= 0) {
				break;
			}
			got += (size_t)r;
			req[got] = '\0';
			if (strstr(req, "\r\n\r\n")) {
				whole = true;
			}
		}
		const char *text = NULL;
		const uint8_t *bin = NULL;
		size_t blen = 0;
		int status = 200;
		if (strstr(req, "GET /playback?adam_id=4401234567 ")) {
			text = "{\"songList\":[{\"songId\":\"4401234567\","
				   "\"hls-playlist-url\":\"http://127.0.0.1:PLACEHOLDER/master.m3u8\"}]}";
		} else if (strstr(req, "GET /master.m3u8 ")) {
			text = g_master;
		} else if (strstr(req, "GET /variant.m3u8 ")) {
			text = g_variant;
		} else if (strstr(req, "GET /track.mp4 ")) {
			long start = -1, end = -1;
			const char *range = strstr(req, "Range: bytes=");
			if (range) {
				sscanf(range + 13, "%ld-%ld", &start, &end);
			}
			if (start == (long)g_init.len && end >= start) {
				bin = g_track.buf + start;
				blen = (size_t)(end - start + 1);
				status = 206;
			} else {
				// The init's range (offset 0) is answered with the whole
				// resource: the producer must skip and truncate it itself.
				bin = g_track.buf;
				blen = g_track.len;
			}
		} else {
			status = 404;
		}
		char body[1024];
		if (text && strstr(text, "PLACEHOLDER")) {
			char port[8];
			snprintf(port, sizeof(port), "%d", g_http_port);
			const char *cut = strstr(text, "PLACEHOLDER");
			snprintf(body, sizeof(body), "%.*s%s%s", (int)(cut - text), text, port,
					 cut + strlen("PLACEHOLDER"));
			text = body;
		}
		if (!text) {
			text = "";
		}
		size_t n = bin ? blen : strlen(text);
		char head[256];
		int hn = snprintf(head, sizeof(head),
						  "HTTP/1.1 %d %s\r\nContent-Type: application/octet-stream\r\n"
						  "Content-Length: %zu\r\nConnection: close\r\n\r\n",
						  status, status == 200 ? "OK" : "Not Found", n);
		(void)!write(fd, head, (size_t)hn);
		size_t sent = 0;
		const uint8_t *src = bin ? bin : (const uint8_t *)text;
		while (sent < n) {
			ssize_t w = write(fd, src + sent, n - sent);
			if (w <= 0) {
				break;
			}
			sent += (size_t)w;
		}
		close(fd);
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// the test
// ---------------------------------------------------------------------------

// The variant pick carries a fragment-size ceiling: a 24/96 rendition's
// fifteen-second slice is 5.8 MB and plays, a 24/192 one is 11 to 12.5 MB
// and plays on the 14 MB scratch the firmware ships, while a smaller budget
// steps down to the 24/96 under it. The numbers are the ones the real
// 忘れじの言の葉 master carries, with the 192 group's bandwidth scaled the
// way Apple's masters declare it.
static void pick_filter_checks(void) {
	const char *master =
		"#EXTM3U\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=258769,BANDWIDTH=270006,CODECS=\"mp4a.40.2\","
		"AUDIO=\"audio-stereo-256\"\n"
		"aac256.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=5887290,BANDWIDTH=6194276,CODECS=\"alac\","
		"AUDIO=\"audio-alac-stereo-192000-24\"\n"
		"alac192.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=2843645,BANDWIDTH=3097138,CODECS=\"alac\","
		"AUDIO=\"audio-alac-stereo-96000-24\"\n"
		"alac96.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=1710975,BANDWIDTH=1868094,CODECS=\"alac\","
		"AUDIO=\"audio-alac-stereo-48000-24\"\n"
		"alac48.m3u8\n";
	char url[640];
	// No ceiling: the 24/192 rendition, the highest bandwidth, wins.
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
							   sizeof(url), 0, 0, 0) &&
		   strstr(url, "alac192.m3u8"));
	// The firmware's scratch carries a 24/192 slice: 6.6 Mbps peak is 12.4 MB
	// over fifteen seconds, inside the 14 MB budget.
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
							   sizeof(url), 14 * 1024 * 1024, 0, 0) &&
		   strstr(url, "alac192.m3u8"));
	// The old eight-megabyte scratch could not hold it: the 24/96 under it
	// played, and a pick against that ceiling still asks for it.
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
							   sizeof(url), 8 * 1024 * 1024, 0, 0) &&
		   strstr(url, "alac96.m3u8"));
	// A four-megabyte scratch cannot hold even the 96: the 24/48 under it
	// plays.
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
							   sizeof(url), 4 * 1024 * 1024, 0, 0) &&
		   strstr(url, "alac48.m3u8"));
	// Neither ALAC slice fits: the pick refuses, and the fallback chain lands
	// on the AAC 256 variant.
	assert(!amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
								sizeof(url), 1024 * 1024, 0, 0));
	assert(amphls_pick_preferred(master, "http://x/P_default.m3u8", url, sizeof(url),
								 1024 * 1024, 0, 0) &&
		   strstr(url, "aac256.m3u8"));
	// The ALAC rate tiers: Lossless keeps the rate at or under 48 kHz, Hi-Res
	// asks for more. The groups' names carry the rates the real catalog uses.
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
							   sizeof(url), 8 * 1024 * 1024, 48000, 0) &&
		   strstr(url, "alac48.m3u8"));
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
							   sizeof(url), 8 * 1024 * 1024, 0, 48001) &&
		   strstr(url, "alac96.m3u8"));
	// On the scratch the firmware ships the Hi-Res tier reaches 192 kHz.
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
							   sizeof(url), 14 * 1024 * 1024, 0, 48001) &&
		   strstr(url, "alac192.m3u8"));
	assert(!amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_ALAC, url,
								sizeof(url), 8 * 1024 * 1024, 0, 96001)); // 192 busts the budget
	puts("PASS alac rate tiers pick the rendition the quality asks for");
	puts("PASS variant pick keeps the hi-res rendition and drops what cannot fit");
}

// Dolby Atmos is the E-AC-3 rendition in the master, named by an
// `audio-atmos` group or an ec-3 CODECS attribute. Its separate toggle is
// preferred when on; when a track has no Atmos variant the ladder falls back
// to the selected sound quality (ALAC Lossless here), then to AAC.
static void pick_atmos_checks(void) {
	const char *master =
		"#EXTM3U\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=258769,BANDWIDTH=270006,CODECS=\"mp4a.40.2\","
		"AUDIO=\"audio-stereo-256\"\n"
		"aac256.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=768000,BANDWIDTH=800000,CODECS=\"ec-3\","
		"AUDIO=\"audio-atmos-2768\"\n"
		"atmos.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=2843645,BANDWIDTH=3097138,CODECS=\"alac\","
		"AUDIO=\"audio-alac-stereo-96000-24\"\n"
		"alac96.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=1710975,BANDWIDTH=1868094,CODECS=\"alac\","
		"AUDIO=\"audio-alac-stereo-48000-24\"\n"
		"alac48.m3u8\n";
	const char *no_atmos =
		"#EXTM3U\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=258769,BANDWIDTH=270006,CODECS=\"mp4a.40.2\"\n"
		"aac256.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=2843645,BANDWIDTH=3097138,CODECS=\"alac\","
		"AUDIO=\"audio-alac-stereo-96000-24\"\n"
		"alac96.m3u8\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=1710975,BANDWIDTH=1868094,CODECS=\"alac\","
		"AUDIO=\"audio-alac-stereo-48000-24\"\n"
		"alac48.m3u8\n";
	char url[640];
	int cap = 0, floor = 0;
	assert(amphls_pick_variant(master, "http://x/P_default.m3u8", AMPHLS_CODEC_EC3, url,
							   sizeof(url), 0, 0, 0) &&
		   strstr(url, "atmos.m3u8"));

	// Atmos off + Lossless: even the Atmos master plays ALAC, not E-AC-3.
	config_set_int("applemusic", "atmos", 0);
	config_set_int("applemusic", "quality", 2);
	amphls_alac_tier(&cap, &floor);
	assert(amphls_preferred_codec() == AMPHLS_CODEC_ALAC);
	assert(amphls_pick_preferred(master, "http://x/P_default.m3u8", url, sizeof(url), 0,
								 cap, floor) &&
		   strstr(url, "alac48.m3u8"));

	// Atmos on + Lossless: the Atmos rendition wins; without Atmos the
	// selected Lossless rendition plays.
	config_set_int("applemusic", "atmos", 1);
	assert(amphls_atmos_enabled());
	assert(amphls_preferred_codec() == AMPHLS_CODEC_EC3);
	assert(amphls_pick_preferred(master, "http://x/P_default.m3u8", url, sizeof(url), 0,
								 cap, floor) &&
		   strstr(url, "atmos.m3u8"));
	assert(amphls_pick_preferred(no_atmos, "http://x/P_default.m3u8", url, sizeof(url), 0,
								 cap, floor) &&
		   strstr(url, "alac48.m3u8"));

	// Atmos on + Hi-Res: preferred Atmos, else the selected Hi-Res tier.
	config_set_int("applemusic", "quality", 3);
	amphls_alac_tier(&cap, &floor);
	assert(cap == 0 && floor == 48001);
	assert(amphls_pick_preferred(master, "http://x/P_default.m3u8", url, sizeof(url), 0,
								 cap, floor) &&
		   strstr(url, "atmos.m3u8"));
	assert(amphls_pick_preferred(no_atmos, "http://x/P_default.m3u8", url, sizeof(url), 0,
								 cap, floor) &&
		   strstr(url, "alac96.m3u8"));

	// Atmos off + Hi-Res: never the Atmos variant, even when the track has it.
	config_set_int("applemusic", "atmos", 0);
	assert(amphls_pick_preferred(master, "http://x/P_default.m3u8", url, sizeof(url), 0,
								 cap, floor) &&
		   strstr(url, "alac96.m3u8"));

	// The old quality=4 pill is read as Atmos on with Lossless as fallback.
	config_set("applemusic", "atmos", "");
	config_set_int("applemusic", "quality", 4);
	amphls_alac_tier(&cap, &floor);
	assert(amphls_atmos_enabled());
	assert(amphls_preferred_codec() == AMPHLS_CODEC_EC3);
	assert(cap == 48000 && floor == 0);
	assert(amphls_pick_preferred(no_atmos, "http://x/P_default.m3u8", url, sizeof(url), 0,
								 cap, floor) &&
		   strstr(url, "alac48.m3u8"));

	// A plain ec-3 variant with no AUDIO group is still E-AC-3.
	const char *plain =
		"#EXTM3U\n"
		"#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=768000,BANDWIDTH=800000,CODECS=\"ec-3\"\n"
		"plain-atmos.m3u8\n";
	assert(amphls_pick_variant(plain, "http://x/P_default.m3u8", AMPHLS_CODEC_EC3, url,
							   sizeof(url), 0, 0, 0) &&
		   strstr(url, "plain-atmos.m3u8"));
	config_set_int("applemusic", "atmos", 0);
	config_set_int("applemusic", "quality", 0);
	puts("PASS Atmos/E-AC-3 classification, separate toggle priority and quality fallback");
}

int main(void) {
	setvbuf(stdout, NULL, _IONBF, 0);

	pick_filter_checks();
	ec3_init_parse_check();

	build_init(&g_init);
	build_segment(&g_seg);
	fpush(&g_track, g_init.buf, g_init.len);
	fpush(&g_track, g_seg.buf, g_seg.len);
	build_playlists();

	int http_port = 0, http_fd = listen_port(&http_port);
	assert(http_fd >= 0);
	g_http_port = http_port;
	pthread_t http_thread;
	pthread_create(&http_thread, NULL, http_serve, (void *)(intptr_t)http_fd);

	// The queue's storefront picks the ALAC variant.
	char config_path[128];
	snprintf(config_path, sizeof(config_path), "/tmp/ampalac-%ld.ini", (long)getpid());
	unlink(config_path);
	(void)config_init(config_path); // no file yet: defaults are fine
	pick_atmos_checks();
	config_set_int("applemusic", "quality", 2);
	config_set("applemusic", "storefront", "jp");

	ampapi_song_t track = {0};
	snprintf(track.id, sizeof(track.id), "4401234567");
	snprintf(track.title, sizeof(track.title), "ALAC Test");
	snprintf(track.artist, sizeof(track.artist), "Test Artist");
	track.duration_ms = 1000;
	char paths[1][AMP_PATH_MAX], error[192] = "";
	const char *pointers[1];
	int queued = 0, selected = 0;
	assert(ampstream_queue(&track, 1, 0, paths, pointers, &queued, &selected, error,
						   sizeof(error)));
	assert(queued == 1 && selected == 0 && ampstream_owns(paths[0]));

	ampstream_prepare(paths[0], sizeof(paths[0]));
	decoder_t *dec = decoder_open(paths[0], decode_detect_format(paths[0]));
	if (!dec) {
		char why[192];
		ampstream_take_error(why, sizeof(why));
		fprintf(stderr, "decoder_open failed: %s\n", why);
		assert(0);
	}

	// The codec hand-off: the .aac pseudo-name, but the init said ALAC.
	assert(decoder_is_buffered(dec));
	assert(decoder_codec_name(dec) && strcmp(decoder_codec_name(dec), "ALAC") == 0);
	assert(!decoder_is_lossy(dec));
	assert(decoder_channels(dec) == 2);
	assert(decoder_sample_rate(dec) == 44100);
	assert(decoder_source_bits(dec) == 16);

	uint64_t count = 0;
	short pcm[AU_FRAMES * 2];
	for (;;) {
		assert(decoder_wait_buffered(dec, NULL));
		uint64_t got = decoder_read_pcm_frames_s16(dec, AU_FRAMES, pcm);
		if (!got) {
			break;
		}
		assert(got <= AU_FRAMES);
		assert(count + got <= (uint64_t)(AU_COUNT * AU_FRAMES));
		for (uint64_t i = 0; i < got * 2; i++) {
			short want = expected_pcm[count * 2 + i];
			if (pcm[i] != want) {
				fprintf(stderr, "frame %llu sample %llu: got %d want %d\n",
						(unsigned long long)count, (unsigned long long)i, pcm[i], want);
				assert(0);
			}
		}
		count += got;
	}
	assert(!decoder_buffered_failed(dec));
	assert(count == (uint64_t)(AU_COUNT * AU_FRAMES));

	decoder_close(dec);
	ampstream_reset();

	shutdown(http_fd, SHUT_RDWR);
	close(http_fd);
	pthread_join(http_thread, NULL);
	printf("ALAC stream tests passed: %d exact PCM frames via amp:// -> ring -> ALAC\n",
		   AU_COUNT * AU_FRAMES);
	return 0;
}
