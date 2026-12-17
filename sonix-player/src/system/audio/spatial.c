#include "spatial.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/addons/addons.h"
#include "src/system/core/config.h"

// The module's settings. The audio thread reads them once per buffer; the UI
// thread writes a whole value at a time, exactly like the other filters.
static volatile int sp_enabled;
static volatile int sp_amount = SPATIAL_AMOUNT_DEFAULT;
static volatile int sp_preset = SPATIAL_PRESET_NATURAL;

// The delay network. Both channels keep what the direct path produced, so a
// reflection is never fed back into itself; the cross reads are what widen the
// image and put it outside the head.
static int32_t *ring_l;
static int32_t *ring_r;
static unsigned ring_mask;
static unsigned ring_pos;
static int prepared_rate;
static int prepared_preset = -1;
static int prepared_amount = -1;

// One-pole states: the side high-pass (bass stays mono) and the reflection
// low-pass (reflections are darker than the direct sound, as a room's are).
static int64_t side_lp;
static int64_t refl_lp_l;
static int64_t refl_lp_r;

// Per-preset geometry, filled by prepare():
static int delay_l, delay_r; // samples into the other channel's ring
static int xt_delay;		 // the headphones cancellation tap
static int hp_a;			 // Q15, the ~120 Hz side high-pass
static int refl_a;			 // Q15, the ~4 kHz reflection low-pass
static int width_q15 = 32768;
static int refl_gain_q15;
static int xt_gain_q15;

// The presets, in the order spatial.h documents. The delays are for 48 kHz and
// scaled to the actual rate; `width` is the extra side gain at full amount,
// `refl` the reflection level, `xt` the interaural cancellation.
typedef struct {
	int left_ms_10;	 // 0.1 ms units, so 70 = 7.0 ms
	int right_ms_10;
	int width;		 // percent of extra side, at amount = 100
	int refl;		 // reflection gain, percent at amount = 100
	int xt;			 // crosstalk cancellation, percent
} spatial_preset_t;

static const spatial_preset_t PRESETS[SPATIAL_PRESET_COUNT] = {
	{70, 93, 35, 20, 0},	// Natural
	{110, 137, 85, 30, 0},	// Wide
	{170, 230, 60, 38, 0},	// Live
	{50, 67, 45, 14, 30},	// Headphones
};

static int clamp_int(int v, int lo, int hi) {
	if (v < lo) {
		return lo;
	}
	if (v > hi) {
		return hi;
	}
	return v;
}

void spatial_init(void) {
	sp_enabled = addons_enabled("spatial") && (int)config_get_int("spatial", "enabled", 0) ? 1 : 0;
	sp_amount = clamp_int((int)config_get_int("spatial", "amount", SPATIAL_AMOUNT_DEFAULT),
						  SPATIAL_AMOUNT_MIN, SPATIAL_AMOUNT_MAX);
	sp_preset = clamp_int((int)config_get_int("spatial", "preset", SPATIAL_PRESET_NATURAL),
						  SPATIAL_PRESET_NATURAL, SPATIAL_PRESET_COUNT - 1);
	prepared_rate = 0;
	prepared_preset = -1;
}

void spatial_set_enabled(bool enabled) {
	sp_enabled = enabled ? 1 : 0;
	config_set_int("spatial", "enabled", sp_enabled);
	config_save();
}

bool spatial_get_enabled(void) { return sp_enabled != 0; }

void spatial_set_amount(int percent) {
	sp_amount = clamp_int(percent, SPATIAL_AMOUNT_MIN, SPATIAL_AMOUNT_MAX);
	config_set_int("spatial", "amount", sp_amount);
	config_save();
}

int spatial_get_amount(void) { return sp_amount; }

void spatial_set_preset(int preset) {
	sp_preset = clamp_int(preset, SPATIAL_PRESET_NATURAL, SPATIAL_PRESET_COUNT - 1);
	config_set_int("spatial", "preset", sp_preset);
	config_save();
}

int spatial_get_preset(void) { return sp_preset; }

