#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DR_MP3_IMPLEMENTATION
#include "src/system/decode/dr_mp3.h"
#define DR_FLAC_IMPLEMENTATION
#include "src/system/decode/dr_flac.h"
#include "src/system/audio/powersound.h"
#include "src/system/core/config.h"

static char root[512];
static int calls;
static bool last_shutdown, fail_audio;
static size_t last_frames;

const char *storage_sd_root(void) { return root; }
bool audio_power_sound_play(const int16_t *pcm, size_t frames, bool shutdown) {
	assert(pcm && frames > 0 && frames <= (size_t)POWERSOUND_RATE * (POWERSOUND_MAX_SECONDS + 1));
	for (size_t i = 0; i < frames * 2; i++) assert(pcm[i] >= -POWERSOUND_PEAK && pcm[i] <= POWERSOUND_PEAK);
	calls++; last_shutdown = shutdown; last_frames = frames;
	return !fail_audio;
}

static void path(char *out, size_t size, const char *name) {
	size_t a = strlen(root), b = strlen(name); assert(a + b + 2 <= size);
	memcpy(out, root, a); out[a] = '/'; memcpy(out + a + 1, name, b + 1);
}
static void mkdirs(const char *name) {
	char p[512]; path(p, sizeof(p), name);
	assert(mkdir(p, 0700) == 0 || errno == EEXIST);
}
static void put16(FILE *f, unsigned v) { fputc(v & 255, f); fputc((v >> 8) & 255, f); }
static void put32(FILE *f, uint32_t v) { put16(f, v & 65535); put16(f, v >> 16); }
static void wav(const char *name, unsigned rate, unsigned channels, unsigned bits, unsigned frames, bool floating) {
	char p[512]; path(p, sizeof(p), name);
	FILE *f = fopen(p, "wb"); assert(f);
	unsigned align = channels * (bits / 8), data = frames * align;
	fwrite("RIFF", 1, 4, f); put32(f, 36 + data); fwrite("WAVEfmt ", 1, 8, f); put32(f, 16);
	put16(f, floating ? 3 : 1); put16(f, channels); put32(f, rate); put32(f, rate * align); put16(f, align); put16(f, bits);
	fwrite("data", 1, 4, f); put32(f, data);
	for (unsigned i = 0; i < frames; i++) for (unsigned ch = 0; ch < channels; ch++) {
		int value = (i % 100 < 50 ? 1 : -1) * (ch ? 20000 : 30000);
		if (floating) { float v = value / 32768.0f; uint32_t bits32; memcpy(&bits32, &v, sizeof(v)); put32(f, bits32); }
		else if (bits == 8) fputc(value >= 0 ? 240 : 16, f);
		else if (bits == 16) put16(f, (unsigned)(int16_t)value);
		else if (bits == 24) { uint32_t v = (uint32_t)(value * 256); fputc(v & 255, f); fputc((v >> 8) & 255, f); fputc((v >> 16) & 255, f); }
		else { put32(f, (uint32_t)(value * 65536)); }
	}
	assert(fclose(f) == 0);
}

static void sparse_float64(const char *name, unsigned rate, unsigned channels, unsigned frames) {
	char p[512]; path(p, sizeof(p), name); FILE *f = fopen(p, "wb"); assert(f);
	unsigned align = channels * 8, data = frames * align;
	fwrite("RIFF", 1, 4, f); put32(f, 36 + data); fwrite("WAVEfmt ", 1, 8, f); put32(f, 16);
	put16(f, 3); put16(f, channels); put32(f, rate); put32(f, rate * align); put16(f, align); put16(f, 64);
	fwrite("data", 1, 4, f); put32(f, data);
	assert(ftruncate(fileno(f), 44 + (off_t)data) == 0); // zero-filled float64 is silence
	assert(fclose(f) == 0);
}

static void invalid(const char *name) {
	char p[512]; path(p, sizeof(p), name); FILE *f = fopen(p, "wb"); assert(f); fputs("not audio", f); fclose(f);
}

static int peak(const powersound_clip_t *clip) {
	int p = 0;
	for (size_t i = 0; i < clip->frames * 2; i++) { int v = clip->pcm[i]; if (v < 0) v = -v; if (v > p) p = v; }
	return p;
}

