// Manual native-account harness for the host: reads the credentials file
// privately, drives the native Android Store sign-in/2FA, and prints only
// status lines (never the credentials or tokens). Used by the real-account
// end-to-end checks in hostplay.mk; not a CI test.
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampkey.h"
#include "src/system/streaming/ampstore.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/anisette.h"
#include "src/system/core/config.h"
#include "src/system/device/system.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool read_creds(char *id, size_t id_size, char *pw, size_t pw_size) {
	const char *path = getenv("AMP_SECRET_FILE");
	if (!path || !*path) {
		path = "/home/ubuntu/verysecretapplemusic";
	}
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	char line[512];
	bool have_id = false, have_pw = false;
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (strncmp(line, "AppleID=", 8) == 0) {
			snprintf(id, id_size, "%s", line + 8);
			have_id = id[0] != '\0';
		} else if (strncmp(line, "PW=", 3) == 0) {
			snprintf(pw, pw_size, "%s", line + 3);
			have_pw = pw[0] != '\0';
		}
	}
	fclose(f);
	return have_id && have_pw;
}

int main(int argc, char **argv) {
	setvbuf(stdout, NULL, _IONBF, 0);
	char id[128] = "", pw[128] = "";
	if (!read_creds(id, sizeof(id), pw, sizeof(pw))) {
		fprintf(stderr, "credentials file missing or incomplete\n");
		return 1;
	}
	const char *root = getenv("AMP_HOST_ROOT");
	if (!root || !*root) {
		root = storage_sd_root();
	}
	char ini[256];
	snprintf(ini, sizeof(ini), "%s/amp-login-host.ini", root);
	(void)config_init(ini);
	ampnative_set_root(root);
	anisette_set_root(root);
	anisette_set_server(config_get("applemusic", "anisette_url", ""));

	const char *mode = argc > 1 ? argv[1] : "signin";
	char error[192] = "";
	if (strcmp(mode, "signin") == 0) {
		ampnative_result_t r = ampnative_signin(id, pw, error, sizeof(error));
		memset(pw, 0, sizeof(pw));
		if (r == AMPNATIVE_OK) {
			printf("signin: OK (signed in=%d)\n", ampnative_signed_in() ? 1 : 0);
			return 0;
		}
		if (r == AMPNATIVE_2FA) {
			printf("signin: NEED_2FA %s\n", error);
			return 2;
		}
		printf("signin: FAILED %s\n", error);
		return 1;
	}
	if (strcmp(mode, "2fa") == 0 && argc > 2) {
		ampnative_result_t r = ampnative_2fa(id, pw, argv[2], error, sizeof(error));
		memset(pw, 0, sizeof(pw));
		if (r == AMPNATIVE_OK) {
			printf("2fa: OK (signed in=%d)\n", ampnative_signed_in() ? 1 : 0);
			return 0;
		}
		printf("2fa: FAILED r=%d %s\n", (int)r, error);
		return 1;
	}
	if (strcmp(mode, "amd") == 0) {
		char amd[256] = "", amdm[256] = "", e[128] = "";
		if (!ampstore_amd_headers(amd, sizeof(amd), amdm, sizeof(amdm), e, sizeof(e))) {
			fprintf(stderr, "amd failed: %s\n", e);
			return 1;
		}
		printf("amd=%s\namdm=%s\n", amd, amdm);
		return 0;
	}
	if (strcmp(mode, "fps") == 0 && argc > 3) {
		ampfairplay_key_t key;
		bool ok = ampkey_fetch(argv[2], argv[3], &key, error, sizeof(error));
		printf("fps: ok=%d uri=%s error=%.120s\n", ok ? 1 : 0, argv[3], error);
		return ok ? 0 : 1;
	}
	if (strcmp(mode, "check") == 0) {
		ampnative_me_t me;
		bool ok = ampnative_me(&me, error, sizeof(error));
		printf("check: me=%d authenticated=%d dev_len=%zu mus_len=%zu error=%.120s\n", ok ? 1 : 0,
			   me.authenticated ? 1 : 0, strlen(me.dev_token), strlen(me.music_user_token), error);
		memset(&me, 0, sizeof(me));
		return ok ? 0 : 1;
	}
	if (strcmp(mode, "logout") == 0) {
		ampnative_logout();
		printf("logout: done\n");
		return 0;
	}
	if (strcmp(mode, "home") == 0 || strcmp(mode, "new") == 0 ||
		strcmp(mode, "radio") == 0) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			printf("%s: me failed %.120s\n", mode, error);
			return 1;
		}
		ampapi_shelf_t shelves[6];
		memset(shelves, 0, sizeof(shelves));
		int n = strcmp(mode, "home") == 0
					? ampapi_home(me.dev_token, me.music_user_token, shelves, 6, 8, error,
								  sizeof(error))
				: strcmp(mode, "new") == 0
					? ampapi_new_releases(me.dev_token, me.music_user_token, NULL, shelves, 6, 8,
										  error, sizeof(error))
					: ampapi_radio(me.dev_token, me.music_user_token, shelves, 6, 8, error,
								   sizeof(error));
		printf("%s: n=%d error=%.120s\n", mode, n, error);
		for (int i = 0; i < n && i < 6; i++) {
			printf("  shelf[%d] '%s' kind=%s count=%d\n", i, shelves[i].title, shelves[i].kind,
				   shelves[i].count);
			for (int j = 0; j < shelves[i].count && j < 2; j++) {
				ampapi_card_t *c = &shelves[i].items[j];
				printf("    %s id=%s play=%s title=%.60s\n", c->type, c->id, c->play_id,
					   c->title);
			}
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	if (strcmp(mode, "search") == 0 && argc > 3) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t songs[5];
		memset(songs, 0, sizeof(songs));
		int n = ampapi_search_kind(me.dev_token, me.music_user_token, NULL, argv[2], argv[3],
								   songs, 5, error, sizeof(error));
		printf("search: n=%d error=%.120s\n", n, error);
		if (n > 0) {
			printf("  first id=%s play_id=%s title=%.60s\n", songs[0].id, songs[0].play_id,
				   songs[0].title);
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	if (strcmp(mode, "library") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t songs[5];
		memset(songs, 0, sizeof(songs));
		int n = ampapi_library_kind(me.dev_token, me.music_user_token, argv[2], songs, 5, error,
									sizeof(error));
		printf("library %s: n=%d error=%.120s\n", argv[2], n, error);
		if (n > 0) {
			printf("  first id=%s play_id=%s title=%.60s\n", songs[0].id, songs[0].play_id,
				   songs[0].title);
			char url[640] = "";
			int pr = ampapi_playback(me.dev_token, me.music_user_token,
									 songs[0].play_id[0] ? songs[0].play_id : songs[0].id, url,
									 sizeof(url), NULL, 0, error, sizeof(error));
			printf("  playback r=%d url=%d error=%.120s\n", pr, url[0] ? 1 : 0, error);
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	if (strcmp(mode, "station") == 0 && argc > 2) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, sizeof(error))) {
			return 1;
		}
		ampapi_song_t songs[10];
		memset(songs, 0, sizeof(songs));
		int n = ampapi_station_tracks(me.dev_token, me.music_user_token, argv[2], songs, 10,
									  error, sizeof(error));
		printf("station: n=%d error=%.120s\n", n, error);
		if (n > 0) {
			printf("  first id=%s play_id=%s title=%.60s\n", songs[0].id, songs[0].play_id,
				   songs[0].title);
		}
		memset(&me, 0, sizeof(me));
		return n < 0 ? 1 : 0;
	}
	fprintf(stderr, "usage: %s signin|2fa <code>|check|logout|home|new|radio|search <kind> <term>|library <kind>|station <id>\n", argv[0]);
	return 1;
}