void spatial_reset(void) {
	side_lp = 0;
	refl_lp_l = 0;
	refl_lp_r = 0;
	ring_pos = 0;
	if (ring_l && ring_r) {
		memset(ring_l, 0, (ring_mask + 1) * sizeof(*ring_l));
		memset(ring_r, 0, (ring_mask + 1) * sizeof(*ring_r));
	}
}

// Rebuilds the delay lengths and coefficients when the rate or the preset has
// changed. The audio thread calls this; the one malloc happens once per rate,
// never per buffer.
static void spatial_prepare(int rate) {
	int preset = sp_preset;
	int amount = sp_amount;
	if (rate == prepared_rate && preset == prepared_preset && amount == prepared_amount) {
		return;
	}
	if (rate < 8000 || rate > 384000) {
		return;
	}

	// The longest tap is Live's right reflection, 23 ms. Round the ring up to
	// a power of two so the wrap is a mask, not a division.
	size_t need = (size_t)(rate * 26 / 1000) + 8;
	unsigned size = 256;
	while (size < need) {
		size <<= 1;
	}
	if (!ring_l || ring_mask + 1 != size) {
		int32_t *l = malloc(size * sizeof(*l));
		int32_t *r = malloc(size * sizeof(*r));
		if (!l || !r) {
			free(l);
			free(r);
			return;
		}
		free(ring_l);
		free(ring_r);
		ring_l = l;
		ring_r = r;
		ring_mask = size - 1;
	}
	memset(ring_l, 0, (ring_mask + 1) * sizeof(*ring_l));
	memset(ring_r, 0, (ring_mask + 1) * sizeof(*ring_r));
	ring_pos = 0;
	side_lp = refl_lp_l = refl_lp_r = 0;

	const spatial_preset_t *p = &PRESETS[preset];
	delay_l = rate * p->left_ms_10 / 10000;
	delay_r = rate * p->right_ms_10 / 10000;
	if (delay_l < 1) {
		delay_l = 1;
	}
	if (delay_r < 1) {
		delay_r = 1;
	}
	if ((unsigned)delay_l > ring_mask) {
		delay_l = (int)ring_mask;
	}
	if ((unsigned)delay_r > ring_mask) {
		delay_r = (int)ring_mask;
	}
	xt_delay = rate * 25 / 100000; // 0.25 ms
	if (xt_delay < 1) {
		xt_delay = 1;
	}

	// 120 Hz side high-pass and 4 kHz reflection low-pass, one-pole.
	hp_a = (int)(32768.0f * (1.0f - expf(-2.0f * 3.14159265f * 120.0f / (float)rate)));
	refl_a = (int)(32768.0f * (1.0f - expf(-2.0f * 3.14159265f * 4000.0f / (float)rate)));
	if (hp_a < 1) {
		hp_a = 1;
	}
	if (hp_a > 32767) {
		hp_a = 32767;
	}
	if (refl_a < 1) {
		refl_a = 1;
	}
	if (refl_a > 32767) {
		refl_a = 32767;
	}

	width_q15 = 32768 + (32768 * p->width * amount) / 10000;
	refl_gain_q15 = (32768 * p->refl * amount) / 10000;
	xt_gain_q15 = (32768 * p->xt * amount) / 10000;

	prepared_rate = rate;
	prepared_preset = preset;
	prepared_amount = amount;
}

