#define _POSIX_C_SOURCE 200809L
#include "fontdownload.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/core/sha256.h"
#include "src/system/net/http.h"

#define FONT_URL_MAIN "https://raw.githubusercontent.com/mr-f0xx/sonix-player-tempotec-v1/main/sonix-packer/downloadable/V1/bold.otf"
#define FONT_URL_BUILD "https://github.com/mr-f0xx/sonix-player-tempotec-v1/raw/refs/heads/arena/98249344-sonix-player-tempotec-v1/sonix-packer/downloadable/V1/bold.otf"
#define FONT_BYTES 6573740u
#define FONT_SHA256 "bff025b049c83d614fdabfbee0e4c2e4569ff9956745e669a45da1b7a4ea09a8"
#define FONT_READ_SIZE 16384

static bool make_paths(const char *root, char *dir, size_t dir_size, char *target, size_t target_size, char *part,
				   size_t part_size) {
	if (!root || !root[0]) {
		return false;
	}
	int n = snprintf(dir, dir_size, "%s/Fonts", root);
	if (n < 0 || (size_t)n >= dir_size) {
		return false;
	}
	n = snprintf(target, target_size, "%s/bold.otf", dir);
	if (n < 0 || (size_t)n >= target_size) {
		return false;
	}
	n = snprintf(part, part_size, "%s/bold.otf.sonix-part", dir);
	return n > 0 && (size_t)n < part_size;
}

static bool ensure_font_dir(const char *dir) {
	struct stat st;
	if (mkdir(dir, 0777) == 0) {
		return true;
	}
	return errno == EEXIST && stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
}

bool fontdownload_present(const char *sd_root) {
	char dir[512], target[600], part[640];
	if (!make_paths(sd_root, dir, sizeof(dir), target, sizeof(target), part, sizeof(part))) {
		return false;
	}
	struct stat st;
	return stat(target, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0;
}

static bool fetch_verified(FILE *file, const char *url) {
	http_stream_t stream;
	int status = 0;
	http_stream_options_t options = {
		.no_icy = true,
		.no_https_downgrade = true,
		.status_out = &status,
	};
	bool opened = http_stream_open_ex(&stream, url, 20, &options);
	bool ok = opened && stream.content_length64 == FONT_BYTES;

	sha256_ctx sha;
	sha256_init(&sha);
	unsigned char buffer[FONT_READ_SIZE];
	size_t total = 0;
	while (ok && total < FONT_BYTES) {
		size_t want = FONT_BYTES - total;
		if (want > sizeof(buffer)) {
			want = sizeof(buffer);
		}
		int n = http_stream_read(&stream, buffer, (int)want);
		if (n <= 0 || fwrite(buffer, 1, (size_t)n, file) != (size_t)n) {
			ok = false;
			break;
		}
		sha256_update(&sha, buffer, (size_t)n);
		total += (size_t)n;
	}
	if (ok) {
		char digest[SHA256_HEX_LEN];
		sha256_final_hex(&sha, digest);
		ok = total == FONT_BYTES && strcmp(digest, FONT_SHA256) == 0;
	}
	if (status && status != 200) {
		ok = false;
	}
	if (opened) {
		http_stream_close(&stream);
	}
	return ok;
}

bool fontdownload_install(const char *sd_root) {
	char dir[512], target[600], part[640];
	if (!make_paths(sd_root, dir, sizeof(dir), target, sizeof(target), part, sizeof(part)) ||
		!ensure_font_dir(dir)) {
		return false;
	}

	struct stat st;
	if (lstat(target, &st) == 0 || errno != ENOENT) {
		return false; // Keep existing user fonts, even when one is named bold.otf.
	}
	if (lstat(part, &st) == 0) {
		if (!S_ISREG(st.st_mode) || unlink(part) != 0) {
			return false;
		}
	} else if (errno != ENOENT) {
		return false;
	}

	const char *urls[] = {FONT_URL_MAIN, FONT_URL_BUILD};
	bool ok = false;
	for (size_t i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
		FILE *file = fopen(part, "wb");
		if (!file) {
			break;
		}
		ok = fetch_verified(file, urls[i]);
		if (ok && (fflush(file) != 0 || fsync(fileno(file)) != 0)) {
			ok = false;
		}
		if (fclose(file) != 0) {
			ok = false;
		}
		if (ok) {
			break;
		}
	}

	// Check again immediately before the atomic rename so an existing custom
	// font is not silently replaced if one appeared while the download ran.
	if (ok && (lstat(target, &st) == 0 || errno != ENOENT)) {
		ok = false;
	}
	if (ok && rename(part, target) != 0) {
		ok = false;
	}
	if (!ok) {
		unlink(part);
	}
	return ok;
}
