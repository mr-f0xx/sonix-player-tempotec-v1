/* The frame bits downmix_info.h names; the player reads the hints from the
 * decoder state, so only the type exists. */
#ifndef EC3_FFMPEG_FRAME_H
#define EC3_FFMPEG_FRAME_H

#include "avcodec.h"

typedef struct AVDownmixInfo AVDownmixInfo;

#define AV_FRAME_DATA_DOWNMIX_INFO 2

#endif /* EC3_FFMPEG_FRAME_H */