static void check_clip(powersound_choice_t choice, const char *name) {
	powersound_clip_t clip = {0};
	assert(powersound_load(choice, name, &clip));
	assert(clip.pcm && clip.frames > 0 && clip.frames <= (size_t)POWERSOUND_RATE * (POWERSOUND_MAX_SECONDS + 1));
	assert(peak(&clip) <= POWERSOUND_PEAK);
	for (size_t i = 0; i < POWERSOUND_LEAD_FRAMES * 2; i++) assert(clip.pcm[i] == 0);
	for (size_t i = (clip.frames - 100) * 2; i < clip.frames * 2; i++) assert(clip.pcm[i] == 0);
	powersound_clip_free(&clip); assert(!clip.pcm && !clip.frames);
}

static void settings(void) {
	char cfg[512]; path(cfg, sizeof(cfg), "config.ini"); config_init(cfg);
	assert(!powersound_enabled());
	assert(powersound_choice(POWERSOUND_ON) == POWERSOUND_CHIME1);
	assert(powersound_choice(POWERSOUND_OFF) == POWERSOUND_CHIME2);
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_DISABLED && calls == 0);
	powersound_set_choice(POWERSOUND_ON, POWERSOUND_CHIME3);
	powersound_set_choice(POWERSOUND_OFF, POWERSOUND_NONE);
	assert(powersound_choice(POWERSOUND_ON) == POWERSOUND_CHIME3);
	assert(powersound_choice(POWERSOUND_OFF) == POWERSOUND_NONE);
	powersound_set_enabled(true);
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_OK && calls == 1 && !last_shutdown && last_frames > 0);
	assert(powersound_play(POWERSOUND_OFF, true) == POWERSOUND_DISABLED && calls == 1);
	powersound_set_choice(POWERSOUND_OFF, POWERSOUND_CHIME2);
	assert(powersound_play(POWERSOUND_OFF, true) == POWERSOUND_OK && calls == 2 && last_shutdown);
	powersound_set_enabled(false);
	assert(powersound_preview(POWERSOUND_ON) == POWERSOUND_OK && calls == 3 && !last_shutdown);
	fail_audio = true;
	assert(powersound_preview(POWERSOUND_ON) == POWERSOUND_BUSY && calls == 4);
	fail_audio = false;
	assert(powersound_preview_selection(POWERSOUND_OFF, POWERSOUND_NONE, NULL) == POWERSOUND_DISABLED);
	assert(powersound_preview_selection(POWERSOUND_OFF, POWERSOUND_CHIME1, NULL) == POWERSOUND_OK && calls == 5 && !last_shutdown);
	assert(powersound_preview_selection(POWERSOUND_OFF, POWERSOUND_CUSTOM, NULL) == POWERSOUND_INVALID && calls == 5);
	assert(!powersound_set_custom(POWERSOUND_ON, "../escape.wav"));
	assert(!powersound_set_custom(POWERSOUND_ON, "/absolute.wav"));
	assert(!powersound_set_custom(POWERSOUND_ON, "bad\nname.wav"));
	assert(!powersound_set_custom(POWERSOUND_ON, "bad\\name.wav"));
	char long_path[POWERSOUND_PATH_SIZE] = "folder/";
	for (int i = 0; i < 160; i++) strcat(long_path, "a");
	strcat(long_path, "/sound.wav");
	assert(powersound_set_custom(POWERSOUND_ON, long_path));
	assert(powersound_set_custom(POWERSOUND_OFF, "other.wav"));
	assert(config_save());
	config_init(cfg);
	char got[POWERSOUND_PATH_SIZE];
	assert(powersound_custom_path(POWERSOUND_ON, got, sizeof(got)) && !strcmp(got, long_path));
	assert(powersound_custom_path(POWERSOUND_OFF, got, sizeof(got)) && !strcmp(got, "other.wav"));
	char spaced[POWERSOUND_PATH_SIZE] = "folder/";
	memset(spaced + 7, 'a', 112); spaced[119] = ' '; spaced[120] = ' '; spaced[121] = '\0';
	strcat(spaced, "sound.wav");
	assert(powersound_set_custom(POWERSOUND_ON, spaced));
	assert(config_save()); config_init(cfg);
	assert(powersound_custom_path(POWERSOUND_ON, got, sizeof(got)) && !strcmp(got, spaced));
	assert(powersound_set_custom(POWERSOUND_ON, ""));
	assert(powersound_custom_path(POWERSOUND_ON, got, sizeof(got)) && !got[0]);
}

