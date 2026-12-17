#ifndef SPATIAL_H
#define SPATIAL_H

#include <stdbool.h>
#include <stdint.h>

// Spatial Audio: a stereo widener with early reflections. The hardware has two
// speakers (or two earbuds), so there is no height or rear channel to send
// anywhere; what this module can do is take the mid/side pair apart, push the
// side signal past the speakers, and add a few short, low-passed cross
// reflections so the image sits outside the head instead of between the ears.
//
// It is a filter at the end of the chain, like Soundfield and Crossfeed, and
// works on anything the player decodes: AAC, ALAC, FLAC, MP3, and the stereo
// downmix of a multichannel E-AC-3/Atmos bed.
//
// The preset chooses where the reflections come from:
//   Natural    -- a small room, the default and the least coloured
//   Wide       -- a closer, stronger pair, pushing the image outwards
//   Live       -- longer delays, a hall behind the mix
//   Headphones -- short delays plus interaural cancellation, so the image
//                 leaves the middle of the head on earbuds

#define SPATIAL_AMOUNT_MIN 0
#define SPATIAL_AMOUNT_MAX 100
#define SPATIAL_AMOUNT_STEP 5
#define SPATIAL_AMOUNT_DEFAULT 50

#define SPATIAL_PRESET_NATURAL 0
#define SPATIAL_PRESET_WIDE 1
#define SPATIAL_PRESET_LIVE 2
#define SPATIAL_PRESET_HEADPHONES 3
#define SPATIAL_PRESET_COUNT 4

// Loads the module's settings from the config and honours the Plugins gate.
// Call once at boot, from eq_init().
void spatial_init(void);

void spatial_set_enabled(bool enabled); // saved to config
bool spatial_get_enabled(void);
void spatial_set_amount(int percent); // clamped to 0..100, saved
int spatial_get_amount(void);
void spatial_set_preset(int preset); // clamped to the four presets, saved
int spatial_get_preset(void);

// Drops the delay lines and the bass-mono state: a new track must not start
// with the last one's reflections, and a seek would otherwise cross hear them.
void spatial_reset(void);

// In-place processing of interleaved stereo frames. Anything that is not a
// stereo pair (mono, or a format the chain has not folded down) passes through
// untouched. `rate` prepares the delay lengths when it changes.
void spatial_process(short *frames, int frame_count, int channels, int rate);
void spatial_process_s32(int32_t *frames, int frame_count, int channels, int rate);

#endif // SPATIAL_H
