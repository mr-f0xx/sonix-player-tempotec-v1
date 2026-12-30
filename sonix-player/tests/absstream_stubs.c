// The Audiobookshelf stream module, as the suites that link the decoder and the
// tag reader see it: they can name an Audiobookshelf queue entry, but nothing
// they play is one, so every answer is the "not mine" one. Kept apart from the
// suites that do exercise the module (test_audiobookshelf), which link the real
// audiobookshelfstream.c instead.
#include "src/system/streaming/audiobookshelfstream.h"
#include "src/system/streaming/streambridge.h"

bool absstream_owns(const char *path) {
	(void)path;
	return false;
}

streambridge_t *absstream_acquire(const char *path, int *duration, int *bitrate) {
	(void)path;
	(void)duration;
	(void)bitrate;
	return NULL;
}

void absstream_release(streambridge_t *bridge) { (void)bridge; }

bool absstream_metadata(const char *path, song_metadata_t *out) {
	(void)path;
	(void)out;
	return false;
}
