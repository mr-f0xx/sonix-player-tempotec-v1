/* The compat implementations: the libavutil/libavcodec entry points the
 * vendored decoder calls, over the player's own allocations. Everything here
 * is single-threaded by construction (ec3dec.c drives the decoder). */
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "avcodec.h"
#include "decode.h"
#include "libavutil/avassert.h"
#include "libavutil/bprint.h"
#include "libavutil/channel_layout.h"
#include "libavutil/common.h"
#include "libavutil/downmix_info.h"
#include "libavutil/error.h"
#include "libavutil/mathematics.h"
#include "libavutil/log.h"
#include "libavutil/macros.h"
#include "libavutil/mem.h"
#include "libavutil/samplefmt.h"

/* ---- libavutil/log: the decoder's voice, off by default ------------------ */

static int ec3_log_level = 0; /* 0 = quiet; 1+ mirrors AV_LOG_* to stderr */

void ec3_set_log_level(int level) { ec3_log_level = level; }

static const char *const log_names[] = {"quiet", "panic", "fatal", "error",
										"warning", "info", "verbose", "debug", "trace"};

void av_log(void *avcl, int level, const char *fmt, ...)
{
	(void)avcl;
	if (level > ec3_log_level) {
		return;
	}
	const char *tag = level >= 0 && level < (int)(sizeof(log_names) / sizeof(log_names[0]))
						  ? log_names[level]
						  : "?";
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "ec3[%s]: ", tag);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

void av_log_set_callback(void (*cb)(void *, int, const char *, va_list)) { (void)cb; }

/* ---- libavutil/mem ------------------------------------------------------- */

void av_free(void *ptr) { free(ptr); }
void av_freep(void *arg) {
	void *val = *(void **)arg;
	*(void **)arg = NULL;
	free(val);
}
void *av_malloc(size_t size) { return size ? malloc(size) : NULL; }
void *av_mallocz(size_t size) {
	void *p = size ? calloc(1, size) : NULL;
	return p;
}
void *av_malloc_array(size_t nmemb, size_t size) {
	if (!size || nmemb > SIZE_MAX / size) {
		return NULL;
	}
	return av_malloc(nmemb * size);
}
void *av_mallocz_array(size_t nmemb, size_t size) {
	if (!size || nmemb > SIZE_MAX / size) {
		return NULL;
	}
	return av_mallocz(nmemb * size);
}
void *av_realloc_array(void *ptr, size_t nmemb, size_t size) {
	if (!size || nmemb > SIZE_MAX / size) {
		return NULL;
	}
	return realloc(ptr, nmemb * size);
}
void *av_realloc(void *ptr, size_t size) { return realloc(ptr, size ? size : 1); }
void av_memcpy_backptr(uint8_t *dst, int back, int cnt) {
	const uint8_t *src = dst - back;
	if (back == 1) {
		memset(dst, *src, cnt);
		return;
	}
	for (int i = 0; i < cnt; i++) {
		dst[i] = src[i];
	}
}

/* ---- libavutil/intmath --------------------------------------------------- */

/* libavutil's inline forms are macros when the build has a fast CLZ; the
 * compat layer still exports the plain functions for the rest. */
#undef ff_log2
#undef ff_log2_16bit
#undef av_log2
#undef av_log2_16bit

int av_log2(unsigned v) { return v ? 31 - __builtin_clz(v) : 0; }
int av_log2_16bit(unsigned v) { return av_log2(v | 0x8000) - 15; }
int64_t av_gcd(int64_t a, int64_t b) {
	if (a < 0) a = -a;
	if (b < 0) b = -b;
	while (b) { int64_t t = a % b; a = b; b = t; }
	return a;
}
int av_ctzll(long long v) { return v ? __builtin_ctzll(v) : 64; }

int av_get_bytes_per_sample(enum AVSampleFormat fmt) {
	switch (fmt) {
	case AV_SAMPLE_FMT_U8:
	case AV_SAMPLE_FMT_U8P: return 1;
	case AV_SAMPLE_FMT_S16:
	case AV_SAMPLE_FMT_S16P: return 2;
	case AV_SAMPLE_FMT_S32:
	case AV_SAMPLE_FMT_S32P:
	case AV_SAMPLE_FMT_FLT:
	case AV_SAMPLE_FMT_FLTP: return 4;
	case AV_SAMPLE_FMT_DBL:
	case AV_SAMPLE_FMT_DBLP:
	case AV_SAMPLE_FMT_S64:
	case AV_SAMPLE_FMT_S64P: return 8;
	default: return 0;
	}
}

/* ---- libavutil/cpu: the portable C paths everywhere ---------------------- */

int av_get_cpu_flags(void) { return 0; }
void av_force_cpu_flags(int flags) { (void)flags; }
void av_set_cpu_flags_mask(int mask) { (void)mask; }
int av_parse_cpu_caps(unsigned *flags, const char *s) {
	(void)s;
	*flags = 0;
	return 0;
}
size_t av_cpu_max_align(void) { return 32; }

