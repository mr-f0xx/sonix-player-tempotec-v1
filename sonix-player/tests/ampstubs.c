// Weak stand-ins for host suites that link the ampstream pipeline without a
// real account/session/network. Suites that exercise one of these paths
// override the symbol with a strong definition of their own.
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampkey.h"
#include "src/system/streaming/ampnative.h"

#include <stdio.h>
#include <string.h>

__attribute__((weak)) bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	if (out) {
		memset(out, 0, sizeof(*out));
	}
	if (error && error_size) {
		snprintf(error, error_size, "ampnative_no_session");
	}
	return false;
}

__attribute__((weak)) int ampapi_playback(const char *dev_token, const char *music_user_token,
										  const char *adam_id, char *playlist_url,
										  size_t playlist_size, char *key_server,
										  size_t key_server_size, char *error,
										  size_t error_size) {
	(void)dev_token;
	(void)music_user_token;
	(void)adam_id;
	if (playlist_url && playlist_size) {
		playlist_url[0] = '\0';
	}
	if (key_server && key_server_size) {
		key_server[0] = '\0';
	}
	if (error && error_size) {
		snprintf(error, error_size, "ampapi_no_playlist");
	}
	return -2;
}

__attribute__((weak)) int ampapi_lyrics(const char *dev_token, const char *music_user_token,
										const char *storefront, const char *song_id, char **ttml,
										char *error, size_t error_size) {
	(void)dev_token;
	(void)music_user_token;
	(void)storefront;
	(void)song_id;
	if (ttml) {
		*ttml = NULL;
	}
	if (error && error_size) {
		snprintf(error, error_size, "ampapi_lyrics_unavailable");
	}
	return -2;
}

__attribute__((weak)) bool ampkey_fetch(const char *adam_id, const char *key_uri,
										ampfairplay_key_t *out, char *error,
										size_t error_size) {
	(void)adam_id;
	(void)key_uri;
	(void)out;
	if (error && error_size) {
		snprintf(error, error_size, "ampkey_unavailable");
	}
	return false;
}
