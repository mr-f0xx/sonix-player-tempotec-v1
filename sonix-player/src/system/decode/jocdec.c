#include "jocdec.h"

#include <stdlib.h>
#include <string.h>

#ifdef SONIX_HAVE_OPENJOC

#include "openjoc.h"

// The device has glibc 2.22; Rust's std asks for getrandom@GLIBC_2.25 on
// Linux. Syscall 4353 is getrandom on MIPS o32 and has been there since
// Linux 3.17, so the old libc's missing wrapper is the only gap. Binding our
// own definition to the new symbol name resolves the reference inside the
// executable and keeps the device's glibc out of it.
#if defined(__mips__) && !defined(HOST_BUILD)
#include <unistd.h>
#include <sys/syscall.h>
#ifndef SYS_getrandom
#define SYS_getrandom 4353
#endif
long getrandom(void *buf, size_t len, unsigned int flags) {
	return syscall(SYS_getrandom, buf, len, flags);
}
#endif

#define JOC_MAX_CHANNELS 64

struct jocdec {
	openjoc_decoder *dec;
	unsigned channels;
	int rate;
	unsigned l_idx[JOC_MAX_CHANNELS];
	float l_w[JOC_MAX_CHANNELS];
	unsigned l_count;
	unsigned r_idx[JOC_MAX_CHANNELS];
	float r_w[JOC_MAX_CHANNELS];
	unsigned r_count;
	short *queue; // ring buffer of interleaved stereo frames (cap * 2 shorts)
	size_t head;  // oldest queued frame index (0 <= head < cap)
	size_t frames;
	size_t cap; // 0 or a power of two
	bool failed;
	bool drained;
	bool folded;
};

bool jocdec_available(void) { return true; }

void jocdec_init(void) {
	// The X1600 is a single-core 1 GHz MIPS32r2. OpenJOC's f64 reference
	// transforms are too slow for realtime JOC playback there; its existing
	// single-precision TDAC/QMF paths are about 4x faster and match the
	// reference to f32 precision. Enable them before the first session is
	// created (each crate caches the setting in a OnceLock), and fold the 15
	// reconstruction rows into stereo in the QMF domain so only two QMF
	// synthesis passes run per access unit.
	if (!getenv("OPENJOC_FAST_DSP")) {
		setenv("OPENJOC_FAST_DSP", "1", 1);
	}
	if (!getenv("OPENJOC_STEREO_FOLD")) {
		setenv("OPENJOC_STEREO_FOLD", "1", 1);
	}
}

bool joc_probe_au(const uint8_t *au, size_t len) {
	if (!au || len == 0) {
		return false;
	}
	openjoc_classifier *c = NULL;
	if (openjoc_classifier_create(&c) != OPENJOC_STATUS_OK || !c) {
		return false;
	}
	openjoc_classification cls = OPENJOC_CLASSIFICATION_UNKNOWN;
	openjoc_status st = openjoc_classifier_send_chunk(c, au, len, &cls);
	// The classifier emits a decision when the next AU boundary is seen; for
	// a single complete AU, finish() asks it to decide now.
	if (st == OPENJOC_STATUS_OK && cls == OPENJOC_CLASSIFICATION_UNKNOWN) {
		st = openjoc_classifier_finish(c, &cls);
	}
	openjoc_classifier_destroy(c);
	return st == OPENJOC_STATUS_OK && cls == OPENJOC_CLASSIFICATION_CONFIRMED_JOC;
}