void spatial_process(short *frames, int frame_count, int channels, int rate) {
	if (!sp_enabled || sp_amount <= 0 || channels != 2 || frame_count <= 0 || !frames) {
		return;
	}
	spatial_prepare(rate);
	if (!ring_l || !ring_r || prepared_rate != rate) {
		return;
	}

	for (int n = 0; n < frame_count; n++) {
		int l = frames[n * 2];
		int r = frames[n * 2 + 1];

		// Mid/side. Only the part above the bass corner is widened, so the
		// low end stays where the mix put it.
		int mid = (l + r) / 2;
		int side = (l - r) / 2;
		side_lp += ((side - side_lp) * hp_a) >> 15;
		// The low band keeps its original width, so bass never wanders to one
		// side; the rest is what the widener moves outwards.
		int side_hp = side - (int)side_lp;
		int side_w = (int)side_lp + ((side_hp * width_q15) >> 15);

		int dl = mid + side_w;
		int dr = mid - side_w;

		// The reflections come from the other channel's direct path, each
		// through its own delay and low-pass.
		int pos = (int)(ring_pos & ring_mask);
		int rl = ring_r[(ring_pos - delay_r) & ring_mask];
		int rr = ring_l[(ring_pos - delay_l) & ring_mask];
		refl_lp_l += ((rl - refl_lp_l) * refl_a) >> 15;
		refl_lp_r += ((rr - refl_lp_r) * refl_a) >> 15;
		int out_l = dl + (int)((refl_lp_l * refl_gain_q15) >> 15);
		int out_r = dr + (int)((refl_lp_r * refl_gain_q15) >> 15);

		// On headphones, subtract a very short cross-delayed copy as well:
		// the far ear hears the near speaker a fraction of a millisecond late,
		// and taking that out is what moves the image out of the head.
		if (xt_gain_q15) {
			int xl = ring_r[(ring_pos - xt_delay) & ring_mask];
			int xr = ring_l[(ring_pos - xt_delay) & ring_mask];
			out_l -= (xl * xt_gain_q15) >> 15;
			out_r -= (xr * xt_gain_q15) >> 15;
		}

		ring_l[pos] = dl;
		ring_r[pos] = dr;
		ring_pos++;

		if (out_l > 32767) {
			out_l = 32767;
		} else if (out_l < -32768) {
			out_l = -32768;
		}
		if (out_r > 32767) {
			out_r = 32767;
		} else if (out_r < -32768) {
			out_r = -32768;
		}
		frames[n * 2] = (short)out_l;
		frames[n * 2 + 1] = (short)out_r;
	}
}

void spatial_process_s32(int32_t *frames, int frame_count, int channels, int rate) {
	if (!sp_enabled || sp_amount <= 0 || channels != 2 || frame_count <= 0 || !frames) {
		return;
	}
	spatial_prepare(rate);
	if (!ring_l || !ring_r || prepared_rate != rate) {
		return;
	}

	for (int n = 0; n < frame_count; n++) {
		int64_t l = frames[n * 2];
		int64_t r = frames[n * 2 + 1];

		int64_t mid = (l + r) / 2;
		int64_t side = (l - r) / 2;
		side_lp += ((side - side_lp) * hp_a) >> 15;
		int64_t side_hp = side - side_lp;
		int64_t side_w = side_lp + ((side_hp * width_q15) >> 15);

		int64_t dl = mid + side_w;
		int64_t dr = mid - side_w;

		int pos = (int)(ring_pos & ring_mask);
		int64_t rl = ring_r[(ring_pos - delay_r) & ring_mask];
		int64_t rr = ring_l[(ring_pos - delay_l) & ring_mask];
		refl_lp_l += ((rl - refl_lp_l) * refl_a) >> 15;
		refl_lp_r += ((rr - refl_lp_r) * refl_a) >> 15;
		int64_t out_l = dl + ((refl_lp_l * refl_gain_q15) >> 15);
		int64_t out_r = dr + ((refl_lp_r * refl_gain_q15) >> 15);

		if (xt_gain_q15) {
			int64_t xl = ring_r[(ring_pos - xt_delay) & ring_mask];
			int64_t xr = ring_l[(ring_pos - xt_delay) & ring_mask];
			out_l -= (xl * xt_gain_q15) >> 15;
			out_r -= (xr * xt_gain_q15) >> 15;
		}

		int32_t sl = dl > INT32_MAX ? INT32_MAX : dl < INT32_MIN ? INT32_MIN : (int32_t)dl;
		int32_t sr = dr > INT32_MAX ? INT32_MAX : dr < INT32_MIN ? INT32_MIN : (int32_t)dr;
		ring_l[pos] = sl;
		ring_r[pos] = sr;
		ring_pos++;

		if (out_l > INT32_MAX) {
			out_l = INT32_MAX;
		} else if (out_l < INT32_MIN) {
			out_l = INT32_MIN;
		}
		if (out_r > INT32_MAX) {
			out_r = INT32_MAX;
		} else if (out_r < INT32_MIN) {
			out_r = INT32_MIN;
		}
		frames[n * 2] = (int32_t)out_l;
		frames[n * 2 + 1] = (int32_t)out_r;
	}
}