static void check_builtin_edges(const powersound_clip_t *clip, unsigned split_ms) {
	assert(clip->frames > POWERSOUND_LEAD_FRAMES);
	for (size_t i = 0; i < POWERSOUND_LEAD_FRAMES * 2; i++) assert(clip->pcm[i] == 0);
	for (size_t i = 0; i < 20; i++) assert(abs(clip->pcm[(POWERSOUND_LEAD_FRAMES + i) * 2]) <= 2);
	for (size_t i = 0; i < clip->frames; i++) assert(clip->pcm[i * 2] == clip->pcm[i * 2 + 1]);
	size_t split = POWERSOUND_LEAD_FRAMES + (size_t)split_ms * POWERSOUND_RATE / 1000;
	assert(clip->pcm[(split - 1) * 2] == 0 && clip->pcm[split * 2] == 0);
	for (size_t i = split - 3; i <= split + 3; i++) assert(abs(clip->pcm[i * 2]) <= 2);
	int before = 0, after = 0;
	for (size_t i = 1200; i <= 1500; i++) {
		int a = abs(clip->pcm[(split - i) * 2]), b = abs(clip->pcm[(split + i) * 2]);
		if (a > before) before = a;
		if (b > after) after = b;
	}
	assert(before > 100 && after > 100);
}

static void builtins(void) {
	powersound_clip_t a = {0}, b = {0}, c = {0};
	assert(powersound_load(POWERSOUND_CHIME1, NULL, &a));
	assert(powersound_load(POWERSOUND_CHIME2, NULL, &b));
	assert(powersound_load(POWERSOUND_CHIME3, NULL, &c));
	assert(a.frames == b.frames && c.frames > a.frames);
	assert(memcmp(a.pcm, b.pcm, a.frames * 4) != 0);
	assert(memcmp(a.pcm, c.pcm, a.frames * 4) != 0);
	assert(peak(&a) > 0 && peak(&a) <= POWERSOUND_PEAK);
	assert(peak(&b) > 0 && peak(&b) <= POWERSOUND_PEAK);
	assert(peak(&c) > 0 && peak(&c) <= POWERSOUND_PEAK);
	check_builtin_edges(&a, 180); check_builtin_edges(&b, 180); check_builtin_edges(&c, 220);
	powersound_clip_free(&a); powersound_clip_free(&b); powersound_clip_free(&c);
	check_clip(POWERSOUND_CHIME1, NULL);
	check_clip(POWERSOUND_CHIME2, NULL);
	check_clip(POWERSOUND_CHIME3, NULL);
}

