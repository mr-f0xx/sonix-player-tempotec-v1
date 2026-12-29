#ifndef POWERSOUND_H
#define POWERSOUND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define POWERSOUND_RATE 48000
#define POWERSOUND_MAX_SECONDS 4
#define POWERSOUND_LEAD_FRAMES (POWERSOUND_RATE * 120 / 1000) // silence while the DAC/output settles
#define POWERSOUND_PATH_SIZE 512
#define POWERSOUND_PEAK 2048 // -24 dBFS; the current output volume still applies

typedef enum { POWERSOUND_ON, POWERSOUND_OFF } powersound_event_t;
typedef enum { POWERSOUND_NONE, POWERSOUND_CHIME1, POWERSOUND_CHIME2, POWERSOUND_CHIME3, POWERSOUND_CUSTOM } powersound_choice_t;
typedef enum { POWERSOUND_OK, POWERSOUND_DISABLED, POWERSOUND_MISSING, POWERSOUND_INVALID, POWERSOUND_BUSY } powersound_result_t;

typedef struct {
	int16_t *pcm; // interleaved stereo S16_LE, 48 kHz, safe peak
	size_t frames;
} powersound_clip_t;

bool powersound_enabled(void);
void powersound_set_enabled(bool enabled);
powersound_choice_t powersound_choice(powersound_event_t event);
void powersound_set_choice(powersound_event_t event, powersound_choice_t choice);
const char *powersound_choice_label(powersound_choice_t choice);

// A card-relative path; empty means the default Sounds/Power/power_on.wav
// (or power_off.wav), with .flac and .mp3 also tried if no .wav exists.
bool powersound_custom_path(powersound_event_t event, char *out, size_t size);
bool powersound_set_custom(powersound_event_t event, const char *path);
const char *powersound_default_path(powersound_event_t event);
bool powersound_supported_name(const char *name);

// Opens a file or folder below the trusted card root without following links.
// The caller owns the fd. Browser and playback use exactly the same rules.
int powersound_card_open(const char *path, bool directory);
bool powersound_custom_valid(const char *path);

// The event API honours the master switch; preview is an explicit user action
// and also works with it off. Both are synchronous and bounded. Shutdown takes
// back the output; startup/preview leave any existing playback alone.
powersound_result_t powersound_play(powersound_event_t event, bool shutdown);
powersound_result_t powersound_preview(powersound_event_t event);
// The UI snapshots the choice and card-relative path before starting a worker.
// An empty path means the event's default; NULL means the saved path is invalid.
powersound_result_t powersound_preview_selection(powersound_event_t event, powersound_choice_t choice, const char *path);

// For tests and for the file picker. The caller owns a successful clip.
bool powersound_load(powersound_choice_t choice, const char *path, powersound_clip_t *out);
void powersound_clip_free(powersound_clip_t *clip);

#endif
