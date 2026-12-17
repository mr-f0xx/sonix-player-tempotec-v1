#include "gsa.h"

#include "plistxml.h"
#include "pbkdf2.h"
#include "srp.h"
#include "src/system/core/json.h"
#include "src/system/core/sha256.h"
#include "src/system/net/http.h"
#include "src/system/net/tls.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define GSA_ENDPOINT "https://gsa.apple.com/grandslam/GsService2"
#define GSA_VALIDATE_ENDPOINT "https://gsa.apple.com/grandslam/GsService2/validate"
#define GSA_USER_AGENT "akd/1.0 CFNetwork/978.0.7 Darwin/18.7.0"

// ---------------------------------------------------------------------------
// AES-256-CBC decrypt, for the spd blob the login answer carries. A compact
// table-driven AES; decryption only, one block at a time.
// ---------------------------------------------------------------------------

typedef struct {
	uint32_t rk[60];
} aes256_t;

static const uint8_t AES_SBOX[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static uint8_t gmul(uint8_t a, uint8_t b) {
	uint8_t p = 0;
	for (int i = 0; i < 8; i++) {
		if (b & 1) {
			p ^= a;
		}
		uint8_t hi = a & 0x80;
		a = (uint8_t)(a << 1);
		if (hi) {
			a ^= 0x1b;
		}
		b >>= 1;
	}
	return p;
}

static void aes256_init(aes256_t *ctx, const uint8_t key[32]) {
	// The words load big-endian: every other step in here (the rotation and
	// substitution by byte position, the round-key byte extraction) reads the
	// words that way, and a memcpy would hold them in the host's order.
	for (int i = 0; i < 8; i++) {
		ctx->rk[i] = ((uint32_t)key[i * 4 + 0] << 24) | ((uint32_t)key[i * 4 + 1] << 16) |
					 ((uint32_t)key[i * 4 + 2] << 8) | (uint32_t)key[i * 4 + 3];
	}
	uint32_t rcon = 1;
	for (int i = 8; i < 60; i++) {
		uint32_t t = ctx->rk[i - 1];
		if (i % 8 == 0) {
			t = ((uint32_t)AES_SBOX[(t >> 16) & 255] << 24) |
				((uint32_t)AES_SBOX[(t >> 8) & 255] << 16) |
				((uint32_t)AES_SBOX[t & 255] << 8) |
				((uint32_t)AES_SBOX[(t >> 24) & 255]);
			t ^= rcon << 24;
			rcon = (uint8_t)(rcon << 1) ^ ((rcon & 0x80) ? 0x1b : 0);
		} else if (i % 8 == 4) {
			t = ((uint32_t)AES_SBOX[(t >> 24) & 255] << 24) |
				((uint32_t)AES_SBOX[(t >> 16) & 255] << 16) |
				((uint32_t)AES_SBOX[(t >> 8) & 255] << 8) |
				((uint32_t)AES_SBOX[t & 255]);
		}
		ctx->rk[i] = ctx->rk[i - 8] ^ t;
	}
}

static void aes256_decrypt_block(const aes256_t *ctx, uint8_t block[16]) {
	// The FIPS-197 inverse cipher: AddRoundKey(Nr), then per round
	// InvShiftRows, InvSubBytes, AddRoundKey(round), InvMixColumns -- and the
	// closing InvShiftRows, InvSubBytes, AddRoundKey(0).
	static const uint8_t INV_SR[16] = {0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3};
	static const uint8_t INV_SBOX[256] = {
		0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
		0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
		0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
		0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
		0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
		0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
		0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
		0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
		0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
		0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
		0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
		0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
		0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
		0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
		0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
		0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
	};
	uint8_t s[16];
	memcpy(s, block, 16);
	// AddRoundKey(Nr)
	for (int i = 0; i < 16; i++) {
		uint32_t rk = ctx->rk[14 * 4 + i / 4];
		s[i] ^= (uint8_t)(rk >> (24 - 8 * (i % 4)));
	}
	for (int round = 13; round >= 1; round--) {
		// InvShiftRows + InvSubBytes
		uint8_t t[16];
		for (int i = 0; i < 16; i++) {
			t[i] = INV_SBOX[s[INV_SR[i]]];
		}
		// AddRoundKey(round)
		for (int i = 0; i < 16; i++) {
			uint32_t rk = ctx->rk[round * 4 + i / 4];
			t[i] ^= (uint8_t)(rk >> (24 - 8 * (i % 4)));
		}
		memcpy(s, t, 16);
		// InvMixColumns
		for (int c = 0; c < 4; c++) {
			uint8_t a0 = s[c * 4], a1 = s[c * 4 + 1], a2 = s[c * 4 + 2], a3 = s[c * 4 + 3];
			s[c * 4] = (uint8_t)(gmul(a0, 14) ^ gmul(a1, 11) ^ gmul(a2, 13) ^ gmul(a3, 9));
			s[c * 4 + 1] = (uint8_t)(gmul(a0, 9) ^ gmul(a1, 14) ^ gmul(a2, 11) ^ gmul(a3, 13));
			s[c * 4 + 2] = (uint8_t)(gmul(a0, 13) ^ gmul(a1, 9) ^ gmul(a2, 14) ^ gmul(a3, 11));
			s[c * 4 + 3] = (uint8_t)(gmul(a0, 11) ^ gmul(a1, 13) ^ gmul(a2, 9) ^ gmul(a3, 14));
		}
	}
	// closing InvShiftRows + InvSubBytes + AddRoundKey(0)
	uint8_t t[16];
	for (int i = 0; i < 16; i++) {
		t[i] = INV_SBOX[s[INV_SR[i]]];
	}
	for (int i = 0; i < 16; i++) {
		uint32_t rk = ctx->rk[i / 4];
		t[i] ^= (uint8_t)(rk >> (24 - 8 * (i % 4)));
	}
	memcpy(block, t, 16);
}

static void aes256_cbc_decrypt(const aes256_t *ctx, const uint8_t iv[16], const uint8_t *in,
							   size_t len, uint8_t *out) {
	uint8_t prev[16];
	memcpy(prev, iv, 16);
	for (size_t off = 0; off + 16 <= len; off += 16) {
		uint8_t block[16];
		memcpy(block, in + off, 16);
		aes256_decrypt_block(ctx, block);
		for (int i = 0; i < 16; i++) {
			out[off + i] = (uint8_t)(block[i] ^ prev[i]);
			prev[i] = in[off + i];
		}
	}
}

// Apple's gsa chain answers with a self-signed root the system store does
// not carry -- the reference implementations verify nothing there either.
// The player's global mode is relaxed for exactly the duration of each call
// and restored after, so the rest of the device stays as strict as it was.
typedef struct {
	tls_verify_t saved;
} gsa_tls_guard_t;

static void gsa_tls_begin(gsa_tls_guard_t *g) {
	g->saved = tls_verify_mode();
	tls_set_verify_mode(TLS_VERIFY_RELAXED);
}

static void gsa_tls_end(const gsa_tls_guard_t *g) {
	tls_set_verify_mode(g->saved);
}

// ---------------------------------------------------------------------------
// hmac-sha256 (for the extra-data keys)
// ---------------------------------------------------------------------------

static void hmac_sha256(const uint8_t *key, size_t key_len, const char *msg, uint8_t out[32]) {
	uint8_t k[64], pad[64];
	memset(k, 0, sizeof(k));
	memcpy(k, key, key_len > 64 ? 64 : key_len);
	for (int i = 0; i < 64; i++) {
		pad[i] = k[i] ^ 0x5c;
		k[i] ^= 0x36;
	}
	sha256_ctx c;
	sha256_init(&c);
	sha256_update(&c, k, 64);
	sha256_update(&c, msg, strlen(msg));
	uint8_t inner[32];
	sha256_final_raw(&c, inner);
	sha256_init(&c);
	sha256_update(&c, pad, 64);
	sha256_update(&c, inner, 32);
	sha256_final_raw(&c, out);
	memset(k, 0, sizeof(k));
	memset(pad, 0, sizeof(pad));
}

// ---------------------------------------------------------------------------
// the request plumbing
// ---------------------------------------------------------------------------

// The identity GrandSlam accepts is the one the anisette server's own ADI
// ran under: the one-time password and the claimed machine are validated as
// a pair, and a claim that does not match the server's /v3/client_info
// answer -- however plausible on its own -- reads as fraud and draws the
// -22410 "could not be completed" refusals. The server vouches for itself,
// so the request quotes it back, and `gsa_anisette` is a plain copy that
// keeps that answer intact.
static gsa_anisette_t gsa_anisette(const gsa_anisette_t *src) {
	return *src;
}

// The cpd's shape is the real client's own, and every field of it is read:
// the service flags (bootstrap, icscrec, prkgen, svct) tell Apple what kind
// of login this is -- the second-factor code push is routed by them --, the
// machine data rides beside them, and the client self-description stays in
// the header where the Android and Windows clients put it. The client time
// carries the zone offset, not a Z: that is the spelling both clients send.
static void plist_dump_log(const plist_t *p, int node, int depth);

static void anisette_to_plist(plistw_t *w, const gsa_anisette_t *an) {
	char client_time[64];
	snprintf(client_time, sizeof(client_time), "%s", "");
	for (int i = 0; i < an->count; i++) {
		if (strcmp(an->kv[i].key, "X-Apple-I-Client-Time") == 0) {
			snprintf(client_time, sizeof(client_time), "%s", an->kv[i].value);
		}
	}
	// ...Z -> ...+0000: the same instant, the offset spelling the clients send.
	size_t zlen = strlen(client_time);
	if (zlen > 0 && client_time[zlen - 1] == 'Z') {
		snprintf(client_time + zlen - 1, sizeof(client_time) - zlen + 1, "%s", "+0000");
	}
	plistw_dict_begin(w, "cpd");
	plistw_string(w, "bootstrap", "true");
	plistw_string(w, "icscrec", "true");
	plistw_string(w, "loc", "en_US");
	plistw_string(w, "pbe", "false");
	plistw_string(w, "prkgen", "true");
	plistw_string(w, "svct", "iCloud");
	for (int i = 0; i < an->count; i++) {
		// the client self-description lives in the header; the client time
		// was written above in the offset form
		if (strcmp(an->kv[i].key, "X-Mme-Client-Info") == 0 ||
			strcmp(an->kv[i].key, "X-Apple-I-Client-Time") == 0) {
			continue;
		}
		// the anisette keys arrive lower-cased; GrandSlam wants them that way
		plistw_string(w, an->kv[i].key, an->kv[i].value);
	}
	plistw_string(w, "X-Apple-I-Client-Time", client_time);
	plistw_dict_end(w);
}

// The anisette HTTP headers GrandSlam expects alongside the cpd body. The
// client-info header must match the claim the cpd/body carries for this
// attempt, so it is taken from `claim` rather than the anisette set.
static void gsa_build_extra(char *extra, size_t extra_size, const gsa_anisette_t *an,
			    const char *claim) {
	size_t off = 0;
	bool have_client_info = false;
	if (!extra || !extra_size) {
		return;
	}
	extra[0] = '\0';
	for (int i = 0; an && i < an->count && off + 4 < extra_size; i++) {
		const char *key = an->kv[i].key;
		const char *val = an->kv[i].value;
		if (strcmp(key, "X-Mme-Client-Info") == 0) {
			val = claim;
			have_client_info = true;
		}
		int n = snprintf(extra + off, extra_size - off, "%s: %s\r\n", key, val);
		if (n <= 0) {
			break;
		}
		off += (size_t)n < extra_size - off ? (size_t)n : extra_size - off - 1;
	}
	if (!have_client_info && off + 4 < extra_size) {
		snprintf(extra + off, extra_size - off, "X-Mme-Client-Info: %s\r\n", claim);
	}
}

static bool gsa_post(const gsa_anisette_t *anisette, const char *endpoint, const char *body,
					 plist_t *reply, char *error, size_t error_size, char *collect_cookies,
					 size_t collect_cookies_size) {
	// The XML declaration and the doctype go on the front: the plist the
	// writer emits is the bare dict, and Apple's parsers are particular.
	size_t full_cap = strlen(body) + 512;
	char *full = malloc(full_cap);
	if (!full) {
		snprintf(error, error_size, "gsa_memory");
		return false;
	}
	snprintf(full, full_cap,
		 "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		 "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
		 "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		 "<plist version=\"1.0\">\n%s</plist>",
		 body);
	// The client info in the header must be the one the cpd carries: the
	// edge cross-checks the pair, and a mismatch draws its refusals. The
	// full anisette header set is sent (as gsa_2fa_totp does) because the
	// edge validates the machine data on the request headers as well.
	const char *client_info = GSA_CLIENT_INFO;
	for (int i = 0; anisette && i < anisette->count; i++) {
		if (strcmp(anisette->kv[i].key, "X-Mme-Client-Info") == 0 &&
		    anisette->kv[i].value[0]) {
			client_info = anisette->kv[i].value;
		}
	}
	char extra[8192];
	gsa_build_extra(extra, sizeof(extra), anisette, client_info);
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "POST";
	req.extra_headers = extra;
	req.body = full;
	req.body_len = strlen(full);
	req.content_type = "text/x-xml-plist";
	req.want_error_body = true; // the Status/ec/em of a refusal is the useful part
	// The request line and its headers are part of what Apple's edge reads:
	// every client that signs accounts in today speaks HTTP/1.1 and carries
	// its identity in one User-Agent, so the request does both. The agent
	// is the server's own: the OTP was minted under that client.
	req.http_11 = true;
	req.user_agent = anisette && anisette->user_agent[0] ? anisette->user_agent : GSA_USER_AGENT;
	// The login's session cookies ride both answers; the media API's token
	// service wants the jar back on its own two calls. The jar accumulates
	// across the caller's requests: init starts it, the complete appends.
	req.collect_cookies = collect_cookies;
	req.collect_cookies_size = collect_cookies_size;
	// What the request actually rode on, for the log: the pairing of the OTP
	// and this identity is the whole game, and the log is the only place the
	// pair is visible after the fact.
	fprintf(stderr, "gsa: POST %s as %s (ua %s)\n", endpoint, client_info, req.user_agent);
	char *out = NULL;
	size_t out_len = 0;
	int status = 0;
	// Apple's edge throttles the GrandSlam route hard: a burst of attempts
	// draws 503s and 404s with an empty body, and eventually a 429. The
	// X-Apple-I-Retry-Request-UUID the refusals carry says retrying is what
	// is wanted. Only the edge-shaped refusals retry -- a real answer
	// (wrong password and friends) arrives as a 200 with a Status plist,
	// and retrying that would only hammer the account.
	gsa_tls_guard_t tls_guard;
	gsa_tls_begin(&tls_guard);
	bool ok = false;
	for (int attempt = 0; attempt < 3 && !ok; attempt++) {
		if (attempt > 0) {
			// 3 s, then 10 s; a 429 cools down longer
			sleep(status == 429 ? 30 : attempt == 1 ? 3 : 10);
		}
		// The identity is the server's own, and stays the same across the
		// retries: only the edge-shaped refusals (a 503, a bare 404) are
		// worth re-asking, and a real answer -- the -22410 and -80045
		// refusals among them -- arrives as a 200 with a Status plist that
		// says what was wrong.
		if (out) {
			free(out);
			out = NULL;
		}
		status = 0;
		bool sent = http_request(endpoint, &req, &out, &out_len, 256 * 1024, 15, &status);
		if (!sent) {
			continue; // the transport reason surfaces below if the last try fails
		}
		memset(reply, 0, sizeof(*reply));
		ok = plist_parse(out, out_len, reply);
	}
	gsa_tls_end(&tls_guard);
	if (!ok) {
		const char *why = http_last_error();
		if (status == -1 && (!why || strstr(why, "answered") != why)) {
			snprintf(error, error_size, "gsa_timeout");
		} else {
			snprintf(error, error_size, "gsa_http_%d%s%s", status,
					 why ? " " : "", why ? why : "");
		}
		// The refusal's own words ride along: an edge block page names the
		// layer that refused, which the code alone cannot.
		if (out && out_len > 0) {
			char snippet[96];
			size_t take = out_len < sizeof(snippet) - 1 ? out_len : sizeof(snippet) - 1;
			bool printable = true;
			for (size_t i = 0; i < take; i++) {
				if ((out[i] != 0 && (out[i] < 0x20 || out[i] > 0x7e)) ) {
					printable = false;
				}
			}
			if (printable && out_len < 4096) {
				memcpy(snippet, out, take);
				snippet[take] = '\0';
				size_t len = strlen(error);
				snprintf(error + len, error_size - len, " [%s]", snippet);
			}
		}
		free(full);
		if (out) {
			free(out);
		}
		return false;
	}
	free(full);
	free(out);
	return true;
}

// The GrandSlam answers nest their fields under a Response dict; older
// shapes carry them at the root. One helper for both.
static int resp_dict(plist_t *reply) {
	int r = plist_get(reply, "Response");
	return r >= 0 ? r : -1;
}

static int resp_get(plist_t *reply, const char *key) {
	int r = resp_dict(reply);
	int node = r >= 0 ? plist_get_in(reply, r, key) : -1;
	return node >= 0 ? node : plist_get(reply, key);
}

static bool check_error(plist_t *reply, char *error, size_t error_size) {
	int status = resp_get(reply, "Status");
	if (status < 0) {
		int r = resp_dict(reply);
		status = r >= 0 ? plist_get_in(reply, r, "Status") : -1;
	}
	if (status < 0) {
		// The validate hop answers with ec/em at the root, no Status dict
		// -- a rejected code looks like success unless the root is read.
		int ec = resp_get(reply, "ec");
		if (ec >= 0 && plist_int(reply, ec) != 0) {
			int em = resp_get(reply, "em");
			snprintf(error, error_size, "gsa_ec_%lld: %s", plist_int(reply, ec),
					 plist_str(reply, em) ? plist_str(reply, em) : "?");
			return false;
		}
		return true;
	}
	int ec = plist_get_in(reply, status, "ec");
	if (ec >= 0 && plist_int(reply, ec) != 0) {
		int em = plist_get_in(reply, status, "em");
		snprintf(error, error_size, "gsa_ec_%lld: %s", plist_int(reply, ec),
				 plist_str(reply, em) ? plist_str(reply, em) : "?");
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// the login flow
// ---------------------------------------------------------------------------

bool gsa_login_init(const gsa_anisette_t *anisette, const char *username, const uint8_t *a,
					size_t a_len, gsa_login_t *out, char *error, size_t error_size) {
	memset(out, 0, sizeof(*out));
	gsa_anisette_t gsa = gsa_anisette(anisette);
	anisette = &gsa;
	uint8_t a_pub[256];
	memset(a_pub, 0, sizeof(a_pub));
	srp_public_a(a, a_len, a_pub);

	plistw_t w;
	plistw_init(&w);
	plistw_dict_begin(&w, NULL);
	plistw_dict_begin(&w, "Header");
	plistw_string(&w, "Version", "1.0.1");
	plistw_dict_end(&w);
	plistw_dict_begin(&w, "Request");
	plistw_data(&w, "A2k", a_pub, 256);
	anisette_to_plist(&w, anisette);
	plistw_string(&w, "o", "init");
	plistw_array_begin(&w, "ps");
	plistw_string(&w, NULL, "s2k");
	plistw_string(&w, NULL, "s2k_fo");
	plistw_array_end(&w);
	plistw_string(&w, "u", username);
	plistw_dict_end(&w);
	plistw_dict_end(&w);

	plist_t reply;
	memset(&reply, 0, sizeof(reply));
	memset(out->cookies, 0, sizeof(out->cookies));
	bool ok = gsa_post(anisette, GSA_ENDPOINT, w.buf, &reply, error, error_size,
					   out->cookies, sizeof(out->cookies));
	plistw_free(&w);
	if (!ok) {
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		return false;
	}
	if (!check_error(&reply, error, error_size)) {
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		plist_free(&reply);
		return false;
	}
	// The init answer: the session cookie, the salt, the server's B and the
	// iteration count, all under the Response dict. They are the complete
	// step's raw material -- the server refuses a second init with the same
	// A, so they are kept, never re-fetched.
	int c_node = resp_get(&reply, "c");
	int s_node = resp_get(&reply, "s");
	int b_node = resp_get(&reply, "B");
	int i_node = resp_get(&reply, "i");
	int sp_node = resp_get(&reply, "sp");
	if (c_node < 0 || s_node < 0 || b_node < 0 || !plist_str(&reply, c_node)) {
		snprintf(out->error, sizeof(out->error), "gsa_init_missing_fields");
		out->result = GSA_FAILED;
		plist_free(&reply);
		return false;
	}
	snprintf(out->session, sizeof(out->session), "%s", plist_str(&reply, c_node));
	// The password protocol the server picked. "s2k_fo" feeds PBKDF2 the
	// lowercase hex expansion of the password hash instead of the hash
	// itself -- ignoring the choice poisons x and the M1 check answers
	// "M1 is invalid" (see AltSign's ALTPBKDF2SRP).
	memset(out->sp, 0, sizeof(out->sp));
	if (sp_node >= 0 && plist_str(&reply, sp_node)) {
		snprintf(out->sp, sizeof(out->sp), "%s", plist_str(&reply, sp_node));
	}
	size_t len = 0;
	const uint8_t *salt = plist_data(&reply, s_node, &len);
	if (salt && len && len <= sizeof(out->salt)) {
		memcpy(out->salt, salt, len);
		out->salt_len = (int)len;
	}
	const uint8_t *b_pub = plist_data(&reply, b_node, &len);
	if (b_pub && len && len <= sizeof(out->b_pub)) {
		memcpy(out->b_pub, b_pub, len);
		out->b_len = (int)len;
	}
	out->iters = i_node >= 0 ? plist_int(&reply, i_node) : 2048;
	fprintf(stderr, "gsa: init accepted (sp %s, i %lld, salt %d, B %d)\n",
			out->sp[0] ? out->sp : "s2k", out->iters, (int)out->salt_len, (int)out->b_len);
	plist_free(&reply);
	if (!out->salt_len || !out->b_len) {
		snprintf(out->error, sizeof(out->error), "gsa_init_bad_fields");
		out->result = GSA_FAILED;
		return false;
	}
	return true;
}

bool gsa_login_complete(const gsa_anisette_t *anisette, const char *username,
						const char *password, const uint8_t *a, size_t a_len,
						gsa_login_t *out, char *error, size_t error_size) {
	// The complete consumes what the init kept: a second init with the same
	// A is refused by the server ("A is invalid"), so the session cookie,
	// the salt and B travel in the login struct.
	gsa_anisette_t gsa = gsa_anisette(anisette);
	anisette = &gsa;
	memset(error, 0, error_size && error_size > 0 ? 1 : 0);
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!out->salt_len || !out->b_len || !out->session[0]) {
		snprintf(error, error_size, "gsa_complete_without_init");
		out->result = GSA_FAILED;
		return false;
	}

	// the verifier password: PBKDF2-HMAC-SHA256 over the s2k digest -- and
	// the s2k family has two members the server picks between in the init:
	// "s2k" feeds it the SHA-256(password) as-is; "s2k_fo" feeds the
	// lowercase hex expansion of the same hash (64 ASCII bytes). Choosing
	// wrong poisons x, and the M1 check answers "M1 is invalid".
	uint8_t hpw[32];
	{
		sha256_ctx c;
		sha256_init(&c);
		sha256_update(&c, password, strlen(password));
		sha256_final_raw(&c, hpw);
	}
	uint8_t pbk[32];
	{
		const uint8_t *key_material = hpw;
		size_t key_len = 32;
		static const char HEX[] = "0123456789abcdef";
		uint8_t hexbuf[64];
		if (strcmp(out->sp, "s2k_fo") == 0) {
			for (int i = 0; i < 32; i++) {
				hexbuf[i * 2 + 0] = (uint8_t)HEX[(hpw[i] >> 4) & 0xF];
				hexbuf[i * 2 + 1] = (uint8_t)HEX[hpw[i] & 0xF];
			}
			key_material = hexbuf;
			key_len = sizeof(hexbuf);
		}
		pbkdf2_hmac_sha256_gsa(key_material, key_len, out->salt, (size_t)out->salt_len,
						   (unsigned)(out->iters > 0 ? out->iters : 2048), pbk, 32);
	}

	srp_session_t srp;
	memset(&srp, 0, sizeof(srp));
	if (!srp_process_reply(a, a_len, username, pbk, 32, out->salt, (size_t)out->salt_len,
						   out->b_pub, (size_t)out->b_len, &srp)) {
		snprintf(error, error_size, "gsa_bad_b");
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		return false;
	}
	out->srp = srp;
	out->has_srp = true;

	plistw_t w;
	plistw_init(&w);
	plistw_dict_begin(&w, NULL);
	plistw_dict_begin(&w, "Header");
	plistw_string(&w, "Version", "1.0.1");
	plistw_dict_end(&w);
	plistw_dict_begin(&w, "Request");
	plistw_data(&w, "M1", srp.m1, 32);
	plistw_string(&w, "c", out->session);
	anisette_to_plist(&w, anisette);
	plistw_string(&w, "o", "complete");
	plistw_string(&w, "u", username);
	plistw_dict_end(&w);
	plistw_dict_end(&w);

	plist_t reply;
	memset(&reply, 0, sizeof(reply));
	bool ok = gsa_post(anisette, GSA_ENDPOINT, w.buf, &reply, error, error_size,
					   out->cookies, sizeof(out->cookies));
	plistw_free(&w);
	if (!ok) {
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		return false;
	}
	if (!check_error(&reply, error, error_size)) {
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		plist_free(&reply);
		return false;
	}

	fprintf(stderr, "gsa: complete collected %zu bytes of cookies\n",
			strlen(out->cookies));
	// M2 verifies the server
	size_t m2_len = 0;
	const uint8_t *m2 = plist_data(&reply, resp_get(&reply, "M2"), &m2_len);
	if (!m2 || m2_len != 32 || memcmp(m2, srp.m2, 32) != 0) {
		snprintf(error, error_size, "gsa_bad_m2");
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		plist_free(&reply);
		return false;
	}

	// the session's keys ride home in the spd, decoded under the extra-data
	// keys derived from the session key
	size_t spd_len = 0;
	const uint8_t *spd = plist_data(&reply, resp_get(&reply, "spd"), &spd_len);
	uint8_t ek[32], eiv[32], *plain = NULL;
	if (spd && spd_len >= 32) {
		hmac_sha256(srp.key, 32, "extra data key:", ek);
		hmac_sha256(srp.key, 32, "extra data iv:", eiv);
		aes256_t aes;
		aes256_init(&aes, ek);
		plain = malloc(spd_len);
		if (plain) {
			aes256_cbc_decrypt(&aes, eiv, spd, spd_len, plain);
		}
	}

	char adsid[128] = "", idms[1024] = "";
	if (plain) {
		plist_t spd_plist;
		memset(&spd_plist, 0, sizeof(spd_plist));
		if (plist_parse((const char *)plain, spd_len, &spd_plist)) {
			// What the session actually carries, for the log: the identity
			// and the keys are the whole point of this blob.
			fprintf(stderr, "gsa< --- spd decrypted ---\n");
			plist_dump_log(&spd_plist, 0, 0);
			int ad = plist_get(&spd_plist, "adsid");
			int gt = plist_get(&spd_plist, "GsIdmsToken");
			if (ad >= 0 && plist_str(&spd_plist, ad)) {
				snprintf(adsid, sizeof(adsid), "%s", plist_str(&spd_plist, ad));
			}
			if (gt >= 0 && plist_str(&spd_plist, gt)) {
				snprintf(idms, sizeof(idms), "%s", plist_str(&spd_plist, gt));
			}
			int pt = plist_get(&spd_plist, "PasswordToken");
			if (pt >= 0 && plist_str(&spd_plist, pt)) {
				snprintf(out->pt_token, sizeof(out->pt_token), "%s", plist_str(&spd_plist, pt));
			}
			size_t kl = 0;
			const uint8_t *sk = plist_data(&spd_plist, plist_get(&spd_plist, "sk"), &kl);
			if (sk && kl && kl <= sizeof(out->sk)) {
				memcpy(out->sk, sk, kl);
				out->sk_len = (int)kl;
			}
			const uint8_t *cv = plist_data(&spd_plist, plist_get(&spd_plist, "c"), &kl);
			if (cv && kl) {
				fprintf(stderr, "gsa: spd carries c of %zu bytes (buffer %zu)\n", kl,
						sizeof(out->c));
				if (kl <= sizeof(out->c)) {
					memcpy(out->c, cv, kl);
					out->c_len = (int)kl;
				}
			}
			plist_free(&spd_plist);
		}
		memset(plain, 0, spd_len);
		free(plain);
	}
	snprintf(out->adsid, sizeof(out->adsid), "%s", adsid);
	snprintf(out->idms_token, sizeof(out->idms_token), "%s", idms);

	// The complete's whole answer, for the log: the code push's behaviour is
	// only diagnosable from what Apple actually says here.
	fprintf(stderr, "gsa< --- complete response ---\n");
	plist_dump_log(&reply, 0, 0);

	// The second-factor ask lives in Status.au -- the 2FA-pending answer
	// carries no spd or identity at all, and missing the ask here would
	// read as a signed-in session whose every field is empty.
	int au = resp_get(&reply, "au");
	if (au < 0) {
		int status = resp_get(&reply, "Status");
		au = status >= 0 ? plist_get_in(&reply, status, "au") : -1;
	}
	const char *au_str = au >= 0 ? plist_str(&reply, au) : NULL;

	if (au_str && strcmp(au_str, "trustedDeviceSecondaryAuth") == 0) {
		out->result = GSA_NEEDS_2FA_TOTP;
		fprintf(stderr, "gsa: the server asks for a trusted-device code\n");
		plist_free(&reply);
		return true;
	}
	if (au_str && strcmp(au_str, "secondaryAuth") == 0) {
		out->result = GSA_NEEDS_2FA_SMS;
		fprintf(stderr, "gsa: the server asks for an SMS code\n");
		plist_free(&reply);
		return true;
	}
	if (!out->adsid[0] || !out->idms_token[0]) {
		// A complete that neither asked for the second factor nor handed
		// over an identity is not a sign-in; treating it as one would save
		// an empty session and call it success.
		fprintf(stderr, "gsa: complete answered without an identity or a second factor\n");
		out->result = GSA_FAILED;
		snprintf(error, error_size, "gsa_no_identity");
		plist_free(&reply);
		return false;
	}
	out->result = GSA_OK;
	plist_free(&reply);
	return true;
}


bool gsa_login_recomplete(const gsa_anisette_t *anisette, const char *username,
						  gsa_login_t *out, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!out->has_srp || !out->session[0]) {
		snprintf(error, error_size, "gsa_recomplete_without_complete");
		out->result = GSA_FAILED;
		return false;
	}
	gsa_anisette_t gsa = gsa_anisette(anisette);
	anisette = &gsa;

	plistw_t w;
	plistw_init(&w);
	plistw_dict_begin(&w, NULL);
	plistw_dict_begin(&w, "Header");
	plistw_string(&w, "Version", "1.0.1");
	plistw_dict_end(&w);
	plistw_dict_begin(&w, "Request");
	plistw_data(&w, "M1", out->srp.m1, 32);
	plistw_string(&w, "c", out->session);
	anisette_to_plist(&w, anisette);
	plistw_string(&w, "o", "complete");
	plistw_string(&w, "u", username);
	plistw_dict_end(&w);
	plistw_dict_end(&w);

	plist_t reply;
	memset(&reply, 0, sizeof(reply));
	bool ok = gsa_post(anisette, GSA_ENDPOINT, w.buf, &reply, error, error_size,
					   out->cookies, sizeof(out->cookies));
	plistw_free(&w);
	if (!ok) {
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		return false;
	}

	// M2 verifies the server; the session is the one the first complete
	// opened, so its own M2 expectation answers here.
	size_t m2_len = 0;
	const uint8_t *m2 = plist_data(&reply, resp_get(&reply, "M2"), &m2_len);
	if (!m2 || m2_len != 32 || memcmp(m2, out->srp.m2, 32) != 0) {
		snprintf(error, error_size, "gsa_bad_m2");
		snprintf(out->error, sizeof(out->error), "%s", error);
		out->result = GSA_FAILED;
		plist_free(&reply);
		return false;
	}

	// the session's keys ride home in the spd, decoded under the extra-data
	// keys derived from the same session key
	size_t spd_len = 0;
	const uint8_t *spd = plist_data(&reply, resp_get(&reply, "spd"), &spd_len);
	uint8_t ek[32], eiv[32], *plain = NULL;
	if (spd && spd_len >= 32) {
		hmac_sha256(out->srp.key, 32, "extra data key:", ek);
		hmac_sha256(out->srp.key, 32, "extra data iv:", eiv);
		aes256_t aes;
		aes256_init(&aes, ek);
		plain = malloc(spd_len);
		if (plain) {
			aes256_cbc_decrypt(&aes, eiv, spd, spd_len, plain);
		}
	}

	char adsid[128] = "", idms[1024] = "";
	if (plain) {
		plist_t spd_plist;
		memset(&spd_plist, 0, sizeof(spd_plist));
		if (plist_parse((const char *)plain, spd_len, &spd_plist)) {
			fprintf(stderr, "gsa< --- recomplete spd decrypted ---\n");
			plist_dump_log(&spd_plist, 0, 0);
			int ad = plist_get(&spd_plist, "adsid");
			int gt = plist_get(&spd_plist, "GsIdmsToken");
			if (ad >= 0 && plist_str(&spd_plist, ad)) {
				snprintf(adsid, sizeof(adsid), "%s", plist_str(&spd_plist, ad));
			}
			if (gt >= 0 && plist_str(&spd_plist, gt)) {
				snprintf(idms, sizeof(idms), "%s", plist_str(&spd_plist, gt));
			}
			int pt = plist_get(&spd_plist, "PasswordToken");
			if (pt >= 0 && plist_str(&spd_plist, pt)) {
				snprintf(out->pt_token, sizeof(out->pt_token), "%s", plist_str(&spd_plist, pt));
			}
			size_t kl = 0;
			const uint8_t *sk = plist_data(&spd_plist, plist_get(&spd_plist, "sk"), &kl);
			if (sk && kl && kl <= sizeof(out->sk)) {
				memcpy(out->sk, sk, kl);
				out->sk_len = (int)kl;
			}
			const uint8_t *cv = plist_data(&spd_plist, plist_get(&spd_plist, "c"), &kl);
			if (cv && kl) {
				if (kl <= sizeof(out->c)) {
					memcpy(out->c, cv, kl);
					out->c_len = (int)kl;
				}
			}
			plist_free(&spd_plist);
		}
		memset(plain, 0, spd_len);
		free(plain);
	}
	snprintf(out->adsid, sizeof(out->adsid), "%s", adsid);
	snprintf(out->idms_token, sizeof(out->idms_token), "%s", idms);

	fprintf(stderr, "gsa: recomplete collected %zu bytes of cookies\n",
			strlen(out->cookies));

	// the second-factor ask can come again only if the validate never landed
	int au = resp_get(&reply, "au");
	if (au < 0) {
		int status = resp_get(&reply, "Status");
		au = status >= 0 ? plist_get_in(&reply, status, "au") : -1;
	}
	const char *au_str = au >= 0 ? plist_str(&reply, au) : NULL;
	if (au_str && strcmp(au_str, "trustedDeviceSecondaryAuth") == 0) {
		out->result = GSA_NEEDS_2FA_TOTP;
		plist_free(&reply);
		return true;
	}
	if (!out->adsid[0] || !out->idms_token[0]) {
		fprintf(stderr, "gsa: recomplete answered without an identity\n");
		out->result = GSA_FAILED;
		snprintf(error, error_size, "gsa_no_identity");
		plist_free(&reply);
		return false;
	}
	out->result = GSA_OK;
	plist_free(&reply);
	return true;
}

bool gsa_2fa_totp(const gsa_anisette_t *anisette, const gsa_login_t *login, const char *code,
				  char *error, size_t error_size, char *collect_cookies,
				  size_t collect_cookies_size) {
	(void)login;
	// GET GsService2/validate with the security-code and identity-token
	// headers, plus the anisette set the other GrandSlam calls carry: the
	// validate is what marks the identity as second-factor-passed, and it
	// reads the machine data like everything else.
	gsa_anisette_t gsa = gsa_anisette(anisette);
	anisette = &gsa;
	char anisette_h[2048] = "";
	for (int i = 0; anisette && i < anisette->count; i++) {
		size_t len = strlen(anisette_h);
		snprintf(anisette_h + len, sizeof(anisette_h) - len, "%s: %s\r\n",
				 anisette->kv[i].key, anisette->kv[i].value);
	}
	// the identity token is the adsid and the GsIdmsToken as one base64 pair.
	// The native pre-2FA validate carries no identity yet -- Apple's own
	// client asks with the security code and the machine data alone -- so
	// the token header is written only when the pair exists.
	char ident_pair[1280];
	snprintf(ident_pair, sizeof(ident_pair), "%s:%s", login->adsid, login->idms_token);
	bool have_ident = login->adsid[0] && login->idms_token[0];
	char ident_b64[1792];
	{
		static const char alphabet[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		size_t plen = strlen(ident_pair), o = 0;
		for (size_t i = 0; i + 2 < plen && o + 4 < sizeof(ident_b64); i += 3) {
			uint32_t v = ((uint32_t)(uint8_t)ident_pair[i] << 16) |
						 ((uint32_t)(uint8_t)ident_pair[i + 1] << 8) | (uint8_t)ident_pair[i + 2];
			ident_b64[o++] = alphabet[(v >> 18) & 63];
			ident_b64[o++] = alphabet[(v >> 12) & 63];
			ident_b64[o++] = alphabet[(v >> 6) & 63];
			ident_b64[o++] = alphabet[v & 63];
		}
		if (plen % 3 == 1 && o + 4 < sizeof(ident_b64)) {
			uint32_t v = (uint32_t)(uint8_t)ident_pair[plen - 1] << 16;
			ident_b64[o++] = alphabet[(v >> 18) & 63];
			ident_b64[o++] = alphabet[(v >> 12) & 63];
			ident_b64[o++] = '=';
			ident_b64[o++] = '=';
		} else if (plen % 3 == 2 && o + 4 < sizeof(ident_b64)) {
			uint32_t v = ((uint32_t)(uint8_t)ident_pair[plen - 2] << 16) |
						 ((uint32_t)(uint8_t)ident_pair[plen - 1] << 8);
			ident_b64[o++] = alphabet[(v >> 18) & 63];
			ident_b64[o++] = alphabet[(v >> 12) & 63];
			ident_b64[o++] = alphabet[(v >> 6) & 63];
			ident_b64[o++] = '=';
		}
		ident_b64[o] = '\0';
	}
	char extra[4096];
	if (have_ident) {
		snprintf(extra, sizeof(extra),
			 "Accept: text/x-xml-plist\r\n"
			 "security-code: %s\r\n"
			 "X-Apple-Identity-Token: %s\r\n"
			 "Accept-Language: en-us\r\n"
			 "Loc: en_US\r\n"
			 "%s",
			 code, ident_b64, anisette_h);
	} else {
		snprintf(extra, sizeof(extra),
			 "Accept: text/x-xml-plist\r\n"
			 "security-code: %s\r\n"
			 "Accept-Language: en-us\r\n"
			 "Loc: en_US\r\n"
			 "%s",
			 code, anisette_h);
	}
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "GET";
	req.extra_headers = extra;
	req.want_error_body = true;
	req.http_11 = true;
	req.user_agent = GSA_USER_AGENT;
	req.collect_cookies = collect_cookies;
	req.collect_cookies_size = collect_cookies_size;
	char *out = NULL;
	size_t out_len = 0;
	int status = 0;
	gsa_tls_guard_t tls_guard;
	gsa_tls_begin(&tls_guard);
	bool sent = http_request(GSA_VALIDATE_ENDPOINT, &req, &out, &out_len, 256 * 1024, 30,
							 &status);
	gsa_tls_end(&tls_guard);
	if (!sent) {
		const char *why = http_last_error();
		snprintf(error, error_size, "gsa_2fa_%d%s%s", status, why ? " " : "",
				 why ? why : "");
		return false;
	}
	fprintf(stderr, "gsa: validate collected %zu bytes of cookies\n",
			collect_cookies && collect_cookies[0] ? strlen(collect_cookies) : 0);
	bool ok = status == 200;
	plist_t reply;
	memset(&reply, 0, sizeof(reply));
	if (ok && plist_parse(out, out_len, &reply)) {
		fprintf(stderr, "gsa< --- validate response (status %d) ---\n", status);
		plist_dump_log(&reply, 0, 0);
		ok = check_error(&reply, error, error_size);
		plist_free(&reply);
	} else if (!ok) {
		snprintf(error, error_size, "gsa_2fa_%d", status);
	} else {
		snprintf(error, error_size, "gsa_bad_plist");
		ok = false;
	}
	free(out);
	return ok;
}

// ---------------------------------------------------------------------------
// the app tokens: what an Apple service asks for under the session's name
// ---------------------------------------------------------------------------

// HMAC over bytes, the checksum the apptokens request signs with.
static void hmac_bytes(const uint8_t *key, size_t key_len, const uint8_t *msg, size_t msg_len,
					   uint8_t out[32]) {
	uint8_t kip[64], kop[64], inner[32];
	memset(kip, 0, sizeof(kip));
	memcpy(kip, key, key_len > 64 ? 64 : key_len);
	for (int i = 0; i < 64; i++) {
		kop[i] = kip[i] ^ 0x5c;
		kip[i] ^= 0x36;
	}
	sha256_ctx c;
	sha256_init(&c);
	sha256_update(&c, kip, 64);
	sha256_update(&c, msg, msg_len);
	sha256_final_raw(&c, inner);
	sha256_init(&c);
	sha256_update(&c, kop, 64);
	sha256_update(&c, inner, 32);
	sha256_final_raw(&c, out);
	memset(kip, 0, sizeof(kip));
	memset(kop, 0, sizeof(kop));
}

bool gsa_app_token(const gsa_anisette_t *anisette, const gsa_login_t *login,
				   const char *app_name, char *out, size_t out_size, char *error,
				   size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (out && out_size) {
		out[0] = '\0';
	}
	if (!anisette || !login || !app_name || !app_name[0] || !out || !out_size) {
		snprintf(error, error_size, "gsa_bad_args");
		return false;
	}
	if (!login->adsid[0] || !login->idms_token[0] || login->sk_len <= 0 || login->c_len <= 0) {
		snprintf(error, error_size, "gsa_no_session");
		return false;
	}
	gsa_anisette_t gsa = gsa_anisette(anisette);
	anisette = &gsa;
	// checksum = HMAC-SHA256(sk, "apptokens" | adsid | app_name)
	size_t msg_len = strlen("apptokens") + strlen(login->adsid) + strlen(app_name);
	uint8_t *msg = malloc(msg_len);
	if (!msg) {
		snprintf(error, error_size, "gsa_memory");
		return false;
	}
	size_t off = 0;
	memcpy(msg + off, "apptokens", 9);
	off += 9;
	memcpy(msg + off, login->adsid, strlen(login->adsid));
	off += strlen(login->adsid);
	memcpy(msg + off, app_name, strlen(app_name));
	uint8_t checksum[32];
	hmac_bytes(login->sk, (size_t)login->sk_len, msg, msg_len, checksum);
	memset(msg, 0, msg_len);
	free(msg);

	plistw_t w;
	plistw_init(&w);
	plistw_dict_begin(&w, NULL);
	plistw_dict_begin(&w, "Header");
	plistw_string(&w, "Version", "1.0.1");
	plistw_dict_end(&w);
	plistw_dict_begin(&w, "Request");
	anisette_to_plist(&w, anisette);
	plistw_array_begin(&w, "app");
	plistw_string(&w, NULL, app_name);
	plistw_array_end(&w);
	plistw_data(&w, "c", login->c, (size_t)login->c_len);
	plistw_string(&w, "operation", "apptokens");
	plistw_string(&w, "t", login->idms_token);
	plistw_string(&w, "u", login->adsid);
	plistw_data(&w, "checksum", checksum, sizeof(checksum));
	plistw_dict_end(&w);
	plistw_dict_end(&w);

	plist_t reply;
	memset(&reply, 0, sizeof(reply));
	if (!gsa_post(anisette, GSA_ENDPOINT, w.buf, &reply, error, error_size, NULL, 0)) {
		plistw_free(&w);
		return false;
	}
	plistw_free(&w);

	// The answer carries the tokens under the app's own name; the shape is
	// nested enough that anything unexpected fails honestly rather than
	// handing back a half-read token.
	int app_node = plist_get_in(&reply, plist_get(&reply, "appTokens"), app_name);
	if (app_node < 0) {
		// some answers carry the token directly under the app's name
		app_node = plist_get(&reply, app_name);
	}
	bool ok = false;
	if (app_node >= 0) {
		int tok = plist_get_in(&reply, app_node, "token");
		if (tok < 0) {
			tok = plist_get_in(&reply, app_node, "PT");
		}
		if (tok >= 0 && plist_str(&reply, tok)) {
			snprintf(out, out_size, "%s", plist_str(&reply, tok));
			ok = out[0] != '\0';
		}
	}
	if (!ok && !error[0]) {
		snprintf(error, error_size, "gsa_app_token_missing");
	}
	plist_free(&reply);
	return ok;
}

// ---------------------------------------------------------------------------
// the media API's own two tokens, minted natively
// ---------------------------------------------------------------------------
//
// The Android client reaches the catalog through two plain HTTPS calls that
// ride the login's cookie jar: sf-api-token-service hands out the developer
// ("media API") JWT, and MZPlay's createMusicToken asserts it into the
// per-account music user token. The wrapper ran both inside the Android
// libraries' request context; the requests themselves are ordinary HTTP the
// player's own stack speaks.
bool gsa_media_tokens(const gsa_anisette_t *anisette, const char *cookies,
					  const char *guid, char *dev, size_t dev_size, char *mus,
					  size_t mus_size, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!cookies || !guid || !guid[0] || !dev || !mus) {
		snprintf(error, error_size, "gsa_media_bad_args");
		return false;
	}
	dev[0] = mus[0] = '\0';

	// the request context's own headers: the login's cookie jar, the device
	// id, and the anisette set the OTP rides in
	char anisette_h[2048] = "";
	for (int i = 0; anisette && i < anisette->count; i++) {
		size_t len = strlen(anisette_h);
		snprintf(anisette_h + len, sizeof(anisette_h) - len, "%s: %s\r\n",
				 anisette->kv[i].key, anisette->kv[i].value);
	}

	char headers[6144];
	snprintf(headers, sizeof(headers),
			 "Cookie: %s\r\n"
			 "guid: %s\r\n"
			 "Accept: */*\r\n"
			 "%s",
			 cookies, guid, anisette_h);

	char *body = NULL;
	size_t len = 0;
	int status = 0;
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.extra_headers = headers;
	req.want_error_body = true;
	req.allow_empty_body = true;
	req.http_11 = true;
	req.user_agent = anisette && anisette->user_agent[0] ? anisette->user_agent : GSA_USER_AGENT;
	if (!http_request("https://sf-api-token-service.itunes.apple.com/apiToken?clientId=musicAndroid&version=1",
					  &req, &body, &len, 256 * 1024, 20, &status) ||
		status != 200) {
		fprintf(stderr, "gsa< apiToken said %d: %.300s\n", status, body ? body : "");
		snprintf(error, error_size, "gsa_media_dev_%d", status);
		free(body);
		return false;
	}
	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "gsa_media_bad_json");
		return false;
	}
	json_obj_str(&doc, json_root(&doc), "token", dev, dev_size);
	json_free(&doc);
	free(body);
	if (!dev[0]) {
		snprintf(error, error_size, "gsa_media_no_dev");
		return false;
	}
	fprintf(stderr, "gsa: media dev token acquired (%zu bytes)\n", strlen(dev));

	// the per-account token, asserted against the developer token
	char post[2560];
	snprintf(post, sizeof(post), "guid=%s&assertion=%s", guid, dev);
	char post_headers[8192];
	snprintf(post_headers, sizeof(post_headers),
			 "Cookie: %s\r\n"
			 "guid: %s\r\n"
			 "Content-Type: application/x-www-form-urlencoded\r\n"
			 "Accept: */*\r\n"
			 "%s",
			 cookies, guid, anisette_h);

	body = NULL;
	len = 0;
	status = 0;
	memset(&req, 0, sizeof(req));
	req.method = "POST";
	req.extra_headers = post_headers;
	req.body = post;
	req.body_len = strlen(post);
	req.want_error_body = true;
	req.allow_empty_body = true;
	req.http_11 = true;
	req.user_agent = anisette && anisette->user_agent[0] ? anisette->user_agent : GSA_USER_AGENT;
	if (!http_request("https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/createMusicToken",
					  &req, &body, &len, 256 * 1024, 20, &status) ||
		status != 200) {
		snprintf(error, error_size, "gsa_media_mus_%d", status);
		free(body);
		return false;
	}
	if (!json_parse(body, &doc)) {
		free(body);
		snprintf(error, error_size, "gsa_media_bad_json");
		return false;
	}
	json_obj_str(&doc, json_root(&doc), "musicToken", mus, mus_size);
	json_free(&doc);
	free(body);
	if (!mus[0]) {
		snprintf(error, error_size, "gsa_media_no_mus");
		return false;
	}
	fprintf(stderr, "gsa: media music token acquired (%zu bytes)\n", strlen(mus));
	return true;
}

