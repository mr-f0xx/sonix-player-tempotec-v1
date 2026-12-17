// Native FairPlay unit checks: D(R2) parity vectors, CKC unwrap parity, and
// the SPC v2 container shape. No network or Apple account needed.
#include "src/system/streaming/ampfairplay.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hexval(int c) {
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static size_t unhex(const char *s, uint8_t *out, size_t cap) {
	size_t n = 0;
	while (s[0] && s[1] && n < cap) {
		int a = hexval(s[0]), b = hexval(s[1]);
		assert(a >= 0 && b >= 0);
		out[n++] = (uint8_t)((a << 4) | b);
		s += 2;
	}
	return n;
}

int main(void) {
	// D(R2) vectors shared with the reference implementation.
	static const struct {
		const char *r2;
		const char *dask;
	} vectors[] = {
		{"000d1a2734414e5b6875828f9ca9b6c3d0ddeaf704", "386fc032f786ca10c0a0f99215ad92e5"},
		{"25323f4c596673808d9aa7b4c1cedbe8f5020f1c29", "9923b852c37791b65603d1ec5e86480f"},
		{"4a5764717e8b98a5b2bfccd9e6f3000d1a2734414e", "acc57fe3971a3a119907773cd4293de7"},
	};
	for (size_t i = 0; i < sizeof(vectors) / sizeof(vectors[0]); i++) {
		uint8_t r2[21], want[16], got[16];
		assert(unhex(vectors[i].r2, r2, sizeof(r2)) == 21);
		assert(unhex(vectors[i].dask, want, sizeof(want)) == 16);
		ampfairplay_dask(r2, got);
		assert(memcmp(got, want, 16) == 0);
	}

	// CKC parity vector from the reference implementation: deterministic r1,
	// ar, sk and content key/IV.
	uint8_t r1[44], ar[16], sk[16], want_key[16], want_iv[16];
	for (int i = 0; i < 44; i++) r1[i] = (uint8_t)i;
	for (int i = 0; i < 16; i++) {
		ar[i] = (uint8_t)(16 + i);
		sk[i] = (uint8_t)(32 + i);
		want_key[i] = (uint8_t)(48 + i);
		want_iv[i] = (uint8_t)(64 + i);
	}
	uint8_t ckc[200];
	size_t ckc_len = unhex(
		"00000001000000003031323334353637383961626364656600000080edba85abac85ee8bb191d9a0e9eb0538"
		"f218430324e19fcae041884ba806e9b15e568cbda0e4e754fc1ca87236751b774dcb793766f7a7159cb7b9b"
		"c01d16e71109ea784e296a6074e32cf869c88504f5f1511ee6b5fad73eb65456d6b3b22a8ed2713871cd2a"
		"623b34dd1f916c5d2fe94bb680574a399f300bacb32f18ea664",
		ckc, sizeof(ckc));
	assert(ckc_len == 156);
	ampfairplay_spc_materials_t m;
	memset(&m, 0, sizeof(m));
	memcpy(m.r1, r1, 44);
	memcpy(m.anti_replay_seed, ar, 16);
	memcpy(m.sk, sk, 16);
	ampfairplay_key_t key;
	char err[128] = "";
	assert(ampfairplay_unwrap_ckc(ckc, ckc_len, &m, &key, err, sizeof(err)));
	assert(memcmp(key.key, want_key, 16) == 0);
	assert(memcmp(key.iv, want_iv, 16) == 0);

	// Sample encryption/decryption round trip, with a clear trailing partial block.
	uint8_t sample[32], orig[32];
	for (int i = 0; i < 32; i++) sample[i] = orig[i] = (uint8_t)(0x11 * i + 3);
	ampfairplay_encrypt_sample(&key, sample, sizeof(sample));
	ampfairplay_decrypt_sample(&key, sample, sizeof(sample));
	assert(memcmp(sample, orig, 32) == 0);
	memcpy(sample, orig, 21);
	ampfairplay_encrypt_sample(&key, sample, 21);
	ampfairplay_decrypt_sample(&key, sample, 21);
	assert(memcmp(sample, orig, 16) == 0); // partial tail stays unchanged
	assert(sample[16] == orig[16] && sample[20] == orig[20]);

	// SPC v2 container shape.
	uint8_t *spc = NULL;
	size_t spc_len = 0;
	ampfairplay_spc_materials_t spc_m;
	assert(ampfairplay_build_spc("skd://itunes.apple.com/p1480660761/c6", "1624611021", &spc,
								 &spc_len, &spc_m, err, sizeof(err)));
	assert(spc && spc_len > 304 && (spc_len - 304) % 16 == 0);
	assert(spc[0] == 0 && spc[1] == 0 && spc[2] == 0 && spc[3] == 2);
	assert(spc[4] == 0 && spc[5] == 0 && spc[6] == 0 && spc[7] == 0);
	uint32_t plen = ((uint32_t)spc[300] << 24) | ((uint32_t)spc[301] << 16) |
					((uint32_t)spc[302] << 8) | spc[303];
	assert(plen == spc_len - 304);
	static const uint8_t leaf_sha1[20] = {0xff, 0x9f, 0xd8, 0x6d, 0x95, 0xd8, 0xe7, 0xbd,
										 0x2c, 0x78, 0xf5, 0xa3, 0xf2, 0x24, 0xed, 0x27,
										 0xe3, 0xc4, 0x89, 0xcd};
	assert(memcmp(spc + 280, leaf_sha1, 20) == 0);
	free(spc);

	puts("ampfairplay tests passed");
	return 0;
}