// Maps one OpenJOC speaker label to the stereo pair. The bed keeps its Dolby
// proportions; top channels enter at -6 dB so height reaches the stereo mix
// without swamping the bed. LFE is left out, as in the ordinary downmix.
static void joc_channel_weights(const char *label, float *wl, float *wr) {
	*wl = 0.0f;
	*wr = 0.0f;
	if (!label) {
		*wl = *wr = 0.5f;
		return;
	}
	if (strcmp(label, "FL") == 0 || strcmp(label, "L") == 0) {
		*wl = 1.0f;
	} else if (strcmp(label, "FR") == 0 || strcmp(label, "R") == 0) {
		*wr = 1.0f;
	} else if (strcmp(label, "FC") == 0 || strcmp(label, "C") == 0) {
		*wl = *wr = 0.70710678f;
	} else if (strcmp(label, "LFE") == 0) {
		// excluded
	} else if (strcmp(label, "Ls") == 0 || strcmp(label, "SL") == 0 || strcmp(label, "BL") == 0 ||
			   strcmp(label, "Lb") == 0 || strcmp(label, "Lrs") == 0 || strcmp(label, "Lw") == 0) {
		*wl = 0.70710678f;
	} else if (strcmp(label, "Rs") == 0 || strcmp(label, "SR") == 0 || strcmp(label, "BR") == 0 ||
			   strcmp(label, "Rb") == 0 || strcmp(label, "Rrs") == 0 || strcmp(label, "Rw") == 0) {
		*wr = 0.70710678f;
	} else if (strcmp(label, "TFL") == 0 || strcmp(label, "TBL") == 0 || strcmp(label, "Ltf") == 0 ||
			   strcmp(label, "Ltm") == 0 || strcmp(label, "Ltr") == 0) {
		*wl = 0.5f;
	} else if (strcmp(label, "TFR") == 0 || strcmp(label, "TBR") == 0 || strcmp(label, "Rtf") == 0 ||
			   strcmp(label, "Rtm") == 0 || strcmp(label, "Rtr") == 0) {
		*wr = 0.5f;
	} else if (strcmp(label, "TFC") == 0 || strcmp(label, "TC") == 0) {
		*wl = *wr = 0.5f;
	} else if (strchr(label, 'L') || strchr(label, 'l')) {
		*wl = 0.5f;
	} else if (strchr(label, 'R') || strchr(label, 'r')) {
		*wr = 0.5f;
	} else {
		*wl = *wr = 0.5f;
	}
}

static bool jocdec_ensure(jocdec_t *d, size_t frames) {
	if (frames <= d->cap) {
		return true;
	}
	size_t want = d->cap ? d->cap * 2 : 4096;
	while (want < frames) {
		if (want > SIZE_MAX / 2) {
			return false;
		}
		want *= 2;
	}
	if (want > SIZE_MAX / (2 * sizeof(short))) {
		return false;
	}
	short *grown = malloc(want * 2 * sizeof(short));
	if (!grown) {
		return false;
	}
	if (d->frames > 0 && d->queue && d->cap > 0) {
		size_t first = d->cap - d->head;
		if (first > d->frames) {
			first = d->frames;
		}
		memcpy(grown, d->queue + d->head * 2, first * 2 * sizeof(short));
		if (first < d->frames) {
			memcpy(grown + first * 2, d->queue, (d->frames - first) * 2 * sizeof(short));
		}
	}
	free(d->queue);
	d->queue = grown;
	d->head = 0;
	d->cap = want;
	return true;
}

static inline short joc_float_to_s16(float v) {
	if (v > 1.0f) {
		v = 1.0f;
	} else if (v < -1.0f) {
		v = -1.0f;
	}
	int s = (int)(v * 32768.0f + (v >= 0.0f ? 0.5f : -0.5f));
	if (s > 32767) {
		s = 32767;
	} else if (s < -32768) {
		s = -32768;
	}
	return (short)s;
}