// The debug walker: the whole answer's shape to the log, strings trimmed and
// data sized -- the ground truth the next diagnosis needs.
static void plist_dump_log(const plist_t *p, int node, int depth) {
	if (node < 0 || node >= p->count || depth > 6) {
		return;
	}
	for (int i = 0; i < p->count; i++) {
		if (p->nodes[i].parent != node) {
			continue;
		}
		char line[256];
		const char *key = p->nodes[i].key ? p->nodes[i].key : "(root)";
		switch (p->nodes[i].kind) {
		case PLIST_DICT:
			snprintf(line, sizeof(line), "%*s%s: dict", depth * 2, "", key);
			fprintf(stderr, "gsa< %s\n", line);
			plist_dump_log(p, i, depth + 1);
			break;
		case PLIST_ARRAY:
			snprintf(line, sizeof(line), "%*s%s: array(%d)", depth * 2, "", key, p->count);
			fprintf(stderr, "gsa< %s\n", line);
			plist_dump_log(p, i, depth + 1);
			break;
		case PLIST_STRING:
			snprintf(line, sizeof(line), "%*s%s: %.64s", depth * 2, "", key,
					 p->nodes[i].str ? p->nodes[i].str : "");
			fprintf(stderr, "gsa< %s\n", line);
			break;
		case PLIST_INT:
			snprintf(line, sizeof(line), "%*s%s: %lld", depth * 2, "", key, p->nodes[i].i);
			fprintf(stderr, "gsa< %s\n", line);
			break;
		case PLIST_DATA:
			snprintf(line, sizeof(line), "%*s%s: data %zu bytes", depth * 2, "", key,
					 p->nodes[i].data_len);
			fprintf(stderr, "gsa< %s\n", line);
			break;
		}
	}
}

