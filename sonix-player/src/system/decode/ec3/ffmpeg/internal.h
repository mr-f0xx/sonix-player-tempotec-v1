/* The libavcodec-internal bits the vendored decoder references. */
#ifndef EC3_FFMPEG_INTERNAL_H
#define EC3_FFMPEG_INTERNAL_H

#include <pthread.h>

#include "avcodec.h"
#include "libavutil/macros.h"

/* The vendored decoder is driven single-threaded by ec3dec.c: the one-time
 * table initialisation is a guarded call, not a worker pool. */
#define ff_thread_once(once, fn)                              \
	do {                                                    \
		static pthread_mutex_t once_mu =            \
			PTHREAD_MUTEX_INITIALIZER;              \
		pthread_mutex_lock(&once_mu);                   \
		if (!*(once)) {                                 \
			*(once) = 1;                            \
			fn();                                   \
		}                                               \
		pthread_mutex_unlock(&once_mu);                 \
	} while (0)

#define MATCH_PER_STREAM_OPT(name, type, out) ((void)0)

#endif /* EC3_FFMPEG_INTERNAL_H */
