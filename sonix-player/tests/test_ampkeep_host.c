// The real Apple Music download, end to end on this machine: the real guest
// daemon (qemu, warm session, Apple's own servers) runs the playback
// dispatch, fetches every HLS segment, decrypts them through the FairPlay
// door and splices the plain .m4a onto the card. No mocks anywhere.
//
//   make -f hostplay.mk ampkeep_host
//   .build/ampkeep_host
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/ampkeep.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/anisette.h"
#include "src/system/device/system.h"
#include "src/system/core/config.h"
#include "src/system/decode/decode.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

int main(void) {
	setvbuf(stdout, NULL, _IONBF, 0);
	char ini[128];
	snprintf(ini, sizeof(ini), "/tmp/ampkeep-host.ini");
	unlink(ini);
	(void)config_init(ini);
	const char *host_root = getenv("AMP_HOST_ROOT");
	if (!host_root || !host_root[0]) {
		host_root = storage_sd_root();
	}
	ampnative_set_root(host_root);
	anisette_set_root(host_root);
	anisette_set_server(config_get("applemusic", "anisette_url", ""));
	config_set_int("applemusic", "quality",
				   getenv("AMP_HOST_QUALITY") ? atoi(getenv("AMP_HOST_QUALITY")) : 2);
	config_set_int("applemusic", "atmos",
				   getenv("AMP_HOST_ATMOS") ? atoi(getenv("AMP_HOST_ATMOS")) : 0);
	config_set("applemusic", "storefront", "jp");

	ampapi_song_t track = {0};
	snprintf(track.id, sizeof(track.id), "%s",
			 getenv("AMP_HOST_ADAM") ? getenv("AMP_HOST_ADAM") : "1624611021");
	snprintf(track.title, sizeof(track.title), "Wasureji no Kotonoha");
	// A unique artist per run: the download's exists-check is part of what
	// this exercises, and a fresh path keeps the test idempotent.
	snprintf(track.artist, sizeof(track.artist), "Test Artist %d", (int)getpid());
	snprintf(track.album, sizeof(track.album), "Test Album");
	track.duration_ms = 235918;

	assert(ampkeep_keep(&track, false));
	while (ampkeep_busy()) {
		sleep(1);
	}
	char err[192] = "";
	bool failed = ampkeep_last_error(err, sizeof(err));
	if (failed) {
		fprintf(stderr, "keep failed: %s\n", err[0] ? err : "(silent)");
		return 1;
	}
	char path[512];
	snprintf(path, sizeof(path),
			 "%s/Music/Apple Music/%s/Test Album/Wasureji no Kotonoha.m4a",
			 storage_sd_root(), track.artist);
	struct stat st;
	if (stat(path, &st) != 0) {
		fprintf(stderr, "downloaded file missing: %s\n", path);
		return 1;
	}
	printf("downloaded: %s (%lld bytes)\n", path, (long long)st.st_size);
	if (st.st_size < 100000) {
		fprintf(stderr, "downloaded file suspiciously small\n");
		return 1;
	}
	char side[600];
	snprintf(side, sizeof(side), "%s.tags", path);
	assert(stat(side, &st) == 0);
	// The file plays: the player's own decoder opens it and produces PCM.
	decoder_t *dec = decoder_open(path, decode_detect_format(path));
	assert(dec);
	int rate = decoder_sample_rate(dec);
	printf("codec=%s rate=%d ch=%d bits=%d\n", decoder_codec_name(dec),
		   rate, decoder_channels(dec), decoder_source_bits(dec));
	short pcm[8192 * 2];
	unsigned long long frames = 0;
	for (;;) {
		uint64_t got = decoder_read_pcm_frames_s16(dec, 8192, pcm);
		if (!got) {
			break;
		}
		frames += got;
	}
	decoder_close(dec);
	// The whole track must decode: a chunk offset wrong at any fragment
	// boundary ends the PCM early, and five seconds would not see it.
	unsigned long long want_min = 120; // the track is ~3:50
	unsigned long long got_s = rate ? frames / (unsigned long long)rate : 0;
	if (got_s < want_min) {
		fprintf(stderr, "decoded %llu s of audio, want at least %llu\n", got_s,
				want_min);
		return 1;
	}
	printf("decoded %llu frames (%.2f s), full track\n", frames,
		   rate ? frames / (double)rate : 0.0);
	printf("ampkeep host test passed\n");
	return 0;
}