// The second-factor code push: the /auth/verify/trusteddevice hop the real
// clients call once the SRP login answers with the second-factor ask.
// Without it Apple never pushes the code -- the login just sits pending.
bool gsa_2fa_request_code(const gsa_anisette_t *anisette, const char *adsid,
						  const char *idms, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!anisette || !adsid[0] || !idms[0]) {
		snprintf(error, error_size, "gsa_2fa_req_bad_args");
		return false;
	}
	char anisette_h[2048] = "";
	for (int i = 0; i < anisette->count; i++) {
		size_t len = strlen(anisette_h);
		snprintf(anisette_h + len, sizeof(anisette_h) - len, "%s: %s\r\n",
				 anisette->kv[i].key, anisette->kv[i].value);
	}
	// the identity token: base64(dsid ":" idms) -- the adsid plays the dsid
	char ident_pair[1280];
	snprintf(ident_pair, sizeof(ident_pair), "%s:%s", adsid, idms);
	char ident_b64[1792];
	{
		static const char alphabet[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		size_t plen = strlen(ident_pair), o = 0;
		for (size_t i = 0; i + 2 < plen && o + 4 < sizeof(ident_b64); i += 3) {
			uint32_t v = ((uint32_t)(uint8_t)ident_pair[i] << 16) |
						 ((uint32_t)(uint8_t)ident_pair[i + 1] << 8) | (uint8_t)ident_pair[i + 2];
			ident_b64[o++] = alphabet[(v >> 18) & 63];
			ident_b64[o++] = alphabet[(v >> 12) & 63];
			ident_b64[o++] = alphabet[(v >> 6) & 63];
			ident_b64[o++] = alphabet[v & 63];
		}
		if (plen % 3 == 1 && o + 4 < sizeof(ident_b64)) {
			uint32_t v = (uint32_t)(uint8_t)ident_pair[plen - 1] << 16;
			ident_b64[o++] = alphabet[(v >> 18) & 63];
			ident_b64[o++] = alphabet[(v >> 12) & 63];
			ident_b64[o++] = '=';
			ident_b64[o++] = '=';
		} else if (plen % 3 == 2 && o + 4 < sizeof(ident_b64)) {
			uint32_t v = ((uint32_t)(uint8_t)ident_pair[plen - 2] << 16) |
						 ((uint32_t)(uint8_t)ident_pair[plen - 1] << 8);
			ident_b64[o++] = alphabet[(v >> 18) & 63];
			ident_b64[o++] = alphabet[(v >> 6) & 63];
			ident_b64[o++] = '=';
			ident_b64[o] = '\0';
		}
		ident_b64[o] = '\0';
	}
	// the device-date header the hop carries: local time with the zone offset
	char date_header[96] = "";
	{
		time_t t = time(NULL);
		struct tm tm;
		localtime_r(&t, &tm);
		char ds[64];
		strftime(ds, sizeof(ds), "%FT%T%z", &tm);
		snprintf(date_header, sizeof(date_header), "X-Apple-I-Client-Time: %s\r\n", ds);
	}
	char headers[6144];
	snprintf(headers, sizeof(headers),
			 "Content-Type: text/x-xml-plist\r\n"
			 "User-Agent: Xcode\r\n"
			 "Accept: text/x-xml-plist\r\n"
			 "Accept-Language: en-us\r\n"
			 "X-Apple-App-Info: com.apple.gs.xcode.auth\r\n"
			 "X-Xcode-Version: 11.2 (11B41)\r\n"
			 "X-Apple-Identity-Token: %s\r\n"
			 "%s" // anisette (MD, MD-M, MD-LU, MD-RINFO, Device-Id, Client-Info, Locale, TimeZone)
			 "%s",
			 ident_b64, anisette_h, date_header);

	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.http_11 = true;
	req.user_agent = "Xcode";
	req.extra_headers = headers;
	req.allow_empty_body = true;
	req.want_error_body = true;
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	gsa_tls_guard_t tls_guard;
	gsa_tls_begin(&tls_guard);
	bool sent = http_request("https://gsa.apple.com/auth/verify/trusteddevice", &req, &body,
							 &len, 256 * 1024, 30, &status);
	gsa_tls_end(&tls_guard);
	if (!sent) {
		const char *why = http_last_error();
		snprintf(error, error_size, "gsa_2fa_req_%d%s%s", status, why ? " " : "", why ? why : "");
		free(body);
		return false;
	}
	// The answer's own Status names the outcome: a 200 with ec 0 means the
	// code is on its way to the trusted devices.
	plist_t reply;
	memset(&reply, 0, sizeof(reply));
	bool ok = plist_parse(body, len, &reply);
	if (ok) {
		fprintf(stderr, "gsa< --- code-push response ---\n");
		plist_dump_log(&reply, 0, 0);
		ok = check_error(&reply, error, error_size);
		plist_free(&reply);
	} else {
		// a non-plist answer (an HTML interstitial, a bare 401) -- the log
		// keeps the head for diagnosis
		fprintf(stderr, "gsa< code-push non-plist (status %d): %.80s\n", status,
				body ? body : "");
		snprintf(error, error_size, "gsa_2fa_req_%d", status);
	}
	free(body);
	if (ok) {
		fprintf(stderr, "gsa: the second-factor code was pushed to the trusted devices\n");
	}
	return ok;
}
