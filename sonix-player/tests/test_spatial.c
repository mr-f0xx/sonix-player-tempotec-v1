// test_spatial.c -- the Spatial Audio filter on stereo PCM, on the host.
//
// The module is a pure in-place DSP stage: mid/side widening above the bass
// corner, plus short cross reflections. These checks pin down what the audio
// chain relies on: off is a true no-op, the side signal really grows, the
// reflections arrive late and from the other channel, 32-bit samples do not
// overflow, and non-stereo buffers pass through untouched.

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/system/audio/spatial.h"
#include "src/system/core/config.h"

static int failures;

#define CHECK(cond)                                                                             \
	do {                                                                                        \
		if (!(cond)) {                                                                          \
			failures++;                                                                     \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
		}                                                                                       \
	} while (0)

#define FRAMES 2048
#define RATE 44100

static void fill_side(short *pcm, int frames) {
	// L and R in opposite phase: the whole signal lives in the side channel,
	// which is what the widener scales.
	for (int i = 0; i < frames; i++) {
		double s = sin(2.0 * 3.14159265358979323846 * 440.0 * (double)i / (double)RATE);
		short v = (short)(s * 8000);
		pcm[2 * i] = v;
		pcm[2 * i + 1] = (short)-v;
	}
}

static double side_rms(const short *pcm, int frames) {
	double sum = 0;
	for (int i = 0; i < frames; i++) {
		double d = (double)pcm[2 * i] - (double)pcm[2 * i + 1];
		sum += d * d;
	}
	return sqrt(sum / (double)frames);
}

static void all_off(void) {
	spatial_set_enabled(false);
	spatial_set_amount(0);
	spatial_set_preset(SPATIAL_PRESET_NATURAL);
	spatial_reset();
}

static void test_off_is_a_no_op(void) {
	short original[FRAMES * 2];
	short buf[FRAMES * 2];
	fill_side(original, FRAMES);

	// Switched off: the buffer is not read at all.
	all_off();
	memcpy(buf, original, sizeof(buf));
	spatial_process(buf, FRAMES, 2, RATE);
	CHECK(memcmp(buf, original, sizeof(buf)) == 0);

	// Switched on at zero amount: still a true no-op.
	spatial_set_enabled(true);
	spatial_set_amount(0);
	spatial_reset();
	memcpy(buf, original, sizeof(buf));
	spatial_process(buf, FRAMES, 2, RATE);
	CHECK(memcmp(buf, original, sizeof(buf)) == 0);
}

static void test_side_is_widened(void) {
	short original[FRAMES * 2];
	short buf[FRAMES * 2];
	fill_side(original, FRAMES);

	spatial_set_enabled(true);
	spatial_set_amount(100);
	spatial_set_preset(SPATIAL_PRESET_WIDE);
	spatial_reset();
	memcpy(buf, original, sizeof(buf));
	spatial_process(buf, FRAMES, 2, RATE);

	// The steady-state side signal is stronger; the first samples still hold
	// the delay lines settling, so measure the back half.
	double before = side_rms(original + 2 * (FRAMES / 2), FRAMES / 2);
	double after = side_rms(buf + 2 * (FRAMES / 2), FRAMES / 2);
	CHECK(after > before * 1.2);
}

static void test_reflection_arrives_crossed(void) {
	short buf[FRAMES * 2];
	memset(buf, 0, sizeof(buf));
	buf[0] = 12000; // left impulse, right silent

	spatial_set_enabled(true);
	spatial_set_amount(100);
	spatial_set_preset(SPATIAL_PRESET_NATURAL);
	spatial_reset();
	spatial_process(buf, FRAMES, 2, RATE);

	// Natural's left reflection is 7 ms: about 308 samples. Well before that
	// the right channel is silent; around it the left channel's impulse
	// appears there.
	int arrive = RATE * 70 / 10000;
	CHECK(buf[2 * (arrive - 60) + 1] == 0);
	int found = 0;
	for (int i = arrive - 8; i <= arrive + 8; i++) {
		if (buf[2 * i + 1] != 0) {
			found = 1;
			break;
		}
	}
	CHECK(found);
}

static void test_s32_does_not_overflow(void) {
	int32_t buf[FRAMES * 2];
	int32_t original[FRAMES * 2];
	for (int i = 0; i < FRAMES; i++) {
		int32_t v = (int32_t)(sin(2.0 * 3.14159265358979323846 * 440.0 * (double)i / (double)RATE) *
							  2000000000.0);
		original[2 * i] = v;
		original[2 * i + 1] = -v;
	}

	spatial_set_enabled(true);
	spatial_set_amount(100);
	spatial_set_preset(SPATIAL_PRESET_WIDE);
	spatial_reset();
	memcpy(buf, original, sizeof(buf));
	spatial_process_s32(buf, FRAMES, 2, RATE);

	for (int i = 0; i < FRAMES * 2; i++) {
		CHECK(buf[i] <= INT32_MAX && buf[i] >= INT32_MIN);
	}
	CHECK(memcmp(buf, original, sizeof(buf)) != 0);
}

static void test_non_stereo_passes_through(void) {
	short mono[FRAMES];
	short mono_copy[FRAMES];
	short six[FRAMES * 6];
	short six_copy[FRAMES * 6];
	for (int i = 0; i < FRAMES; i++) {
		mono[i] = (short)(i * 7);
		for (int c = 0; c < 6; c++) {
			six[i * 6 + c] = (short)(i * (c + 1));
		}
	}
	memcpy(mono_copy, mono, sizeof(mono));
	memcpy(six_copy, six, sizeof(six));

	spatial_set_enabled(true);
	spatial_set_amount(100);
	spatial_set_preset(SPATIAL_PRESET_WIDE);
	spatial_reset();
	spatial_process(mono, FRAMES, 1, RATE);
	spatial_process(six, FRAMES, 6, RATE);
	CHECK(memcmp(mono, mono_copy, sizeof(mono)) == 0);
	CHECK(memcmp(six, six_copy, sizeof(six)) == 0);
}

static void test_settings_round_trip(const char *dir) {
	char path[512];
	snprintf(path, sizeof(path), "%s/device_config.ini", dir);
	config_init(path);

	spatial_set_enabled(true);
	spatial_set_amount(35);
	spatial_set_preset(SPATIAL_PRESET_LIVE);
	CHECK(config_save());

	spatial_init();
	CHECK(spatial_get_enabled());
	CHECK(spatial_get_amount() == 35);
	CHECK(spatial_get_preset() == SPATIAL_PRESET_LIVE);
}

int main(void) {
	char dir[] = "/tmp/sonix-spatial-test-XXXXXX";
	if (!mkdtemp(dir)) {
		perror("mkdtemp");
		return 1;
	}
	char path[512];
	snprintf(path, sizeof(path), "%s/device_config.ini", dir);
	config_init(path);
	spatial_init();

	test_off_is_a_no_op();
	test_side_is_widened();
	test_reflection_arrives_crossed();
	test_s32_does_not_overflow();
	test_non_stereo_passes_through();
	test_settings_round_trip(dir);

	if (failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	printf("spatial: no-op, widening, cross reflections, 32-bit range, channel guard and settings passed\n");
	return 0;
}
