/* The decode-layer shim: the one function the vendored decoder calls to
 * obtain its output frame, implemented over the player's allocation. */
#ifndef EC3_FFMPEG_DECODE_H
#define EC3_FFMPEG_DECODE_H

#include "avcodec.h"

/* Allocates frame->data[] for the decoder's planar float output: nb_samples
 * frames across avctx->ch_layout channels in the planar sample format. The
 * caller (ec3dec.c) frees the buffers after copying the PCM out. */
int ff_get_buffer(AVCodecContext *avctx, AVFrame *frame, int flags);

/* Side-data publication is a no-op in this port: the player reads the
 * downmix and matrix hints from the decoder state directly. */
struct AVDownmixInfo;
struct AVDownmixInfo *av_downmix_info_update_side_data(AVFrame *frame);
int ff_side_data_update_matrix_encoding(AVFrame *frame, int matrix_encoding);

#endif /* EC3_FFMPEG_DECODE_H */
