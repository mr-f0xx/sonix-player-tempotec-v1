#include "ec3dec.h"

#include <stdlib.h>
#include <string.h>

#include "avcodec.h"
#include "ac3dec.h"
#include "ac3_parser_internal.h"
#include "libavutil/channel_layout.h"
#include "libavutil/mem.h"
#include "libavutil/samplefmt.h"

int ec3_ac3_init(AVCodecContext *avctx);
int ec3_ac3_flush(AVCodecContext *avctx);
int ec3_ac3_decode(AVCodecContext *avctx, AVFrame *frame, int *got_frame,
		   const uint8_t *buf, int size);
int ec3_ac3_end(AVCodecContext *avctx);
void ec3_frame_unref(AVFrame *frame);

struct ec3dec {
	AVCodecContext avctx;
	AVFrame frame;
	int16_t *pcm;
	int pcm_cap; // capacity in int16_t samples
	int pcm_frames;
	int channels;
};

static void drop_frame(ec3dec_t *d)
{
	ec3_frame_unref(&d->frame);
	d->pcm_frames = 0;
}

int ec3dec_probe(const uint8_t *data, int len, ec3_info_t *info)
{
	AC3HeaderInfo *hdr = NULL;
	if (!data || len < 8 || !info)
		return -1;
	if (avpriv_ac3_parse_header(&hdr, data, (size_t)len) < 0 || !hdr) {
		av_free(hdr);
		return -1;
	}
	info->sample_rate = hdr->sample_rate;
	info->channels = hdr->channels;
	info->samples = hdr->num_blocks * AC3_BLOCK_SIZE;
	info->frame_bytes = hdr->frame_size;
	info->eac3 = hdr->bitstream_id > 10;
	av_free(hdr);
	return info->sample_rate > 0 && info->channels > 0 &&
		       info->samples > 0 && info->frame_bytes > 0
		   ? 0
		   : -1;
}

ec3dec_t *ec3dec_open(int want_eac3)
{
	ec3dec_t *d = calloc(1, sizeof(*d));
	if (!d)
		return NULL;
	d->avctx.codec_type = AVMEDIA_TYPE_AUDIO;
	d->avctx.codec_id = want_eac3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AC3;
	d->avctx.priv_data = calloc(1, sizeof(AC3DecodeContext));
	if (!d->avctx.priv_data) {
		free(d);
		return NULL;
	}
	/* The decoder may keep its input channels or downmix to stereo; a
	 * native caller starts with the stereo default. */
	av_channel_layout_from_mask(&d->avctx.ch_layout, 3);
	AC3DecodeContext *s = d->avctx.priv_data;
	av_channel_layout_from_mask(&s->downmix_layout, 3);
	if (ec3_ac3_init(&d->avctx) < 0) {
		free(d->avctx.priv_data);
		free(d);
		return NULL;
	}
	d->frame.extended_data = d->frame.data;
	d->channels = d->avctx.ch_layout.nb_channels;
	return d;
}

int ec3dec_decode(ec3dec_t *d, const uint8_t *data, int len,
		  const int16_t **out, int *channels, int *sample_rate,
		  int *samples)
{
	if (!d || !data || len <= 0)
		return 0;
	drop_frame(d);
	int got = 0;
	int used = ec3_ac3_decode(&d->avctx, &d->frame, &got, data, len);
	if (used < 0)
		return -1;
	if (!got)
		return used > 0 ? used : 0;
	int ch = d->avctx.ch_layout.nb_channels;
	int n = d->frame.nb_samples;
	if (ch <= 0 || ch > 8 || n <= 0 || !d->frame.data[0]) {
		drop_frame(d);
		return -1;
	}
	int need = ch * n;
	if (need > d->pcm_cap) {
		int16_t *grown = realloc(d->pcm, (size_t)need * sizeof(int16_t));
		if (!grown) {
			drop_frame(d);
			return -1;
		}
		d->pcm = grown;
		d->pcm_cap = need;
	}
	int16_t *pcm = d->pcm;
	if (ch == 2) {
		const int16_t *p0 = (const int16_t *)d->frame.data[0];
		const int16_t *p1 = (const int16_t *)d->frame.data[1];
		for (int i = 0; i < n; i++) {
			pcm[i * 2] = p0[i];
			pcm[i * 2 + 1] = p1[i];
		}
	} else {
		for (int i = 0; i < n; i++)
			for (int c = 0; c < ch; c++)
				pcm[i * ch + c] = ((const int16_t *)d->frame.data[c])[i];
	}
	d->pcm_frames = n;
	d->channels = ch;
	*out = pcm;
	*channels = ch;
	*sample_rate = d->avctx.sample_rate;
	*samples = n;
	return used;
}

void ec3dec_plan(const ec3dec_t *d, int idx[9])
{
	static const enum AVChannel order[9] = {
		AV_CHAN_FRONT_LEFT, AV_CHAN_FRONT_RIGHT, AV_CHAN_FRONT_CENTER,
		AV_CHAN_LOW_FREQUENCY, AV_CHAN_BACK_LEFT, AV_CHAN_BACK_RIGHT,
		AV_CHAN_SIDE_LEFT, AV_CHAN_SIDE_RIGHT, AV_CHAN_BACK_CENTER,
	};
	for (int i = 0; i < 9; i++)
		idx[i] = d ? av_channel_layout_index_from_channel(&d->avctx.ch_layout, order[i]) : -1;
}

int ec3dec_sample_rate(const ec3dec_t *d)
{
	return d ? d->avctx.sample_rate : 0;
}

int ec3dec_channels(const ec3dec_t *d)
{
	return d ? d->channels : 0;
}

void ec3dec_close(ec3dec_t *d)
{
	if (!d)
		return;
	drop_frame(d);
	ec3_ac3_end(&d->avctx);
	av_channel_layout_uninit(&d->avctx.ch_layout);
	free(d->avctx.priv_data);
	free(d->pcm);
	free(d);
}
