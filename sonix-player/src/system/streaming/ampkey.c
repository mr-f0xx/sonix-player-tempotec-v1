#include "ampkey.h"

#include "ampnative.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool ampkey_fetch(const char *adam_id, const char *key_uri, ampfairplay_key_t *out, char *error,
				  size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!adam_id || !adam_id[0] || !key_uri || !key_uri[0] || !out) {
		snprintf(error, error_size, "ampkey_bad_args");
		return false;
	}
	uint8_t *spc = NULL;
	size_t spc_len = 0;
	ampfairplay_spc_materials_t materials;
	if (!ampfairplay_build_spc(key_uri, adam_id, &spc, &spc_len, &materials, error,
							   error_size)) {
		return false;
	}
	uint8_t *ckc = NULL;
	size_t ckc_len = 0;
	bool ok = ampnative_fps_license(adam_id, key_uri, spc, spc_len, &ckc, &ckc_len, error,
									error_size);
	free(spc);
	if (!ok) {
		return false;
	}
	ok = ampfairplay_unwrap_ckc(ckc, ckc_len, &materials, out, error, error_size);
	free(ckc);
	memset(&materials, 0, sizeof(materials));
	return ok;
}