static void custom(void) {
	mkdirs("Sounds"); mkdirs("Sounds/Power");
	wav("Sounds/Power/power_on.wav", 44100, 1, 16, 8820, false);
	wav("stereo.wav", 48000, 2, 16, 4800, false);
	wav("u8.wav", 48000, 1, 8, 4800, false);
	wav("s24.wav", 48000, 2, 24, 4800, false);
	wav("s32.wav", 48000, 1, 32, 4800, false);
	wav("float.wav", 48000, 1, 32, 4800, true);
	wav("four.wav", 48000, 2, 16, 48000 * 4, false);
	wav("four441.wav", 44100, 1, 16, 44100 * 4, false);
	sparse_float64("four192.wav", 192000, 2, 192000 * 4);
	wav("long.wav", 48000, 2, 16, 48000 * 4 + 1, false);
	invalid("broken.wav"); invalid("unsupported.ogg");
	assert(powersound_custom_valid("Sounds/Power/power_on.wav"));
	assert(powersound_custom_valid("stereo.wav"));
	assert(powersound_custom_valid("u8.wav"));
	assert(powersound_custom_valid("s24.wav"));
	assert(powersound_custom_valid("s32.wav"));
	assert(powersound_custom_valid("float.wav"));
	assert(powersound_custom_valid("four.wav"));
	assert(powersound_custom_valid("four441.wav"));
	assert(powersound_custom_valid("four192.wav"));
	assert(!powersound_custom_valid("long.wav"));
	assert(!powersound_custom_valid("broken.wav"));
	assert(!powersound_custom_valid("unsupported.ogg"));
	assert(!powersound_custom_valid("../outside.wav"));
	assert(!powersound_custom_valid("missing.wav"));
	assert(powersound_card_open("", false) < 0);
	int card = powersound_card_open("", true); assert(card >= 0); close(card);
	check_clip(POWERSOUND_CUSTOM, "stereo.wav");
	powersound_clip_t four = {0};
	assert(powersound_load(POWERSOUND_CUSTOM, "four.wav", &four));
	assert(four.frames == POWERSOUND_LEAD_FRAMES + 48000 * 4 + 4800);
	powersound_clip_free(&four);
	powersound_set_enabled(true);
	powersound_set_choice(POWERSOUND_ON, POWERSOUND_CUSTOM);
	powersound_set_custom(POWERSOUND_ON, "");
	int before = calls;
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_OK && calls == before + 1);
	assert(powersound_set_custom(POWERSOUND_ON, "stereo.wav"));
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_OK && calls == before + 2);
	assert(powersound_set_custom(POWERSOUND_ON, "four.wav"));
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_OK && calls == before + 3);
	assert(last_frames == POWERSOUND_LEAD_FRAMES + 48000 * 4 + 4800);
	powersound_set_custom(POWERSOUND_ON, "missing.wav");
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_MISSING && calls == before + 3);
	powersound_set_custom(POWERSOUND_ON, "broken.wav");
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_INVALID && calls == before + 3);
	char link[512], target[512]; path(link, sizeof(link), "link.wav"); path(target, sizeof(target), "stereo.wav");
	assert(symlink(target, link) == 0);
	assert(powersound_card_open("link.wav", false) < 0);
}

static void codecs(void) {
	assert(powersound_custom_valid("short.flac"));
	assert(powersound_custom_valid("short.mp3"));
	assert(powersound_custom_valid("near.mp3"));
	assert(powersound_custom_valid("four.flac"));
	assert(powersound_custom_valid("four.mp3"));
	check_clip(POWERSOUND_CUSTOM, "short.flac");
	check_clip(POWERSOUND_CUSTOM, "short.mp3");
	check_clip(POWERSOUND_CUSTOM, "four.flac");
	check_clip(POWERSOUND_CUSTOM, "four.mp3");
	assert(!powersound_custom_valid("over.flac"));
	assert(!powersound_custom_valid("over.mp3"));
	assert(!powersound_custom_valid("long.flac"));
	assert(!powersound_custom_valid("long.mp3"));
	// The canonical defaults accept FLAC/MP3 when the .wav is absent.
	char p[512]; path(p, sizeof(p), "Sounds/Power/power_on.wav"); assert(unlink(p) == 0);
	path(p, sizeof(p), "short.flac"); char dest[512]; path(dest, sizeof(dest), "Sounds/Power/power_on.flac");
	assert(link(p, dest) == 0);
	path(p, sizeof(p), "short.mp3"); path(dest, sizeof(dest), "Sounds/Power/power_off.mp3");
	assert(link(p, dest) == 0);
	powersound_set_choice(POWERSOUND_ON, POWERSOUND_CUSTOM); powersound_set_custom(POWERSOUND_ON, "");
	powersound_set_choice(POWERSOUND_OFF, POWERSOUND_CUSTOM); powersound_set_custom(POWERSOUND_OFF, "");
	int before = calls;
	assert(powersound_play(POWERSOUND_ON, false) == POWERSOUND_OK && calls == before + 1 && !last_shutdown);
	assert(powersound_play(POWERSOUND_OFF, true) == POWERSOUND_OK && calls == before + 2 && last_shutdown);
}

int main(int argc, char **argv) {
	assert(argc == 2 && strlen(argv[1]) < sizeof(root)); snprintf(root, sizeof(root), "%s", argv[1]);
	assert(POWERSOUND_MAX_SECONDS == 4);
	settings(); builtins(); custom(); codecs();
	puts("PASS power sounds: defaults, independent settings, click-free PCM, 4-second WAV/FLAC/MP3 and shutdown routing");
	return 0;
}
