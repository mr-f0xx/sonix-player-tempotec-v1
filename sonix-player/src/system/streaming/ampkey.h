#ifndef AMPKEY_H
#define AMPKEY_H

#include "ampfairplay.h"

#include <stdbool.h>
#include <stddef.h>

// One native FairPlay key acquisition: SPC v2 -> Apple FPS/WebPlayback license
// -> CKC unwrap -> sample key/IV. The caller caches per (adam, key URI).
bool ampkey_fetch(const char *adam_id, const char *key_uri, ampfairplay_key_t *out,
				  char *error, size_t error_size);

#endif // AMPKEY_H
