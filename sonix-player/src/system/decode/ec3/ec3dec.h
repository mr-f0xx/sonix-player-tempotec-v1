/* The port's AC-3/E-AC-3 decoder: a small front end over the vendored
 * FFmpeg decoder. It accepts whole syncframes, decodes one at a time and
 * hands back interleaved signed 16-bit PCM, which decode.c folds to its
 * own output format. */
#ifndef EC3DEC_H
#define EC3DEC_H

#include <stdint.h>

typedef struct ec3dec ec3dec_t;

/* What one syncframe header says; used to index a file without decoding. */
typedef struct {
	int sample_rate;
	int channels;
	int samples;	 /* PCM frames the syncframe produces */
	int frame_bytes; /* bytes from the sync word to the next one */
	int eac3;
} ec3_info_t;

/* Parse the syncframe at `data`. Returns 0 on success, -1 when there is no
 * valid header there. */
int ec3dec_probe(const uint8_t *data, int len, ec3_info_t *info);

/* Open a decoder. `want_eac3` only selects the reported profile; the AC-3
 * syntax is recognised from the syncframe itself. Returns NULL on failure. */
ec3dec_t *ec3dec_open(int want_eac3);

/* The output channel plan of the last decoded frame, as planar indices:
 * 0 = FL, 1 = FR, 2 = FC, 3 = LFE, 4 = BL, 5 = BR, 6 = SL, 7 = SR, 8 = BC.
 * An absent channel is -1. The caller uses this to fold a 5.1/7.1 frame down to the
 * two channels the device has. */
void ec3dec_plan(const ec3dec_t *d, int idx[9]);

/* Decode one syncframe. On a decoded frame, *out receives a pointer owned by
 * the decoder (valid until the next call or close): *channels interleaved
 * int16 samples, *samples frames. Returns the number of input bytes consumed
 * (>0), 0 when more data is needed, or -1 on a hard error. */
int ec3dec_decode(ec3dec_t *d, const uint8_t *data, int len,
		  const int16_t **out, int *channels, int *sample_rate,
		  int *samples);

/* Sample rate/channel count the decoder reports before the first frame. */
int ec3dec_sample_rate(const ec3dec_t *d);
int ec3dec_channels(const ec3dec_t *d);

void ec3dec_close(ec3dec_t *d);

#endif /* EC3DEC_H */
