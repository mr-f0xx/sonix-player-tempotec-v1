// SPDX-License-Identifier: GPL-3.0-only
// Pulse Lines adapted from Joseph Malam's Sonix Visualiser
// (sonix-visualiser, 718c1ebb6cc6ca7d1509c8cc15debc9c729af23d "Refine album
// browsing and add Pulse lines visualiser").
// Modified 2026-12-05: screensaver lifecycle, shared PCM analysis (the
// fork's 16-band FFT read as Goertzel bands in visualizer.c) and V1 draw
// budget, following screensaver_filaments.c.
// Modified 2026-12-05 (smoother pass): alpha-blended coverage edges instead
// of additive streaks at ridge overlaps, an ambient background gradient that
// breathes with the bass, a 1-2-1 smoothing pass over each ridge spine, and
// less high-frequency ripple.
// Modified 2026-12-05 (low-backlight pass): the ink is constant full white,
// decoupled from band energy -- energy shapes only the geometry -- and the
// AA coverage is biased quadratically toward the ink so the 1-px fringes
// read as part of the line instead of a dim halo.
#include "screensaver_pulse.h"
#include "lvgl/src/misc/cache/instance/lv_image_cache.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/audio/visualizer.h"

#define TICK_MS 50
#define MOTION_STEP_MS 33.0f
// At most 240x320: the V1's own panel at one pixel to one, and the cap that
// keeps a bigger panel's stack affordable. The filled traces are cheap to
// draw, unlike the filaments' glows, so Pulse Lines spends its budget on
// width -- the ridges read by their horizontal shape.
#define MAX_WIDTH 240
#define MAX_HEIGHT 320
#define RIDGE_COUNT 42
#define RIDGE_MAX_PEAKS 4
#define SUBPIXEL_BITS 8
#define SUBPIXEL (1 << SUBPIXEL_BITS)
#define SINE_SIZE 256
#define TWO_PI 6.28318530718f
// rgb565(31, 63, 31): full white. See draw_pulse_lines().
#define RIDGE_INK rgb565(31, 63, 31)

static lv_obj_t *image;
static lv_image_dsc_t picture;
static uint16_t *pixels;
static int width, height, view_w, view_h;
static uint32_t frame_at;
static float sine_table[SINE_SIZE];
static float drift, twist, shape_phase;
static float bass, mid, treble;
static float target_bass, target_mid, target_treble;
static float pulse_target[VISUALIZER_PULSE_BANDS], pulse_level[VISUALIZER_PULSE_BANDS];
static uint32_t random_state;

typedef struct {
	float position, width, height, skew, phase;
} ridge_peak_t;

typedef struct {
	unsigned count;
	float phase;
	ridge_peak_t peaks[RIDGE_MAX_PEAKS];
} pulse_ridge_t;

static pulse_ridge_t pulse_ridges[RIDGE_COUNT];

// A table keeps trigonometry out of the inner drawing loop on the V1. Angles
// are measured in turns so a quarter turn also gives cosine.
static float wave(float turns) {
	float index = turns * SINE_SIZE;
	int base = (int)index;
	if (index < base) {
		base--;
	}
	unsigned slot = (unsigned)base & (SINE_SIZE - 1);
	float fraction = index - base;
	return sine_table[slot] + (sine_table[(slot + 1) & (SINE_SIZE - 1)] - sine_table[slot]) * fraction;
}

static float random_unit_from(uint32_t *state) {
	uint32_t sample = *state;
	sample ^= sample << 13;
	sample ^= sample >> 17;
	sample ^= sample << 5;
	*state = sample;
	return (sample >> 8) * (1.0f / 16777216.0f);
}

static float random_unit(void) {
	return random_unit_from(&random_state);
}

static float follow(float current, float target, float elapsed, float rise, float fall) {
	float smoothing = elapsed / (elapsed + (target > current ? rise : fall));
	return current + (target - current) * smoothing;
}

static void read_levels(void) {
	// The sixteen pulse bands, plus the broad motion bands the ridge sway
	// drifts on -- the same two reads the other styles make of the shared
	// window, so one PCM capture feeds every style.
	uint8_t bands[VISUALIZER_PULSE_BANDS];
	visualizer_pulse_levels(bands);
	for (int b = 0; b < VISUALIZER_PULSE_BANDS; b++) pulse_target[b] = bands[b] / 255.0f;
	float levels[3];
	visualizer_motion_levels(levels);
	target_bass = levels[0];
	target_mid = levels[1];
	target_treble = levels[2];
}