/* ---- libavutil/thread: the one-time init --------------------------------- */

/* ff_thread_once is a macro in internal.h over pthread; nothing here. */

/* ---- the channel-layout subset ------------------------------------------- */

int av_channel_layout_from_mask(AVChannelLayout *layout, uint64_t mask) {
	layout->order = AV_CHANNEL_ORDER_NATIVE;
	layout->nb_channels = __builtin_popcountll(mask);
	layout->u.mask = mask;
	return 0;
}

int av_channel_layout_compare(const AVChannelLayout *a, const AVChannelLayout *b) {
	if (a->order != b->order || a->nb_channels != b->nb_channels) {
		return 1;
	}
	if (a->order == AV_CHANNEL_ORDER_NATIVE) {
		return a->u.mask != b->u.mask;
	}
	return 1;
}

int av_channel_layout_index_from_channel(const AVChannelLayout *layout,
										 enum AVChannel channel) {
	if (layout->order != AV_CHANNEL_ORDER_NATIVE || (unsigned)channel >= 64) {
		return -1;
	}
	uint64_t mask = layout->u.mask & ((1ULL << channel) - 1);
	return __builtin_popcountll(mask);
}

void av_channel_layout_uninit(AVChannelLayout *layout) {
	if (layout && layout->order == AV_CHANNEL_ORDER_CUSTOM) {
		av_freep(&layout->u.map);
	}
	if (layout) {
		memset(layout, 0, sizeof(*layout));
	}
}

/* ---- the frame buffer the decoder writes into ----------------------------- */

int av_samples_get_buffer_size(int *linesize, int nb_channels, int nb_samples,
							   enum AVSampleFormat format, int align) {
	int line_sz = nb_channels * nb_samples * av_get_bytes_per_sample(format);
	if (linesize) {
		*linesize = line_sz;
	}
	(void)align;
	return line_sz;
}

int ff_get_buffer(AVCodecContext *avctx, AVFrame *frame, int flags) {
	(void)flags;
	int bytes = av_samples_get_buffer_size(NULL, avctx->ch_layout.nb_channels,
										   frame->nb_samples, avctx->sample_fmt, 0);
	if (bytes <= 0) {
		return -1;
	}
	frame->extended_data = frame->data;
	for (int ch = 0; ch < avctx->ch_layout.nb_channels && ch < AV_NUM_DATA_POINTERS; ch++) {
		frame->data[ch] = av_mallocz(bytes / avctx->ch_layout.nb_channels + 1);
		if (!frame->data[ch]) {
			return -1;
		}
		frame->linesize[ch] = bytes / avctx->ch_layout.nb_channels;
	}
	return 0;
}

AVDownmixInfo *av_downmix_info_update_side_data(AVFrame *frame) {
	(void)frame;
	static AVDownmixInfo info;
	memset(&info, 0, sizeof(info));
	return &info;
}

int ff_side_data_update_matrix_encoding(AVFrame *frame, int matrix_encoding) {
	(void)frame;
	(void)matrix_encoding;
	return 0;
}

/* Release the planes ff_get_buffer() allocated for one frame. */
void ec3_frame_unref(AVFrame *frame)
{
	for (int ch = 0; ch < AV_NUM_DATA_POINTERS; ch++) {
		av_free(frame->data[ch]);
		frame->data[ch] = NULL;
	}
}

/* ---- libavutil/mathematics: the Bessel function kbdwin needs ------------- */

static double eval_poly(const double *coeff, int size, double x)
{
	double sum = coeff[size - 1];
	for (int i = size - 2; i >= 0; --i)
		sum = sum * x + coeff[i];
	return sum;
}

double av_bessel_i0(double x)
{
	/* Blair and Edwards, Chalk River Report AECL-4928 (1974), the same
	 * minimax rational approximations FFmpeg uses. */
	static const double p1[] = {
		-2.2335582639474375249e+15, -5.5050369673018427753e+14,
		-3.2940087627407749166e+13, -8.4925101247114157499e+11,
		-1.1912746104985237192e+10, -1.0313066708737980747e+08,
		-5.9545626019847898221e+05, -2.4125195876041896775e+03,
		-7.0935347449210549190e+00, -1.5453977791786851041e-02,
		-2.5172644670688975051e-05, -3.0517226450451067446e-08,
		-2.6843448573468483278e-11, -1.5982226675653184646e-14,
		-5.2487866627945699800e-18,
	};
	static const double q1[] = {
		-2.2335582639474375245e+15, 7.8858692566751002988e+12,
		-1.2207067397808979846e+10, 1.0377081058062166144e+07,
		-4.8527560179962773045e+03, 1.0,
	};
	static const double p2[] = {
		-2.2210262233306573296e-04, 1.3067392038106924055e-02,
		-4.4700805721174453923e-01, 5.5674518371240761397e+00,
		-2.3517945679239481621e+01, 3.1611322818701131207e+01,
		-9.6090021968656180000e+00,
	};
	static const double q2[] = {
		-5.5194330231005480228e-04, 3.2547697594819615062e-02,
		-1.1151759188741312645e+00, 1.3982595353892851542e+01,
		-6.0228002066743340583e+01, 8.5539563258012929600e+01,
		-3.1446690275135491500e+01, 1.0,
	};
	if (x == 0)
		return 1.0;
	x = fabs(x);
	if (x <= 15) {
		double y = x * x;
		return eval_poly(p1, sizeof(p1) / sizeof(p1[0]), y) /
		       eval_poly(q1, sizeof(q1) / sizeof(q1[0]), y);
	}
	double y = 1 / x - 1.0 / 15;
	double r = eval_poly(p2, sizeof(p2) / sizeof(p2[0]), y) /
		   eval_poly(q2, sizeof(q2) / sizeof(q2[0]), y);
	return exp(x) / sqrt(x) * r;
}

