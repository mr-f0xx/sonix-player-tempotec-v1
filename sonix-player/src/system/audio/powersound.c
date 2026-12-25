#include "powersound.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "audio.h"
#include "src/system/core/config.h"
#include "src/system/decode/dr_flac.h"
#include "src/system/decode/dr_mp3.h"
#include "src/system/device/system.h"

#define CHUNK 120 // config values are 128 bytes, including the terminator and two guards
#define CHUNKS 5
#define INPUT_CHUNK 512
#define TAIL_FRAMES (POWERSOUND_RATE / 10) // 100 ms, also fills a short PCM
#define FADE_FRAMES (POWERSOUND_RATE / 100) // 10 ms
#define MAX_BYTES (16 * 1024 * 1024) // four seconds at 192 kHz, stereo float64, plus headers

static const char *const labels[] = {"power_sound_none", "power_sound_chime1", "power_sound_chime2", "power_sound_chime3", "power_sound_custom"};

static bool event_ok(powersound_event_t event) { return event == POWERSOUND_ON || event == POWERSOUND_OFF; }
static bool choice_ok(powersound_choice_t choice) { return choice >= POWERSOUND_NONE && choice <= POWERSOUND_CUSTOM; }
static const char *event_key(powersound_event_t event) { return event == POWERSOUND_ON ? "sound_on" : "sound_off"; }

bool powersound_enabled(void) { return config_get_bool("power", "sounds", false); }
void powersound_set_enabled(bool enabled) { config_set_bool("power", "sounds", enabled); }

powersound_choice_t powersound_choice(powersound_event_t event) {
	if (!event_ok(event)) return POWERSOUND_NONE;
	long value = config_get_int("power", event_key(event), event == POWERSOUND_ON ? POWERSOUND_CHIME1 : POWERSOUND_CHIME2);
	return value >= POWERSOUND_NONE && value <= POWERSOUND_CUSTOM ? (powersound_choice_t)value : POWERSOUND_NONE;
}

void powersound_set_choice(powersound_event_t event, powersound_choice_t choice) {
	if (event_ok(event) && choice_ok(choice)) config_set_int("power", event_key(event), choice);
}

const char *powersound_choice_label(powersound_choice_t choice) { return choice_ok(choice) ? labels[choice] : labels[0]; }

static bool relative_valid(const char *path) {
	if (!path || !*path || *path == '/' || strlen(path) >= POWERSOUND_PATH_SIZE) return false;
	for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
		if (*p < 32 || *p == 127 || *p == '\\') return false; // cannot safely round-trip a card path in INI
	}
	const char *part = path;
	while (*part) {
		const char *slash = strchr(part, '/');
		size_t n = slash ? (size_t)(slash - part) : strlen(part);
		if (!n || n > 255 || (n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.')) return false;
		if (!slash) return true;
		part = slash + 1;
	}
	return false;
}

static void path_key(powersound_event_t event, int index, char *key, size_t size) {
	snprintf(key, size, "sound_%s_path_%d", event == POWERSOUND_ON ? "on" : "off", index);
}

bool powersound_custom_path(powersound_event_t event, char *out, size_t size) {
	if (out && size) out[0] = '\0';
	if (!event_ok(event) || !out || !size) return false;
	char *start = out;
	for (int i = 0; i < CHUNKS; i++) {
		char key[32];
		path_key(event, i, key, sizeof(key));
		const char *part = config_get("power", key, "");
		size_t stored = strlen(part);
		if (!stored) break;
		if (stored < 2 || stored > CHUNK + 2 || part[0] != '|' || part[stored - 1] != '|') { start[0] = '\0'; return false; }
		size_t n = stored - 2;
		if (n >= size) { start[0] = '\0'; return false; }
		memcpy(out, part + 1, n);
		out += n;
		size -= n;
		*out = '\0';
		if (n < CHUNK) break;
	}
	return !*start || relative_valid(start);
}

bool powersound_set_custom(powersound_event_t event, const char *path) {
	if (!event_ok(event) || !path || (*path && !relative_valid(path))) return false;
	size_t n = strlen(path);
	for (int i = 0; i < CHUNKS; i++) {
		char key[32], part[CHUNK + 3];
		path_key(event, i, key, sizeof(key));
		size_t take = n > CHUNK ? CHUNK : n;
		// The INI reader trims whitespace at either end; guards preserve a
		// space in a filename even when it happens to land on a chunk edge.
		if (take) { part[0] = '|'; memcpy(part + 1, path, take); part[take + 1] = '|'; part[take + 2] = '\0'; }
		else part[0] = '\0';
		config_set("power", key, part);
		path += take;
		n -= take;
	}
	return n == 0;
}

const char *powersound_default_path(powersound_event_t event) {
	return event == POWERSOUND_OFF ? "Sounds/Power/power_off.wav" : "Sounds/Power/power_on.wav";
}

bool powersound_supported_name(const char *name) {
	if (!name) return false;
	const char *ext = strrchr(name, '.');
	return ext && (!strcasecmp(ext, ".wav") || !strcasecmp(ext, ".flac") || !strcasecmp(ext, ".mp3"));
}

int powersound_card_open(const char *path, bool directory) {
	const char *root = storage_sd_root();
	if (!root || !*root || (path && *path && !relative_valid(path)) || (!directory && (!path || !*path))) { errno = EINVAL; return -1; }
	int fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0 || !path || !*path) return fd;
	while (*path) {
		const char *slash = strchr(path, '/');
		size_t n = slash ? (size_t)(slash - path) : strlen(path);
		char part[256];
		memcpy(part, path, n);
		part[n] = '\0';
		int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC | ((slash || directory) ? O_DIRECTORY : O_NONBLOCK);
		int next = openat(fd, part, flags);
		close(fd);
		if (next < 0) return -1;
		fd = next;
		if (!slash) break;
		path = slash + 1;
	}
	if (!directory) {
		struct stat st;
		if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { close(fd); errno = EINVAL; return -1; }
	}
	return fd;
}