static void advance_motion(float elapsed) {
	// Ease toward the latest levels on every drawing tick so a new batch
	// doesn't suddenly bend or stretch the whole picture. The per-band
	// fall slows toward the top of the stack, as in the fork: bass lanes
	// settle quickly, treble lanes linger.
	for (int b = 0; b < VISUALIZER_PULSE_BANDS; b++)
		pulse_level[b] = follow(pulse_level[b], pulse_target[b], elapsed, 22, 115 + b * 3);
	bass = follow(bass, target_bass, elapsed, 75, 155);
	mid = follow(mid, target_mid, elapsed, 115, 190);
	treble = follow(treble, target_treble, elapsed, 90, 160);

	float step = elapsed / MOTION_STEP_MS;
	drift += (.0012f + .0011f * bass) * step;
	twist += (.0019f + .0014f * treble) * step;
	shape_phase += (.0032f + .0013f * mid) * step;
	if (drift >= 1) drift -= 1;
	if (twist >= 1) twist -= 1;
	if (shape_phase >= 1) shape_phase -= 1;
}

static unsigned rgb565(unsigned r, unsigned g, unsigned b) {
	return (r << 11) | (g << 5) | b;
}

// Coverage-weighted alpha blend: dst = ink*c + dst*(1-c), per channel, c in
// 0..SUBPIXEL. The edges of a trace are painted with the fraction of the
// pixel they cover, so a ridge drawn over another ridge reads as lying on
// top of it instead of streaking light into it.
static void alpha_blend(uint16_t *dst, uint16_t ink, unsigned coverage) {
	if (coverage >= SUBPIXEL) {
		*dst = ink;
		return;
	}
	// Bias the edge fraction toward the ink (c += c*(S-c)/S), so an edge
	// pixel at low backlight is mostly line, not a dim fringe.
	coverage += coverage * (SUBPIXEL - coverage) / SUBPIXEL;
	unsigned old = *dst;
	unsigned inv = SUBPIXEL - coverage;
	unsigned dr = (old >> 11) & 31, dg = (old >> 5) & 63, db = old & 31;
	unsigned ir = (ink >> 11) & 31, ig = (ink >> 5) & 63, ib = ink & 31;
	unsigned r = (ir * coverage + dr * inv + SUBPIXEL / 2) >> SUBPIXEL_BITS;
	unsigned g = (ig * coverage + dg * inv + SUBPIXEL / 2) >> SUBPIXEL_BITS;
	unsigned b = (ib * coverage + db * inv + SUBPIXEL / 2) >> SUBPIXEL_BITS;
	*dst = (uint16_t)rgb565(r, g, b);
}

static void fill_background(void) {
	// A near-black green-grey that lifts toward the foot of the stack with
	// the bass: the lanes never float on pure black, and the bottom of the
	// frame glows a little on a loud passage.
	int denom = LV_MAX(1, height - 1);
	unsigned floor_green = 2 + (unsigned)(2 * bass);
	for (int y = 0; y < height; y++) {
		float t = (float)y / denom;
		unsigned g = 2 + (unsigned)((floor_green - 2) * t);
		uint16_t c = (uint16_t)rgb565(g >> 3, g, g >> 2);
		uint16_t *row = pixels + (size_t)y * width;
		for (int x = 0; x < width; x++) {
			row[x] = c;
		}
	}
}

// Each column owns the two half-segments to its neighbours. Fill between
// their midpoints and the sample so steep peaks stay connected. The horizon
// clips the stroke against traces already drawn in front of it.
static void draw_pulse_trace(const int *trace, int *horizon, uint16_t ink) {
	int left = trace[0];
	for (int x = 0; x < width; x++) {
		int sample = trace[x];
		int right = x + 1 < width ? (sample + trace[x + 1]) / 2 : sample;
		int top = LV_MIN(sample, LV_MIN(left, right));
		int bottom = LV_MAX(sample, LV_MAX(left, right));
		left = right;

		int first = top >> SUBPIXEL_BITS;
		int last = (bottom + SUBPIXEL - 1) >> SUBPIXEL_BITS;
		int stop = LV_MIN(last, horizon[x] - 1);
		for (int y = LV_MAX(0, first); y <= stop; y++) {
			unsigned coverage = SUBPIXEL;
			if (y == first) {
				coverage -= (unsigned)top & (SUBPIXEL - 1);
			}
			if (y == last && (bottom & (SUBPIXEL - 1))) {
				coverage = (unsigned)bottom & (SUBPIXEL - 1);
			}
			alpha_blend(&pixels[y * width + x], ink, coverage);
		}
		horizon[x] = LV_MIN(horizon[x], first);
	}
}

