// The real Apple Music chain, played end to end on this machine: the native
// session mints the tokens, calls Apple's playback dispatch and FPS, decrypts
// every sample natively, and the player's own producer + buffered decoder turn
// it into PCM. No guest tree, no mocks anywhere.
#include "src/system/streaming/ampstream.h"
#include "src/system/streaming/ampapi.h"
#include "src/system/streaming/ampnative.h"
#include "src/system/streaming/anisette.h"
#include "src/system/decode/decode.h"
#include "src/system/core/config.h"
#include "src/system/device/system.h"
#include "src/system/net/http.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
	setvbuf(stdout, NULL, _IONBF, 0);

	char ini[128];
	snprintf(ini, sizeof(ini), "/tmp/ampplay-host.ini");
	unlink(ini);
	(void)config_init(ini);
	const char *host_root = getenv("AMP_HOST_ROOT");
	if (!host_root || !host_root[0]) {
		host_root = storage_sd_root();
	}
	ampnative_set_root(host_root);
	anisette_set_root(host_root);
	anisette_set_server(config_get("applemusic", "anisette_url", ""));
	// Overridable: AMP_HOST_QUALITY (2 = Lossless, 3 = Hi-Res),
	// AMP_HOST_ATMOS, AMP_HOST_ADAM (the track).
	config_set_int("applemusic", "quality",
				   getenv("AMP_HOST_QUALITY") ? atoi(getenv("AMP_HOST_QUALITY")) : 2);
	config_set_int("applemusic", "atmos",
				   getenv("AMP_HOST_ATMOS") ? atoi(getenv("AMP_HOST_ATMOS")) : 0);
	config_set("applemusic", "storefront", "jp");

	ampapi_song_t track = {0};
	snprintf(track.id, sizeof(track.id), "%s",
			 getenv("AMP_HOST_ADAM") ? getenv("AMP_HOST_ADAM") : "1624611021"); // 24/96
	snprintf(track.title, sizeof(track.title), "Wasureji no Kotonoha");
	snprintf(track.artist, sizeof(track.artist), "Test");
	snprintf(track.album, sizeof(track.album), "Test Album");
	track.duration_ms = 235918;

	char paths[1][AMP_PATH_MAX], error[512] = "";
	const char *pointers[1];
	int queued = 0, selected = 0;
	if (!ampstream_queue(&track, 1, 0, paths, pointers, &queued, &selected, error,
						sizeof(error))) {
		fprintf(stderr, "queue failed: %s\n", error);
		return 1;
	}
	printf("queued: %s\n", paths[0]);

	ampstream_prepare(paths[0], sizeof(paths[0]));
	decoder_t *dec = decoder_open(paths[0], decode_detect_format(paths[0]));
	if (!dec) {
		char why[192];
		ampstream_take_error(why, sizeof(why));
		fprintf(stderr, "decoder_open failed: %s\n", why[0] ? why : "(no error)");
		return 1;
	}
	printf("codec=%s rate=%d ch=%d bits=%d\n", decoder_codec_name(dec),
		   decoder_sample_rate(dec), decoder_channels(dec), decoder_source_bits(dec));

	FILE *out = fopen("/tmp/ampplay-host.pcm", "wb");
	assert(out);
	short pcm[4096 * 2];
	unsigned long long frames = 0, last = 0;
	double sumsq = 0, delta = 0;
	long long prev = 0, prev_prev = 0;
	for (;;) {
		if (!decoder_wait_buffered(dec, NULL)) {
			break;
		}
		uint64_t got = decoder_read_pcm_frames_s16(dec, 4096, pcm);
		if (!got) {
			break;
		}
		fwrite(pcm, sizeof(short), (size_t)got * 2, out);
		for (uint64_t i = 0; i < got * 2; i++) {
			sumsq += (double)pcm[i] * pcm[i];
			if (frames + i / 2 > 0) {
				delta += fabs((double)pcm[i] - (i % 2 ? prev : prev_prev));
			}
			if (i % 2) {
				prev_prev = prev;
			}
			prev = pcm[i];
		}
		frames += got;
		if (frames - last >= 96000ULL * 10) {
			printf("  ... %llu frames (%.1f s)\n", frames, frames / 96000.0);
			last = frames;
		}
	}
	fclose(out);
	char why[192];
	bool failed = decoder_buffered_failed(dec);
	ampstream_take_error(why, sizeof(why));
	printf("done: %llu frames = %.3f s, failed=%d err=%s\n", frames, frames / 96000.0,
		   failed, why);
	printf("audio: rms=%.0f (full scale 32767), mean |delta|=%.1f\n",
		   sqrt(sumsq / (frames * 2 + 1)), delta / (frames * 2));
	decoder_close(dec);
	ampstream_reset();
	return failed ? 1 : 0;
}
