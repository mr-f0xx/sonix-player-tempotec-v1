/* The component gates the vendored decoder reads; only the AC-3/E-AC-3
 * decoder is in this build. */
#ifndef EC3_FFMPEG_CONFIG_COMPONENTS_H
#define EC3_FFMPEG_CONFIG_COMPONENTS_H

#include "config.h"

#define CONFIG_AAC_DECODER 0
#define CONFIG_AC3_ENCODER 0
#define CONFIG_EAC3_ENCODER 0
#define CONFIG_AC3_FIXED_DECODER 1
#define CONFIG_DCA_DECODER 0
#define CONFIG_MLP_DECODER 0
#define CONFIG_TRUEHD_DECODER 0
#define CONFIG_HARDCODED_TABLES 0

#endif /* EC3_FFMPEG_CONFIG_COMPONENTS_H */