static void init_pulse_ridges(void) {
	uint32_t seed = 0x5ea47d23u;
	for (int row = 0; row < RIDGE_COUNT; row++) {
		pulse_ridge_t *ridge = &pulse_ridges[row];
		ridge->phase = random_unit_from(&seed);
		ridge->count = 2 + (unsigned)(random_unit_from(&seed) * (RIDGE_MAX_PEAKS - 1));
		unsigned main_peak = (unsigned)(random_unit_from(&seed) * ridge->count);
		float spacing = 1.64f / ridge->count;
		for (unsigned i = 0; i < ridge->count; i++) {
			ridge_peak_t *peak = &ridge->peaks[i];
			// One peak per section, with room for both close pairs and gaps.
			peak->position = -.82f + (i + .15f + .70f * random_unit_from(&seed)) * spacing;
			peak->width = .20f + .24f * random_unit_from(&seed);
			peak->height = i == main_peak ? .84f + .16f * random_unit_from(&seed)
										  : .31f + .47f * random_unit_from(&seed);
			peak->skew = .72f + .56f * random_unit_from(&seed);
			peak->phase = random_unit_from(&seed);
		}
	}
}

// Bass occupies the bottom of the stack, with narrower contours near the top.
static void draw_pulse_lines(void) {
	fill_background();

	int trace[width];
	int horizon[width];
	for (int x = 0; x < width; x++) {
		horizon[x] = height;
	}
	float inv_width = 1.0f / (width - 1);
	for (int row = RIDGE_COUNT - 1; row >= 0; row--) {
		float lane = (float)row / (RIDGE_COUNT - 1);
		float band_pos = (1 - lane) * (VISUALIZER_PULSE_BANDS - 1);
		unsigned band = (unsigned)band_pos;
		unsigned next = band < VISUALIZER_PULSE_BANDS - 1 ? band + 1 : band;
		float energy = pulse_level[band] + (pulse_level[next] - pulse_level[band]) * (band_pos - band);

		const pulse_ridge_t *ridge = &pulse_ridges[row];
		float lane_phase = ridge->phase + (row % 3 + 1) * twist;
		float center = .5f + (.025f + .023f * energy) * wave(lane_phase - 3 * drift);
		float inv_radius = 1 / (1.20f * (.18f + .045f * energy));
		float baseline = height * (.025f + lane * .96f);
		float lift = .80f * fminf(height * (.035f + .126f * energy), baseline * .88f);
		float ripple_rate = 11 + 9 * ridge->phase;
		float detail_rate = 4.6f + 2.6f * (1 - lane) + 3.5f * ridge->phase;
		// Uniform white, whatever the lanes are doing: energy shapes the
		// geometry only. At very low backlight the stack stays one brightness
		// end to end instead of the treble lanes sinking into the black.
		uint16_t ink = RIDGE_INK;

		float position[RIDGE_MAX_PEAKS], left_slope[RIDGE_MAX_PEAKS], right_slope[RIDGE_MAX_PEAKS];
		float amplitude[RIDGE_MAX_PEAKS];
		for (unsigned i = 0; i < ridge->count; i++) {
			const ridge_peak_t *peak = &ridge->peaks[i];
			float sway = wave(peak->phase + 2 * drift - (i % 2 + 1) * shape_phase);
			position[i] = peak->position + (.045f + .07f * energy) * sway;
			float inverse_width = 1 / (peak->width * (.84f + .16f * lane));
			left_slope[i] = inverse_width / peak->skew;
			right_slope[i] = inverse_width * peak->skew;
			amplitude[i] = peak->height * (.91f + .09f * wave(peak->phase + 2 * twist));
		}

		for (int x = 0; x < width; x++) {
			float u = x * inv_width;
			float distance = (u - center) * inv_radius;
			float edge = fminf(1, 20 * fminf(u, 1 - u));
			float y = baseline + edge * (.62f * wave(u * (2.5f + 3 * ridge->phase) + lane_phase) +
										 .30f * wave(u * ripple_rate - 2 * lane_phase) +
										 .11f * wave(u * (ripple_rate * 1.9f + 5) + ridge->phase));
			if (fabsf(distance) < 1) {
				float crest = 0;
				for (unsigned i = 0; i < ridge->count; i++) {
					float offset = distance - position[i];
					float slope = offset < 0 ? left_slope[i] : right_slope[i];
					float span = offset * slope;
					float shape = fmaxf(0, 1 - span * span);
					// Rounded tops and a smooth join where neighbouring peaks overlap.
					crest += (1 - crest) * amplitude[i] * shape * shape;
				}
				float shoulder = 1 - distance * distance;
				float taper = fminf(1, shoulder * 3);
				float fold = wave(distance * (1.25f + 1.2f * ridge->phase) + lane_phase);
				float ripple = wave(distance * detail_rate - lane_phase + shape_phase);
				float body = .16f + .08f * fold + .026f * ripple;
				y -= lift * (body * shoulder * shoulder + .83f * taper * crest);
			}
			trace[x] = (int)(y * SUBPIXEL);
		}
		// One 1-2-1 pass over the spine takes the jitter off the sub-pixel
		// edges, so the lanes glide instead of boiling in place.
		int smooth[width];
		smooth[0] = trace[0];
		for (int x = 1; x < width - 1; x++) {
			smooth[x] = (trace[x - 1] + 2 * trace[x] + trace[x + 1]) / 4;
		}
		smooth[width - 1] = trace[width - 1];
		draw_pulse_trace(smooth, horizon, ink);
	}
}

