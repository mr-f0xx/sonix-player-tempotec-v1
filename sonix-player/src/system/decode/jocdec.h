#ifndef JOCDEC_H
#define JOCDEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// E-AC-3 JOC (Dolby Atmos) decoding through OpenJOC, folded to the device's
// stereo pair. The player's own E-AC-3 decoder still handles ordinary AC-3 and
// E-AC-3; this path is used only after OpenJOC's decode-free classifier has
// positively admitted the stream as JOC. Builds without OpenJOC stub these
// out so the same decode.c serves every platform.

typedef struct jocdec jocdec_t;

// True when this binary was linked with the OpenJOC C ABI.
bool jocdec_available(void);

// Sets the OpenJOC fast-DSP environment flags if not already set. Call once
// from single-threaded startup (audio_init) so jocdec_open() never calls
// setenv() concurrently with other threads calling getenv().
void jocdec_init(void);

// Feed one complete access unit to OpenJOC's classifier. Returns true when it
// positively admits it as E-AC-3 JOC. Cheap: no render session is created.
bool joc_probe_au(const uint8_t *au, size_t len);

// Open a streaming JOC decoder rendering to a virtual 5.1.4 speaker field,
// then folded to interleaved stereo s16. NULL when unavailable or out of
// memory.
jocdec_t *jocdec_open(void);
void jocdec_close(jocdec_t *d);

// Feed compressed E-AC-3 bytes (complete or partial access units; OpenJOC
// stages the boundaries). False on a fatal decode error.
bool jocdec_send(jocdec_t *d, const uint8_t *data, size_t len);

// End of stream: release the decoder's latency tail into the PCM queue.
void jocdec_drain(jocdec_t *d);

// Pull decoded interleaved stereo s16 PCM. Returns frames copied, 0 when none
// is queued.
int jocdec_read(jocdec_t *d, short *out, int max_frames);

// The output sample rate OpenJOC settled on (48000 for the JOC profile).
int jocdec_sample_rate(const jocdec_t *d);

#endif // JOCDEC_H