static int open_custom(const char *path) {
	int fd = powersound_card_open(path, false);
	if (fd < 0) return -1;
	struct stat st;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_size > MAX_BYTES) {
		close(fd); errno = EINVAL; return -1;
	}
	return fd;
}

static unsigned le16(const uint8_t *p) { return p[0] | (unsigned)p[1] << 8; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (uint32_t)le16(p + 2) << 16; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }

static bool read_at(int fd, void *out, size_t n, off_t at) {
	uint8_t *p = out;
	while (n) {
		ssize_t got = pread(fd, p, n, at);
		if (got < 0 && errno == EINTR) continue;
		if (got <= 0) return false;
		p += got; n -= (size_t)got; at += got;
	}
	return true;
}

typedef struct { off_t offset; unsigned rate, channels, bits, align; uint64_t frames; bool floating; } wav_t;

static bool wav_probe(int fd, wav_t *out) {
	struct stat st;
	uint8_t head[12], chunk[8], fmt[40];
	if (fstat(fd, &st) != 0 || st.st_size < 44 || !read_at(fd, head, sizeof(head), 0) ||
		memcmp(head, "RIFF", 4) || memcmp(head + 8, "WAVE", 4)) return false;
	uint64_t end = 8 + (uint64_t)le32(head + 4);
	if (end < sizeof(head) || end > (uint64_t)st.st_size) return false;
	wav_t w = {0};
	uint32_t bytes = 0;
	for (uint64_t at = sizeof(head), n = 0; at + sizeof(chunk) <= end && n < 256; n++) {
		if (!read_at(fd, chunk, sizeof(chunk), (off_t)at)) return false;
		uint32_t len = le32(chunk + 4);
		uint64_t payload = at + sizeof(chunk);
		at = payload + len + (len & 1u);
		if (payload + len > end || (at > end && payload + len != end)) return false;
		if (!w.align && !memcmp(chunk, "fmt ", 4)) {
			size_t read = len > sizeof(fmt) ? sizeof(fmt) : len;
			if (read < 16 || !read_at(fd, fmt, read, (off_t)payload)) return false;
			unsigned format = le16(fmt);
			w.bits = le16(fmt + 14);
			w.floating = format == 3;
			static const uint8_t pcm_guid[16] = {1, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
			static const uint8_t float_guid[16] = {3, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
			if (format == 0xfffe) {
				if (read < 40 || le16(fmt + 16) < 22 || !le16(fmt + 18) || le16(fmt + 18) > w.bits) return false;
				if (!memcmp(fmt + 24, pcm_guid, sizeof(pcm_guid))) w.floating = false;
				else if (!memcmp(fmt + 24, float_guid, sizeof(float_guid))) w.floating = true;
				else return false;
			} else if (format != 1 && format != 3) return false;
			w.rate = le32(fmt + 4); w.channels = le16(fmt + 2); w.align = le16(fmt + 12);
			if ((w.channels != 1 && w.channels != 2) || w.rate < 8000 || w.rate > 192000 ||
				(w.floating ? (w.bits != 32 && w.bits != 64) : (w.bits != 8 && w.bits != 16 && w.bits != 24 && w.bits != 32)) ||
				w.align != w.channels * (w.bits / 8)) return false;
		} else if (!w.offset && !memcmp(chunk, "data", 4)) {
			w.offset = (off_t)payload; bytes = len;
		}
		if (w.align && w.offset) {
			if (bytes < w.align || bytes % w.align) return false;
			w.frames = bytes / w.align;
			*out = w; return true;
		}
	}
	return false;
}

static int sample_s16(const uint8_t *p, const wav_t *w) {
	if (w->floating) {
		double value;
		if (w->bits == 32) { uint32_t bits = le32(p); float f; memcpy(&f, &bits, sizeof(f)); value = f; }
		else { uint64_t bits = le64(p); memcpy(&value, &bits, sizeof(value)); }
		if (!isfinite(value)) return 0;
		if (value > 1) return 32767;
		if (value < -1) return -32768;
		return (int)(value * 32768.0);
	}
	if (w->bits == 8) return ((int)*p - 128) * 256;
	return (int)(le16(p + w->bits / 8 - 2) ^ 32768u) - 32768;
}

typedef struct {
	int16_t *pcm;
	size_t frames, capacity, written;
	unsigned rate, channels;
	uint64_t source, output;
	int last_l, last_r, peak;
	bool have_last;
} sink_t;

static bool allocate(sink_t *s, size_t frames) {
	s->capacity = frames + POWERSOUND_LEAD_FRAMES + TAIL_FRAMES;
	s->pcm = calloc(s->capacity, 2 * sizeof(int16_t));
	if (!s->pcm) return false;
	s->written = POWERSOUND_LEAD_FRAMES;
	return true;
}

static bool emit(sink_t *s, int l, int r) {
	if (s->written >= s->capacity - TAIL_FRAMES) return false;
	int a = l < 0 ? -l : l, b = r < 0 ? -r : r;
	if (a > s->peak) s->peak = a;
	if (b > s->peak) s->peak = b;
	s->pcm[s->written * 2] = (int16_t)l;
	s->pcm[s->written * 2 + 1] = (int16_t)r;
	s->written++;
	return true;
}

static bool sink_frame(sink_t *s, int l, int r) {
	if (s->source >= (uint64_t)s->rate * POWERSOUND_MAX_SECONDS) return false;
	if (!s->have_last) { s->last_l = l; s->last_r = r; s->have_last = true; }
	uint64_t at = s->source * POWERSOUND_RATE;
	while (s->output * s->rate <= at) {
		uint64_t pos = s->output * s->rate;
		uint64_t prev = s->source ? (s->source - 1) * POWERSOUND_RATE : 0;
		uint64_t part = s->source ? pos - prev : 0;
		int a = s->last_l + (int)((int64_t)(l - s->last_l) * (int64_t)part / POWERSOUND_RATE);
		int b = s->last_r + (int)((int64_t)(r - s->last_r) * (int64_t)part / POWERSOUND_RATE);
		if (!emit(s, a, b)) return false;
		s->output++;
	}
	s->last_l = l; s->last_r = r; s->source++;
	return true;
}

static void finish(sink_t *s, powersound_clip_t *out) {
	size_t samples = s->written - POWERSOUND_LEAD_FRAMES;
	for (size_t i = 0; i < samples; i++) {
		int fade = 32768;
		if (i < FADE_FRAMES) fade = (int)(i * 32768 / FADE_FRAMES);
		if (samples - 1 - i < FADE_FRAMES) {
			int tail = (int)((samples - 1 - i) * 32768 / FADE_FRAMES);
			if (tail < fade) fade = tail;
		}
		for (int ch = 0; ch < 2; ch++) {
			int sample = s->pcm[(POWERSOUND_LEAD_FRAMES + i) * 2 + ch];
			if (s->peak > POWERSOUND_PEAK) sample = (int)((int64_t)sample * POWERSOUND_PEAK / s->peak);
			s->pcm[(POWERSOUND_LEAD_FRAMES + i) * 2 + ch] = (int16_t)((int64_t)sample * fade / 32768);
		}
	}
	out->pcm = s->pcm; out->frames = s->written + TAIL_FRAMES; s->pcm = NULL;
}

static bool wav_decode(int fd, const wav_t *w, sink_t *s) {
	if (w->frames == 0 || w->frames > (uint64_t)w->rate * POWERSOUND_MAX_SECONDS) return false;
	s->rate = w->rate; s->channels = w->channels;
	if (!allocate(s, (size_t)((w->frames * POWERSOUND_RATE + w->rate - 1) / w->rate))) return false;
	uint8_t buf[INPUT_CHUNK * 2 * 8]; // up to two channels of 64-bit float
	for (uint64_t at = 0; at < w->frames;) {
		size_t n = w->frames - at > INPUT_CHUNK ? INPUT_CHUNK : (size_t)(w->frames - at);
		if (!read_at(fd, buf, n * w->align, w->offset + (off_t)at * w->align)) return false;
		for (size_t i = 0; i < n; i++) {
			int l = sample_s16(buf + i * w->align, w);
			int r = w->channels == 2 ? sample_s16(buf + i * w->align + w->bits / 8, w) : l;
			if (!sink_frame(s, l, r)) return false;
		}
		at += n;
	}
	return true;
}

static size_t codec_read(void *user, void *out, size_t bytes) {
	uint8_t *p = out;
	size_t total = 0;
	while (total < bytes) {
		size_t got = fread(p + total, 1, bytes - total, user);
		total += got;
		if (got == 0) { if (ferror(user) && errno == EINTR) { clearerr(user); continue; } break; }
	}
	return total;
}
static int codec_seek(void *user, int64_t offset, int origin) { return fseek(user, (long)offset, origin) == 0; }
static bool codec_tell(void *user, int64_t *out) { long at = ftell(user); if (at < 0) return false; *out = at; return true; }
static drflac_bool32 flac_seek(void *user, int offset, drflac_seek_origin origin) { return codec_seek(user, offset, origin); }
static drflac_bool32 flac_tell(void *user, drflac_int64 *out) { int64_t at; if (!codec_tell(user, &at)) return false; *out = at; return true; }
static drmp3_bool32 mp3_seek(void *user, int offset, drmp3_seek_origin origin) { return codec_seek(user, offset, origin); }
static drmp3_bool32 mp3_tell(void *user, drmp3_int64 *out) { int64_t at; if (!codec_tell(user, &at)) return false; *out = at; return true; }

static bool format_rate(unsigned rate, unsigned channels) { return rate >= 8000 && rate <= 192000 && (channels == 1 || channels == 2); }

static bool codec_decode(int fd, bool flac, sink_t *s) {
	FILE *f = fdopen(fd, "rb");
	if (!f) { close(fd); return false; }
	int16_t buffer[INPUT_CHUNK * 2];
	bool ok = false;
	uint64_t total = 0, limit;
	if (flac) {
		drflac *dec = drflac_open(codec_read, flac_seek, flac_tell, f, NULL);
		if (!dec) goto flac_done;
		if (!format_rate(dec->sampleRate, dec->channels) || (dec->totalPCMFrameCount && dec->totalPCMFrameCount > (uint64_t)dec->sampleRate * POWERSOUND_MAX_SECONDS)) goto flac_close;
		s->rate = dec->sampleRate; s->channels = dec->channels;
		if (!allocate(s, POWERSOUND_RATE * POWERSOUND_MAX_SECONDS)) goto flac_close;
		limit = (uint64_t)s->rate * POWERSOUND_MAX_SECONDS;
		for (;;) {
			uint64_t got = drflac_read_pcm_frames_s16(dec, INPUT_CHUNK, buffer);
			if (!got) break;
			if (total + got > limit) goto flac_close;
			for (uint64_t i = 0; i < got; i++) {
				int l = buffer[i * s->channels], r = s->channels == 2 ? buffer[i * s->channels + 1] : l;
				if (!sink_frame(s, l, r)) goto flac_close;
			}
			total += got;
		}
		ok = total > 0;
flac_close:
		drflac_close(dec);
flac_done:
		fclose(f);
		return ok;
	}

	drmp3 dec;
	if (!drmp3_init(&dec, codec_read, mp3_seek, mp3_tell, NULL, f, NULL)) { fclose(f); return false; }
	if (!format_rate(dec.sampleRate, dec.channels)) goto mp3_done;
	s->rate = dec.sampleRate; s->channels = dec.channels;
	if (!allocate(s, POWERSOUND_RATE * POWERSOUND_MAX_SECONDS)) goto mp3_done;
	limit = (uint64_t)s->rate * POWERSOUND_MAX_SECONDS;
	// MP3's final frame can include encoder padding. Its advertised frame count
	// is already gapless when Xing/Info is present; otherwise allow one frame.
	uint64_t extra = 1152;
	if (dec.totalPCMFrameCount != DRMP3_UINT64_MAX) {
		uint64_t known = dec.totalPCMFrameCount;
		if (known >= dec.delayInPCMFrames) known -= dec.delayInPCMFrames;
		if (known >= dec.paddingInPCMFrames) known -= dec.paddingInPCMFrames;
		if (known > limit) goto mp3_done;
		extra = dec.delayInPCMFrames + dec.paddingInPCMFrames;
		if (extra > 2304) extra = 2304;
	}
	for (;;) {
		uint64_t got = drmp3_read_pcm_frames_s16(&dec, INPUT_CHUNK, buffer);
		if (!got) break;
		if (total + got > limit + extra) goto mp3_done;
		for (uint64_t i = 0; i < got && total + i < limit; i++) {
			int l = buffer[i * s->channels], r = s->channels == 2 ? buffer[i * s->channels + 1] : l;
			if (!sink_frame(s, l, r)) goto mp3_done;
		}
		total += got;
	}
	ok = total > 0;
mp3_done:
	drmp3_uninit(&dec);
	fclose(f);
	return ok;
}

static const int sine_quarter[65] = {
	0, 804, 1608, 2410, 3212, 4011, 4808, 5602, 6393, 7179, 7962, 8739, 9512, 10278, 11039, 11793, 12539,
	13279, 14010, 14732, 15446, 16151, 16846, 17530, 18204, 18868, 19519, 20159, 20787, 21403, 22005, 22594,
	23170, 23731, 24279, 24811, 25329, 25832, 26319, 26790, 27245, 27683, 28105, 28510, 28898, 29268, 29621,
	29956, 30273, 30571, 30852, 31113, 31356, 31580, 31785, 31971, 32137, 32285, 32412, 32521, 32609, 32678,
	32728, 32757, 32767
};

static int sine_q15(unsigned phase) {
	unsigned part = phase & 255;
	int value = part < 64 ? sine_quarter[part] : part < 128 ? sine_quarter[128 - part] :
		part < 192 ? -sine_quarter[part - 128] : -sine_quarter[256 - part];
	return value;
}

// Smoothstep at the sample rate (not in whole milliseconds): both the
// amplitude and its slope are zero at each edge, so a note cannot click.
static int ramp_q15(size_t frame, size_t duration) {
	int64_t x = (int64_t)frame * 32768 / (int64_t)duration;
	return (int)(x * x * (3 * 32768 - 2 * x) / (32768LL * 32768));
}

static bool builtin(powersound_choice_t choice, powersound_clip_t *out) {
	static const struct { unsigned first, second, split, duration; } tunes[] = {
		{660, 880, 180, 480}, {880, 660, 180, 480}, {740, 988, 220, 560}
	};
	const unsigned i = (unsigned)choice - POWERSOUND_CHIME1;
	if (i >= sizeof(tunes) / sizeof(tunes[0])) return false;
	sink_t s = {0};
	size_t duration = (size_t)tunes[i].duration * POWERSOUND_RATE / 1000;
	size_t split = (size_t)tunes[i].split * POWERSOUND_RATE / 1000;
	const size_t attack = POWERSOUND_RATE * 25 / 1000, release = POWERSOUND_RATE * 80 / 1000;
	if (!allocate(&s, duration)) return false;
	for (size_t frame = 0; frame < duration; frame++) {
		unsigned note = frame >= split;
		size_t start = note ? split : 0, end = note ? duration : split;
		unsigned hz = note ? tunes[i].second : tunes[i].first;
		size_t local = frame - start, span = end - start;
		int env = 32768;
		if (local < attack) env = ramp_q15(local, attack);
		if (span - local <= release) {
			int tail = ramp_q15(span - local - 1, release);
			if (tail < env) env = tail;
		}
		// Each note starts at a zero crossing, not at the previous note's phase.
		unsigned phase = (unsigned)((uint64_t)local * hz * 256 / POWERSOUND_RATE);
		int value = (int)((int64_t)sine_q15(phase) * POWERSOUND_PEAK * env / (32767 * 32768));
		if (!emit(&s, value, value)) { free(s.pcm); return false; }
	}
	finish(&s, out);
	return true;
}

static bool load_path(const char *path, powersound_clip_t *out) {
	if (!powersound_supported_name(path)) return false;
	int fd = open_custom(path);
	if (fd < 0) return false;
	const char *ext = strrchr(path, '.');
	sink_t s = {0};
	bool ok;
	if (!strcasecmp(ext, ".wav")) {
		wav_t w;
		ok = wav_probe(fd, &w) && wav_decode(fd, &w, &s);
		close(fd);
	} else {
		ok = codec_decode(fd, !strcasecmp(ext, ".flac"), &s); // owns fd, including failures
	}
	if (ok) finish(&s, out);
	else free(s.pcm);
	return ok;
}

bool powersound_load(powersound_choice_t choice, const char *path, powersound_clip_t *out) {
	if (!out) return false;
	out->pcm = NULL; out->frames = 0;
	if (choice == POWERSOUND_CUSTOM) return path && *path ? load_path(path, out) : false;
	if (choice == POWERSOUND_NONE) return false;
	return builtin(choice, out);
}

void powersound_clip_free(powersound_clip_t *clip) {
	if (clip) { free(clip->pcm); clip->pcm = NULL; clip->frames = 0; }
}

bool powersound_custom_valid(const char *path) {
	powersound_clip_t clip;
	bool ok = powersound_load(POWERSOUND_CUSTOM, path, &clip);
	powersound_clip_free(&clip);
	return ok;
}

static powersound_result_t play_selection(powersound_event_t event, powersound_choice_t choice, const char *path, bool shutdown) {
	if (!event_ok(event) || choice == POWERSOUND_NONE) return POWERSOUND_DISABLED;
	if (!choice_ok(choice)) return POWERSOUND_INVALID;
	powersound_clip_t clip = {0};
	if (choice == POWERSOUND_CUSTOM) {
		if (!path) return POWERSOUND_INVALID;
		if (path[0]) {
			if (!relative_valid(path)) return POWERSOUND_INVALID;
			int fd = powersound_card_open(path, false);
			if (fd < 0) return POWERSOUND_MISSING;
			close(fd);
			if (!powersound_load(choice, path, &clip)) return POWERSOUND_INVALID;
		} else {
			char candidate[POWERSOUND_PATH_SIZE];
			snprintf(candidate, sizeof(candidate), "%s", powersound_default_path(event));
			bool found = false;
			const char *const extensions[] = {".wav", ".flac", ".mp3"};
			for (size_t i = 0; i < sizeof(extensions) / sizeof(extensions[0]); i++) {
				char *dot = strrchr(candidate, '.');
				if (!dot) break;
				strcpy(dot, extensions[i]);
				int fd = powersound_card_open(candidate, false);
				if (fd < 0) continue;
				close(fd); found = true;
				if (powersound_load(choice, candidate, &clip)) break;
				return POWERSOUND_INVALID;
			}
			if (!found) return POWERSOUND_MISSING;
		}
	} else if (!powersound_load(choice, NULL, &clip)) return POWERSOUND_INVALID;
	bool ok = audio_power_sound_play(clip.pcm, clip.frames, shutdown);
	powersound_clip_free(&clip);
	return ok ? POWERSOUND_OK : POWERSOUND_BUSY;
}

static powersound_result_t play(powersound_event_t event, bool shutdown, bool preview) {
	if (!event_ok(event)) return POWERSOUND_DISABLED;
	if (!preview && !powersound_enabled()) return POWERSOUND_DISABLED;
	powersound_choice_t choice = powersound_choice(event);
	char path[POWERSOUND_PATH_SIZE];
	const char *custom = NULL;
	if (choice == POWERSOUND_CUSTOM && powersound_custom_path(event, path, sizeof(path))) custom = path;
	return play_selection(event, choice, custom, shutdown);
}

powersound_result_t powersound_play(powersound_event_t event, bool shutdown) { return play(event, shutdown, false); }
powersound_result_t powersound_preview(powersound_event_t event) { return play(event, false, true); }
powersound_result_t powersound_preview_selection(powersound_event_t event, powersound_choice_t choice, const char *path) {
	return play_selection(event, choice, path, false);
}