void pulse_release(void) {
	if (pixels) {
		lv_image_set_src(image, NULL);
		lv_obj_set_hidden(image, true);
		lv_image_cache_drop(&picture);
		free(pixels);
		pixels = NULL;
	}
	view_w = view_h = 0;
}

static void begin_frame(lv_obj_t *parent, int area_w, int area_h) {
	pulse_release();
	view_w = area_w;
	view_h = area_h;
	// Render at the V1's panel size and cap the work even on bigger panels.
	// LVGL stretches this one opaque image.
	int scale = LV_MAX(1, LV_MAX((area_w + MAX_WIDTH - 1) / MAX_WIDTH,
								 (area_h + MAX_HEIGHT - 1) / MAX_HEIGHT));
	width = LV_MAX(1, area_w / scale);
	height = LV_MAX(1, area_h / scale);
	pixels = calloc((size_t)width * height, sizeof(*pixels));
	if (!pixels) return;

	if (!image) {
		image = lv_image_create(parent);
		lv_obj_set_clickable(image, false);
		lv_obj_set_scrollable(image, false);
		lv_image_set_inner_align(image, LV_IMAGE_ALIGN_STRETCH);
		// The traces already have coverage AA; avoid a second filter over
		// the full upscaled framebuffer on every draw.
		lv_image_set_antialias(image, false);
		for (int i = 0; i < SINE_SIZE; i++) sine_table[i] = sinf(i * (TWO_PI / SINE_SIZE));
		random_state = (0x5ea47d23u ^ lv_tick_get()) | 1u;
		init_pulse_ridges();
	}
	picture = (lv_image_dsc_t){
		.header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_RGB565,
				   .w = width, .h = height, .stride = width * sizeof(*pixels)},
		.data_size = (uint32_t)(width * height * sizeof(*pixels)),
		.data = (const uint8_t *)pixels,
	};
	lv_image_set_src(image, &picture);
	lv_obj_set_size(image, area_w, area_h);
	lv_obj_set_hidden(image, false);

	drift = random_unit();
	twist = random_unit();
	shape_phase = random_unit();
	bass = mid = treble = target_bass = target_mid = target_treble = 0;
	memset(pulse_target, 0, sizeof(pulse_target));
	memset(pulse_level, 0, sizeof(pulse_level));
	frame_at = lv_tick_get() - TICK_MS;
}

void pulse_draw(lv_obj_t *parent, int area_w, int area_h) {
	if (view_w != area_w || view_h != area_h) begin_frame(parent, area_w, area_h);
	if (!pixels) return;
	uint32_t now = lv_tick_get();
	uint32_t elapsed = now - frame_at;
	frame_at = now;
	if (!elapsed || elapsed > 2 * TICK_MS) elapsed = TICK_MS;

	read_levels();
	advance_motion(elapsed);
	draw_pulse_lines();
	lv_obj_invalidate(image);
}