jocdec_t *jocdec_open(void) {
	jocdec_init();
	openjoc_decoder_config cfg;
	if (openjoc_decoder_config_init_v1_7(&cfg) != OPENJOC_STATUS_OK) {
		return NULL;
	}
	// A virtual 5.1.4 speaker field captures the height objects too; the
	// device only has two speakers, so the result is folded down below.
	cfg.render_mode = OPENJOC_RENDER_SPEAKER;
	cfg.speaker_layout = "5.1.4";
	cfg.downmix = OPENJOC_DOWNMIX_AUTO;
	cfg.validation_profile = OPENJOC_VALIDATION_AUTO;
	// E-AC-3 dialnorm is a broadcast calibration gain; on a portable player it
	// can attenuate music by tens of dB. Use the unity (analog) branch so the
	// stereo fold stays at a normal listening level and avoids the f64
	// calibration pass over the base planes.
	cfg.dialnorm_mode = OPENJOC_DIALNORM_ANALOG;

	openjoc_decoder *sd = NULL;
	if (openjoc_decoder_create(&cfg, &sd) != OPENJOC_STATUS_OK || !sd) {
		return NULL;
	}
	openjoc_output_info info;
	if (openjoc_output_info_init(&info) != OPENJOC_STATUS_OK ||
		openjoc_decoder_get_output_info(sd, &info) != OPENJOC_STATUS_OK ||
		info.channel_count == 0 || info.channel_count > JOC_MAX_CHANNELS) {
		openjoc_decoder_destroy(sd);
		return NULL;
	}
	jocdec_t *d = calloc(1, sizeof(*d));
	if (!d) {
		openjoc_decoder_destroy(sd);
		return NULL;
	}
	d->dec = sd;
	d->channels = info.channel_count;
	d->rate = (int)info.sample_rate;
	d->folded = info.channel_count == 2;
	for (unsigned c = 0; c < d->channels; c++) {
		float wl = 0.0f, wr = 0.0f;
		joc_channel_weights(openjoc_decoder_get_channel_label(sd, c), &wl, &wr);
		// Pre-scale by 0.5 headroom for the non-folded multi-channel sum and
		// keep only non-zero contributions so silent channels (e.g. LFE) and
		// opposite-side channels are skipped per sample.
		if (wl != 0.0f) {
			d->l_idx[d->l_count] = c;
			d->l_w[d->l_count] = wl * 0.5f;
			d->l_count++;
		}
		if (wr != 0.0f) {
			d->r_idx[d->r_count] = c;
			d->r_w[d->r_count] = wr * 0.5f;
			d->r_count++;
		}
	}
	(void)jocdec_ensure(d, 4096);
	return d;
}

void jocdec_close(jocdec_t *d) {
	if (!d) {
		return;
	}
	if (d->dec) {
		openjoc_decoder_destroy(d->dec);
	}
	free(d->queue);
	free(d);
}

// Moves every frame OpenJOC currently has into the stereo ring buffer.
static void jocdec_pump(jocdec_t *d) {
	openjoc_pcm_frame frame;
	if (openjoc_pcm_frame_init(&frame) != OPENJOC_STATUS_OK) {
		d->failed = true;
		return;
	}
	openjoc_status st;
	while ((st = openjoc_decoder_receive_frame(d->dec, &frame)) ==
		   OPENJOC_STATUS_FRAME_AVAILABLE) {
		if (frame.sample_count == 0 || frame.channel_count == 0 || !frame.data) {
			continue;
		}
		if (d->rate <= 0 && frame.sample_rate > 0) {
			d->rate = (int)frame.sample_rate;
		}
		if (!jocdec_ensure(d, d->frames + frame.sample_count)) {
			d->failed = true;
			return;
		}
		unsigned ch = frame.channel_count < JOC_MAX_CHANNELS ? frame.channel_count : JOC_MAX_CHANNELS;
		bool folded2 = d->folded && frame.channel_count == 2;
		size_t mask = d->cap - 1;
		size_t done = 0;
		while (done < frame.sample_count) {
			size_t tail = (d->head + d->frames) & mask;
			size_t chunk = d->cap - tail;
			size_t left = frame.sample_count - done;
			if (chunk > left) {
				chunk = left;
			}
			short *out = d->queue + tail * 2;
			const float *src = frame.data + done * frame.channel_count;
			if (folded2) {
				// OpenJOC already folded the field to stereo with the
				// headroom applied.
				for (size_t i = 0; i < chunk; i++) {
					out[i * 2] = joc_float_to_s16(src[i * 2]);
					out[i * 2 + 1] = joc_float_to_s16(src[i * 2 + 1]);
				}
			} else {
				unsigned lc = d->l_count;
				unsigned rc = d->r_count;
				for (size_t i = 0; i < chunk; i++) {
					const float *p = src + i * frame.channel_count;
					float l = 0.0f, r = 0.0f;
					for (unsigned k = 0; k < lc; k++) {
						unsigned idx = d->l_idx[k];
						if (idx < ch) {
							l += p[idx] * d->l_w[k];
						}
					}
					for (unsigned k = 0; k < rc; k++) {
						unsigned idx = d->r_idx[k];
						if (idx < ch) {
							r += p[idx] * d->r_w[k];
						}
					}
					out[i * 2] = joc_float_to_s16(l);
					out[i * 2 + 1] = joc_float_to_s16(r);
				}
			}
			d->frames += chunk;
			done += chunk;
		}
	}
	if (st != OPENJOC_STATUS_NEED_MORE_INPUT && st != OPENJOC_STATUS_END_OF_STREAM &&
		st != OPENJOC_STATUS_OK) {
		d->failed = true;
	}
}