/* ---- libavutil/float_dsp: the scalar product in float ------------------- */
float ff_scalarproduct_float_c(const float *v1, const float *v2, int len)
{
	float p = 0.0f;
	for (int i = 0; i < len; i++)
		p += v1[i] * v2[i];
	return p;
}

/* ---- libavutil/mem: the growing buffer tx.c's allocator uses ------------ */
void *av_fast_realloc(void *ptr, unsigned int *size, size_t min_size)
{
	if (min_size <= *size)
		return ptr;
	size_t max = min_size + min_size / 16 + 32;
	void *p = realloc(ptr, max);
	if (!p)
		return NULL;
	*size = (unsigned int)max;
	return p;
}

/* ---- libavutil/bprint: only the output tx.c's debug text needs ---------- */
static void bprint_grow(AVBPrint *b, unsigned extra)
{
	b->len += extra;
	if (b->size)
		b->str[b->len < b->size ? b->len : b->size - 1] = 0;
}

static void bprint_alloc(AVBPrint *b, unsigned extra)
{
	unsigned room = b->size > b->len ? b->size - b->len : 0;
	if (room > extra)
		return;
	unsigned need = b->len + extra + 1;
	if (need <= b->size)
		return;
	unsigned size = need + need / 8 + 32;
	if (b->size_max != (unsigned)-1 && size > b->size_max)
		size = b->size_max;
	if (size <= b->size)
		return;
	char *p = b->str == b->reserved_internal_buffer ? NULL : b->str;
	char *q = realloc(p, size);
	if (!q)
		return;
	if (!p)
		memcpy(q, b->str, b->len + 1);
	b->str = q;
	b->size = size;
}

void av_bprint_init(AVBPrint *b, unsigned size_init, unsigned size_max)
{
	if (size_max == AV_BPRINT_SIZE_AUTOMATIC)
		size_max = sizeof(*b) - offsetof(AVBPrint, reserved_internal_buffer);
	b->str = b->reserved_internal_buffer;
	b->len = 0;
	b->size = size_max < b->size ? size_max : sizeof(*b);
	b->size_max = size_max;
	*b->str = 0;
	if (size_init > b->size)
		bprint_alloc(b, size_init - 1);
}

void av_bprintf(AVBPrint *b, const char *fmt, ...)
{
	va_list ap;
	while (1) {
		unsigned room = b->size > b->len ? b->size - b->len : 0;
		va_start(ap, fmt);
		int n = vsnprintf(room ? b->str + b->len : NULL, room, fmt, ap);
		va_end(ap);
		if (n <= 0)
			return;
		if ((unsigned)n < room) {
			b->len += n;
			return;
		}
		bprint_alloc(b, (unsigned)n);
		if (!b->size)
			return;
	}
}

void av_bprint_clear(AVBPrint *b)
{
	if (b->len) {
		*b->str = 0;
		b->len = 0;
	}
}

int av_bprint_finalize(AVBPrint *b, char **ret)
{
	unsigned real = b->len + 1 < b->size ? b->len + 1 : b->size;
	int rc = 0;
	if (ret) {
		if (b->str != b->reserved_internal_buffer) {
			char *p = realloc(b->str, real);
			*ret = p ? p : b->str;
			b->str = NULL;
		} else {
			*ret = malloc(real);
			if (*ret)
				memcpy(*ret, b->str, real);
			else
				rc = -12;
		}
	} else if (b->str != b->reserved_internal_buffer) {
		free(b->str);
		b->str = NULL;
	}
	b->size = real;
	b->size_max = 0;
	return rc;
}

/* ---- the libavcodec helpers the vendored tables reach ------------------- */
void *av_realloc_f(void *ptr, size_t nelem, size_t elsize)
{
	if (elsize && nelem > SIZE_MAX / elsize)
		return NULL;
	return realloc(ptr, nelem * elsize);
}

void avpriv_request_sample(void *avctx, const char *fmt, ...)
{
	(void)avctx;
	(void)fmt;
}
