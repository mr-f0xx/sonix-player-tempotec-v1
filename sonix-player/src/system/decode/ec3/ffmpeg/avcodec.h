/* The slim AVCodec layer the vendored AC-3/E-AC-3 decoder touches. Only the
 * fields the decoder reads and writes exist; the player's ec3dec.c drives
 * it. See COPYING.LGPLv2.1 for the upstream license. */
#ifndef EC3_FFMPEG_AVCODEC_H
#define EC3_FFMPEG_AVCODEC_H

#include <stdint.h>
#include <stddef.h>

#include "libavutil/attributes.h"
#include "libavutil/channel_layout.h"
#include "libavutil/log.h"
#include "libavutil/samplefmt.h"
#include "defs.h"

#define AV_NUM_DATA_POINTERS 8
#define FF_DECODE_ERROR_INVALID_BITSTREAM (1 << 0)

enum AVMediaType { AVMEDIA_TYPE_UNKNOWN = -1, AVMEDIA_TYPE_AUDIO = 1 };

enum AVCodecID {
	AV_CODEC_ID_NONE = 0,
	AV_CODEC_ID_AC3 = 86017,
	AV_CODEC_ID_EAC3 = 86018,
};

#define AV_CODEC_FLAG_BITEXACT (1 << 23)

typedef struct AVOption AVOption;

typedef struct AVProfile {
	int profile;
	const char *name;
} AVProfile;

typedef struct AVCodec {
	const char *name;
	enum AVMediaType type;
	enum AVCodecID id;
	int capabilities;
	const AVClass *priv_class;
	const AVProfile *profiles;
} AVCodec;

/* The channel-order downmix hints the decoder publishes as frame side data;
 * the player reads them from the decoder state instead, so this is a stub. */
typedef struct AVFrameSideData { int type; } AVFrameSideData;

#define AV_FRAME_DATA_DOWNMIX_INFO 2
#define AV_FRAME_DATA_MATRIXENCODING 3

typedef struct AVBufferRef { int dummy; } AVBufferRef;

typedef struct AVFrame {
	uint8_t *data[AV_NUM_DATA_POINTERS];
	int linesize[AV_NUM_DATA_POINTERS];
	int format;
	int sample_rate;
	int nb_samples;
	int decode_error_flags;
	uint8_t **extended_data;
	int extended_data_unused;
	AVChannelLayout ch_layout;
	AVFrameSideData *side_data;
	int side_data_count;
} AVFrame;

typedef struct AVCodecContext {
	const AVClass *av_class;
	enum AVMediaType codec_type;
	enum AVCodecID codec_id;
	const AVCodec *codec;
	void *priv_data;
	enum AVSampleFormat sample_fmt;
	enum AVSampleFormat request_sample_fmt;
	int sample_rate;
	int bit_rate;
	int flags;
	int err_recognition;
	enum AVAudioServiceType audio_service_type;
	int profile;
	AVChannelLayout ch_layout;
	int seek_preroll;
	int initial_padding;
	int trailing_padding;
} AVCodecContext;

typedef struct AVPacket { const uint8_t *data; int size; } AVPacket;

/* The parser registration shape the vendored ac3 parser table uses. */
struct AVCodecParser;
typedef struct AVCodecParserContext {
	void *priv_data;
	const struct AVCodecParser *parser;
} AVCodecParserContext;

typedef struct AVCodecParser {
	int codec_ids[5];
	int priv_data_size;
	int (*parser_init)(AVCodecParserContext *s);
	int (*parser_parse)(AVCodecParserContext *s, AVCodecContext *avctx,
			    const uint8_t **poutbuf, int *poutbuf_size,
			    const uint8_t *buf, int buf_size);
	void (*parser_close)(AVCodecParserContext *s);
	int (*split)(AVCodecContext *avctx, const uint8_t *buf, int buf_size);
} AVCodecParser;

#define avcodec_descriptor_get(id) ((void *)0)

/* The two decoders this build ships, for the option tables the vendored
 * files define at file scope. */
extern const AVCodec ff_ac3_decoder;
extern const AVCodec ff_eac3_decoder;

#endif /* EC3_FFMPEG_AVCODEC_H */
