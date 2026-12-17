/* The version gates the vendored code reads; pinned to the 8.0 API surface. */
#ifndef EC3_FFMPEG_VERSION_H
#define EC3_FFMPEG_VERSION_H

#define LIBAVUTIL_VERSION_MAJOR 59
#define LIBAVUTIL_VERSION_MINOR 39
#define LIBAVUTIL_VERSION_MICRO 100
#define LIBAVUTIL_VERSION_INT AV_VERSION_INT(LIBAVUTIL_VERSION_MAJOR, \
                                             LIBAVUTIL_VERSION_MINOR, \
                                             LIBAVUTIL_VERSION_MICRO)
#define AV_VERSION_INT(a, b, c) ((a) << 16 | (b) << 8 | (c))
#define LIBAVCODEC_VERSION_MAJOR 62
#define LIBAVCODEC_VERSION_MINOR 11
#define LIBAVCODEC_VERSION_MICRO 100
#define LIBAVCODEC_VERSION_INT AV_VERSION_INT(LIBAVCODEC_VERSION_MAJOR, \
                                              LIBAVCODEC_VERSION_MINOR, \
                                              LIBAVCODEC_VERSION_MICRO)
#define FF_API_AV_MALLOCZ_ARRAY 0
#define FF_API_OLD_CHANNEL_LAYOUT 0
#define FF_API_INIT_PACKET 0

#endif /* EC3_FFMPEG_VERSION_H */