bool jocdec_send(jocdec_t *d, const uint8_t *data, size_t len) {
	if (!d || d->failed || !data || len == 0) {
		return false;
	}
	openjoc_status st = openjoc_decoder_send_packet(d->dec, data, len, OPENJOC_NO_PTS, 0);
	if (st != OPENJOC_STATUS_OK && st != OPENJOC_STATUS_FRAME_AVAILABLE &&
		st != OPENJOC_STATUS_NEED_MORE_INPUT) {
		d->failed = true;
		return false;
	}
	jocdec_pump(d);
	return !d->failed;
}

void jocdec_drain(jocdec_t *d) {
	if (!d || d->failed || d->drained) {
		return;
	}
	d->drained = true;
	openjoc_status st = openjoc_decoder_drain(d->dec);
	if (st != OPENJOC_STATUS_OK && st != OPENJOC_STATUS_FRAME_AVAILABLE &&
		st != OPENJOC_STATUS_END_OF_STREAM && st != OPENJOC_STATUS_NEED_MORE_INPUT) {
		d->failed = true;
		return;
	}
	jocdec_pump(d);
}

int jocdec_read(jocdec_t *d, short *out, int max_frames) {
	if (!d || !out || max_frames <= 0 || d->frames == 0) {
		return 0;
	}
	size_t take = (size_t)max_frames < d->frames ? (size_t)max_frames : d->frames;
	size_t first = d->cap - d->head;
	if (first > take) {
		first = take;
	}
	memcpy(out, d->queue + d->head * 2, first * 2 * sizeof(short));
	if (first < take) {
		memcpy(out + first * 2, d->queue, (take - first) * 2 * sizeof(short));
	}
	d->head = (d->head + take) & (d->cap - 1);
	d->frames -= take;
	if (d->frames == 0) {
		d->head = 0;
	}
	return (int)take;
}

int jocdec_sample_rate(const jocdec_t *d) { return d ? d->rate : 0; }

#else // !SONIX_HAVE_OPENJOC

bool jocdec_available(void) { return false; }
void jocdec_init(void) {}
bool joc_probe_au(const uint8_t *au, size_t len) {
	(void)au;
	(void)len;
	return false;
}
jocdec_t *jocdec_open(void) { return NULL; }
void jocdec_close(jocdec_t *d) { (void)d; }
bool jocdec_send(jocdec_t *d, const uint8_t *data, size_t len) {
	(void)d;
	(void)data;
	(void)len;
	return false;
}
void jocdec_drain(jocdec_t *d) { (void)d; }
int jocdec_read(jocdec_t *d, short *out, int max_frames) {
	(void)d;
	(void)out;
	(void)max_frames;
	return 0;
}
int jocdec_sample_rate(const jocdec_t *d) {
	(void)d;
	return 0;
}

#endif // SONIX_HAVE_OPENJOC
