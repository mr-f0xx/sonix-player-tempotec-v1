#include "ampstore.h"
#include "ampstore_tables.h"
#include "ampfairplay.h"

#include "src/system/core/base64.h"
#include "src/system/core/json.h"
#include "src/system/core/sha1.h"
#include "src/system/core/sha256.h"
#include "src/system/net/http.h"
#include "src/system/account/bignum.h"
#include "src/system/account/plistxml.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// small utilities
// ---------------------------------------------------------------------------

static uint32_t be32_load(const uint8_t *p) {
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void be32_store(uint8_t *p, uint32_t v) {
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static void be64_store(uint8_t *p, uint64_t v) {
	for (int i = 0; i < 8; i++) {
		p[i] = (uint8_t)(v >> (56 - i * 8));
	}
}

static uint32_t rotr32(uint32_t v, unsigned n) {
	n &= 31u;
	return n ? ((v >> n) | (v << (32 - n))) : v;
}

static bool random_bytes(uint8_t *out, size_t len) {
	FILE *f = fopen("/dev/urandom", "rb");
	if (!f) {
		return false;
	}
	size_t got = fread(out, 1, len, f);
	fclose(f);
	return got == len;
}

static void hex_encode(const uint8_t *in, size_t len, char *out, size_t out_size) {
	size_t o = 0;
	for (size_t i = 0; i < len && o + 2 < out_size; i++) {
		o += (size_t)snprintf(out + o, out_size - o, "%02x", in[i]);
	}
	if (out_size) {
		out[o] = '\0';
	}
}

static int hex_val(char ch) {
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	if (ch >= 'a' && ch <= 'f') {
		return ch - 'a' + 10;
	}
	if (ch >= 'A' && ch <= 'F') {
		return ch - 'A' + 10;
	}
	return -1;
}

static bool hex_decode(const char *in, size_t in_len, uint8_t *out, size_t out_size,
					   size_t *out_len) {
	if (in_len % 2 != 0) {
		return false;
	}
	size_t n = 0;
	for (size_t i = 0; i < in_len; i += 2) {
		int hi = hex_val(in[i]), lo = hex_val(in[i + 1]);
		if (hi < 0 || lo < 0 || n >= out_size) {
			return false;
		}
		out[n++] = (uint8_t)((hi << 4) | lo);
	}
	if (out_len) {
		*out_len = n;
	}
	return true;
}

static char *b64_encode_alloc(const uint8_t *in, size_t len) {
	static const char alphabet[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t out_len = ((len + 2) / 3) * 4;
	char *out = malloc(out_len + 1);
	if (!out) {
		return NULL;
	}
	size_t o = 0;
	for (size_t i = 0; i < len; i += 3) {
		uint32_t v = (uint32_t)in[i] << 16;
		if (i + 1 < len) {
			v |= (uint32_t)in[i + 1] << 8;
		}
		if (i + 2 < len) {
			v |= in[i + 2];
		}
		out[o++] = alphabet[(v >> 18) & 63];
		out[o++] = alphabet[(v >> 12) & 63];
		out[o++] = i + 1 < len ? alphabet[(v >> 6) & 63] : '=';
		out[o++] = i + 2 < len ? alphabet[v & 63] : '=';
	}
	out[o] = '\0';
	return out;
}

static bool b64_decode_into(const char *text, uint8_t *out, size_t out_size, size_t *out_len) {
	size_t len = strlen(text);
	uint8_t *dec = base64_decode(text, len, out_size, out_len);
	if (!dec) {
		return false;
	}
	memcpy(out, dec, *out_len);
	free(dec);
	return true;
}

static void aes_enc_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
	memcpy(out, in, 16);
	ampfairplay_aes128_encrypt_block(key, out);
}

static void aes_dec_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
	memcpy(out, in, 16);
	ampfairplay_aes128_decrypt_block(key, out);
}

// ---------------------------------------------------------------------------
// RSA public operation (65537) for the SAP setup handshake
// ---------------------------------------------------------------------------

static bool rsa_public_mod(const uint8_t em[256], const uint8_t mod[256], uint8_t out[256]) {
	bn_t n, a, r, e, am, res;
	bnmont_t mont;
	bn_from_bytes_be(&n, mod, 256);
	bn_from_bytes_be(&a, em, 256);
	bn_mod(&r, &a, &n);
	if (!bn_is_zero(&n) && bn_cmp(&n, &r) <= 0) {
		return false;
	}
	bnmont_init(&mont, &n);
	bn_to_mont(&am, &r, &mont);
	bn_from_u32(&e, 65537);
	bn_mont_exp(&res, &am, &e, &mont);
	bn_from_mont(&r, &res, &mont);
	bn_to_bytes_be(&r, out, 256);
	return true;
}

// ---------------------------------------------------------------------------
// SAP handshake and X-Apple-ActionSignature
// ---------------------------------------------------------------------------

#define SAP_PKT_LEN 354
#define SAP_REPLY_LEN 1428
#define SAP_MATERIAL_LEN 1248
#define SAP_TICKET_OFFSET 1269
#define SAP_PROFILE_CERT_LEN 256

typedef struct {
	uint8_t loader[16];
	uint8_t setup_nonce[16];
	uint8_t profile_info[33];
	uint8_t profile_len;
	uint8_t profile_cert[256];
	uint8_t device_type;
	uint8_t mac_key[16];
	uint8_t blob[464];
	size_t blob_len;
} sap_session_t;

static uint8_t g_sap_decoder_ready;
static void sap_ensure_tables(void) {
	if (!g_sap_decoder_ready) {
		ampstore_tables_init();
		g_sap_decoder_ready = 1;
	}
}

static void mgf1_sha1(const uint8_t *seed, size_t seed_len, uint8_t *mask, size_t mask_len) {
	size_t off = 0;
	uint32_t counter = 0;
	while (off < mask_len) {
		uint8_t buf[4] = {
			(uint8_t)(counter >> 24), (uint8_t)(counter >> 16),
			(uint8_t)(counter >> 8), (uint8_t)counter,
		};
		size_t total = seed_len + 4;
		uint8_t *tmp = malloc(total);
		if (!tmp) {
			return;
		}
		memcpy(tmp, seed, seed_len);
		memcpy(tmp + seed_len, buf, 4);
		uint8_t digest[20];
		sha1(tmp, total, digest);
		free(tmp);
		size_t take = mask_len - off < 20 ? mask_len - off : 20;
		memcpy(mask + off, digest, take);
		off += take;
		counter++;
	}
}

static bool sap_encode_initial_oaep(const uint8_t msg[36], const uint8_t seed[20],
									uint8_t out[256]) {
	uint8_t db[235];
	memset(db, 0, sizeof(db));
	uint8_t lhash[20];
	sha1("", 0, lhash);
	memcpy(db, lhash, 20);
	size_t ps = sizeof(db) - 20 - 1 - 36;
	db[20 + ps] = 0x01;
	memcpy(db + 20 + ps + 1, msg, 36);

	uint8_t db_mask[235], seed_mask[20];
	mgf1_sha1(seed, 20, db_mask, sizeof(db_mask));
	for (size_t i = 0; i < sizeof(db); i++) {
		db[i] ^= db_mask[i];
	}
	mgf1_sha1(db, sizeof(db), seed_mask, sizeof(seed_mask));
	memset(out, 0, 256);
	for (size_t i = 0; i < 20; i++) {
		out[1 + i] = (uint8_t)(seed[i] ^ seed_mask[i]);
	}
	memcpy(out + 21, db, sizeof(db));
	return true;
}

static bool sap_parse_cert_container(const uint8_t *data, size_t len, uint8_t mod[256],
									 uint8_t key_id[8], uint8_t leaf_der[4096], size_t *leaf_len) {
	if (len < 6 || data[0] != 1) {
		return false;
	}
	int count = data[1];
	if (count <= 0 || count > 8) {
		return false;
	}
	size_t off = 2;
	const uint8_t *leaf = NULL;
	size_t leaf_n = 0;
	for (int i = 0; i < count; i++) {
		if (len - off < 4) {
			return false;
		}
		size_t n = be32_load(data + off);
		off += 4;
		if (n == 0 || n > len - off) {
			return false;
		}
		leaf = data + off;
		leaf_n = n;
		off += n;
	}
	if (!leaf || leaf_n < 4 || leaf_n > 4096) {
		return false;
	}

	// Minimal DER walk: Certificate -> tbsCertificate -> serialNumber and
	// subjectPublicKeyInfo with an RSA-2048/65537 public key.
	const uint8_t *p = leaf, *end = leaf + leaf_n;
		if (*p++ != 0x30) {
		return false;
	}
	// outer length
	if (p >= end) {
		return false;
	}
	if (*p & 0x80) {
		size_t n = *p++ & 0x7f;
		if (n == 0 || n > 4 || (size_t)(end - p) < n) {
			return false;
		}
		p += n;
	} else {
		p++;
	}
	if (p >= end || *p++ != 0x30) {
		return false;
	}
	if (p >= end) {
		return false;
	}
	if (*p & 0x80) {
		size_t n = *p++ & 0x7f;
		if (n == 0 || n > 4 || (size_t)(end - p) < n) {
			return false;
		}
		p += n;
	} else {
		p++;
	}
	if (p < end && *p == 0xA0) { // explicit version
		p++;
		if (p >= end) {
			return false;
		}
		size_t n = 0;
		if (*p & 0x80) {
			size_t k = *p++ & 0x7f;
			if (k == 0 || k > 4 || (size_t)(end - p) < k) {
				return false;
			}
			for (size_t i = 0; i < k; i++) {
				n = (n << 8) | *p++;
			}
		} else {
			n = *p++;
		}
		if (n > (size_t)(end - p)) {
			return false;
		}
		p += n;
	}
	if (p >= end || *p++ != 0x02) { // serialNumber INTEGER
		return false;
	}
	if (p >= end) {
		return false;
	}
	size_t serial_len = *p++;
	if (serial_len & 0x80) {
		size_t k = serial_len & 0x7f;
		if (k == 0 || k > 2 || (size_t)(end - p) < k) {
			return false;
		}
		serial_len = 0;
		for (size_t i = 0; i < k; i++) {
			serial_len = (serial_len << 8) | *p++;
		}
	}
	if (serial_len > (size_t)(end - p)) {
		return false;
	}
	const uint8_t *serial_start = p;
	const uint8_t *serial = p;
	size_t slen = serial_len;
	if (slen && serial[0] == 0 && slen > 1) {
		serial++;
		slen--;
	}
	memset(key_id, 0, 8);
	if (slen >= 8) {
		memcpy(key_id, serial, 8);
	} else if (slen > 0) {
		memcpy(key_id + (8 - slen), serial, slen);
	}
	p = serial_start + serial_len;
	// Skip signature AlgorithmIdentifier, issuer, validity, subject: 4 TLVs.
	for (int skip = 0; skip < 4; skip++) {
		if (p >= end || (*p != 0x30 && *p != 0x31)) {
			return false;
		}
		p++;
		if (p >= end) {
			return false;
		}
		size_t n = 0;
		if (*p & 0x80) {
			size_t k = *p++ & 0x7f;
			if (k == 0 || k > 4 || (size_t)(end - p) < k) {
				return false;
			}
			for (size_t i = 0; i < k; i++) {
				n = (n << 8) | *p++;
			}
		} else {
			n = *p++;
		}
		if (n > (size_t)(end - p)) {
			return false;
		}
		p += n;
	}
	// subjectPublicKeyInfo SEQUENCE
	if (p >= end || *p++ != 0x30) {
		return false;
	}
	if (p >= end) {
		return false;
	}
	if (*p & 0x80) {
		size_t k = *p++ & 0x7f;
		if (k == 0 || k > 4 || (size_t)(end - p) < k) {
			return false;
		}
		p += k;
	} else {
		p++;
	}
	// algorithm identifier SEQUENCE
	if (p >= end || *p++ != 0x30) {
		return false;
	}
	if (p >= end) {
		return false;
	}
	size_t alg_n;
	if (*p & 0x80) {
		size_t k = *p++ & 0x7f;
		if (k == 0 || k > 4 || (size_t)(end - p) < k) {
			return false;
		}
		alg_n = 0;
		for (size_t i = 0; i < k; i++) {
			alg_n = (alg_n << 8) | *p++;
		}
	} else {
		alg_n = *p++;
	}
	if (alg_n > (size_t)(end - p)) {
		return false;
	}
	p += alg_n;
	// BIT STRING
	if (p >= end || *p++ != 0x03) {
		return false;
	}
	if (p >= end) {
		return false;
	}
	size_t bit_n;
	if (*p & 0x80) {
		size_t k = *p++ & 0x7f;
		if (k == 0 || k > 4 || (size_t)(end - p) < k) {
			return false;
		}
		bit_n = 0;
		for (size_t i = 0; i < k; i++) {
			bit_n = (bit_n << 8) | *p++;
		}
	} else {
		bit_n = *p++;
	}
	if (bit_n > (size_t)(end - p) || bit_n < 2 || p[0] != 0) {
		return false;
	}
	p++;
	bit_n--;
	if (p >= end || *p++ != 0x30) { // RSAPublicKey
		return false;
	}
	if (p >= end) {
		return false;
	}
	if (*p & 0x80) {
		size_t k = *p++ & 0x7f;
		if (k == 0 || k > 4 || (size_t)(end - p) < k) {
			return false;
		}
		p += k;
	} else {
		p++;
	}
	if (p >= end || *p++ != 0x02) { // modulus INTEGER
		return false;
	}
	if (p >= end) {
		return false;
	}
	size_t mod_n;
	if (*p & 0x80) {
		size_t k = *p++ & 0x7f;
		if (k == 0 || k > 4 || (size_t)(end - p) < k) {
			return false;
		}
		mod_n = 0;
		for (size_t i = 0; i < k; i++) {
			mod_n = (mod_n << 8) | *p++;
		}
	} else {
		mod_n = *p++;
	}
	if (mod_n > (size_t)(end - p) || mod_n < 256) {
		return false;
	}
	const uint8_t *mptr = p;
	if (mod_n == 257 && mptr[0] == 0) {
		mptr++;
		mod_n--;
	}
	if (mod_n != 256) {
		return false;
	}
	memcpy(mod, mptr, 256);
	p += (size_t)(mptr + 256 - p);
	if (p >= end || *p++ != 0x02) { // exponent
		return false;
	}
	if (p >= end) {
		return false;
	}
	size_t exp_n = *p++;
	if (exp_n > (size_t)(end - p) || exp_n == 0 || exp_n > 4) {
		return false;
	}
	uint32_t exp = 0;
	for (size_t i = 0; i < exp_n; i++) {
		exp = (exp << 8) | p[i];
	}
	if (exp != 65537) {
		return false;
	}
	if (leaf_len && leaf_der) {
		// keep a copy for the session blob
		if (leaf_n > 4096) {
			return false;
		}
		memcpy(leaf_der, leaf, leaf_n);
		*leaf_len = leaf_n;
	}
	return true;
}

static bool sap_session_init(const uint8_t *cert_container, size_t cert_len,
							 uint8_t device_type, sap_session_t *s, uint8_t request[SAP_PKT_LEN]) {
	sap_ensure_tables();
	memset(s, 0, sizeof(*s));
	if (device_type == 0) {
		device_type = 66;
	}
	s->device_type = device_type;
	uint8_t mod[256], key_id[8], leaf[4096];
	size_t leaf_n = 0;
	if (!sap_parse_cert_container(cert_container, cert_len, mod, key_id, leaf, &leaf_n)) {
		return false;
	}
	(void)leaf;
	(void)leaf_n;
	uint8_t initial[104], profile[33], cert_entropy[16];
	if (!random_bytes(initial, sizeof(initial)) || !random_bytes(profile, sizeof(profile)) ||
		!random_bytes(cert_entropy, sizeof(cert_entropy))) {
		return false;
	}
	for (size_t i = 0; i < sizeof(cert_entropy); i++) {
		while (cert_entropy[i] == 0) {
			if (!random_bytes(&cert_entropy[i], 1)) {
				return false;
			}
		}
	}
	uint8_t loader[16], setup_nonce[16];
	memcpy(loader, initial + 56, 16);
	memcpy(setup_nonce, initial + 72, 16);
	size_t prof_len = 16 + (profile[32] % 17);
	memcpy(s->loader, loader, 16);
	memcpy(s->setup_nonce, setup_nonce, 16);
	memcpy(s->profile_info, profile, prof_len);
	s->profile_len = (uint8_t)prof_len;
	static const uint8_t pat[3] = {0xab, 0xcd, 0xef};
	for (size_t i = 0; i < sizeof(s->profile_cert); i++) {
		s->profile_cert[i] = pat[i % 3];
	}

	uint8_t oaep[256];
	sap_encode_initial_oaep(initial, initial + 36, oaep);
	uint8_t rsa_blk[256];
	if (!rsa_public_mod(oaep, mod, rsa_blk)) {
		return false;
	}
	// encryptInitialPayload(loader, setupNonce, padding[11], transportKey=initial[0:16], iv=initial[88:104], deviceType=66)
	uint8_t pt[48];
	pt[0] = 2;
	be32_store(pt + 1, device_type);
	memcpy(pt + 5, loader, 16);
	memcpy(pt + 21, setup_nonce, 16);
	memcpy(pt + 37, sapPayloadPadding, 11);
	uint8_t prev[16];
	memcpy(prev, initial + 88, 16);
	uint8_t ct[48];
	for (size_t off = 0; off < 48; off += 16) {
		uint8_t blk[16];
		for (size_t i = 0; i < 16; i++) {
			blk[i] = (uint8_t)(pt[off + i] ^ prev[i]);
		}
		aes_enc_block(initial, blk, ct + off);
		memcpy(prev, ct + off, 16);
	}
	memset(request, 0, SAP_PKT_LEN);
	request[0] = 1;
	request[1] = 8;
	memcpy(request + 2, key_id, 8);
	memcpy(request + 10, rsa_blk, 256);
	memcpy(request + 266, initial + 88, 16);
	request[285] = 48;
	memcpy(request + 286, ct, 48);
	// HMAC-SHA1(authKey=initial[16:36], encrypted=ct)
	{
		uint8_t key[20];
		memcpy(key, initial + 16, 20);
		uint8_t pad[64];
		memset(pad, 0x36, 64);
		for (int i = 0; i < 20; i++) {
			pad[i] ^= key[i];
		}
		uint8_t inner[20];
		uint8_t buf[64 + 48];
		memcpy(buf, pad, 64);
		memcpy(buf + 64, ct, 48);
		sha1(buf, sizeof(buf), inner);
		memset(pad, 0x5c, 64);
		for (int i = 0; i < 20; i++) {
			pad[i] ^= key[i];
		}
		memcpy(buf, pad, 64);
		memcpy(buf + 64, inner, 20);
		sha1(buf, 84, request + 334);
	}
	return true;
}

typedef struct {
	uint8_t first, second, third, fourth;
} key_stream_state_t;

static uint8_t sap_decode_ks_byte(key_stream_state_t *st, uint8_t val) {
	uint32_t a = st->first, b = st->second, c = st->third, d = st->fourth;
	uint32_t mixed = a + (uint32_t)val * sapKeyStreamCoeffs[0] + sapKeyStreamCoeffs[1];
	uint32_t reduced = mixed ^ (mixed % 257u);
	uint32_t combined = reduced + b - c;
	uint32_t fb = (combined ^ d) + sapKeyStreamCoeffs[2];
	uint32_t first = (b + fb + c - (d ^ fb)) ^ sapKeyStreamCoeffs[3];
	uint8_t out = (uint8_t)(val ^ (uint8_t)a);
	st->first = (uint8_t)first;
	st->second = (uint8_t)((b + fb) ^ first);
	st->third = (uint8_t)((c ^ fb) - first);
	st->fourth = (uint8_t)((d ^ fb) - first);
	return out;
}

static void sap_decode_key_material(const uint8_t data[SAP_MATERIAL_LEN],
									const uint8_t loader[16], const uint8_t iv[16],
									uint8_t logical[SAP_MATERIAL_LEN]) {
	key_stream_state_t init = {
		(uint8_t)sapInitialKeyStream[0], (uint8_t)sapInitialKeyStream[1],
		(uint8_t)sapInitialKeyStream[2], (uint8_t)sapInitialKeyStream[3],
	};
	key_stream_state_t st = init;
	uint8_t staged[SAP_MATERIAL_LEN];
	for (size_t i = 0; i < SAP_MATERIAL_LEN; i++) {
		uint8_t unmasked = (uint8_t)(data[i] ^ sapKeyMaterialMask[i % 16]);
		staged[i] = sap_decode_ks_byte(&st, unmasked);
	}
	st = init;
	uint8_t prev[16];
	memcpy(prev, iv, 16);
	const uint8_t *input_mask = ampstore_sapDecoderConstants;
	const uint8_t *output_mask = ampstore_sapDecoderConstants + 16;
	for (size_t off = 0; off < SAP_MATERIAL_LEN; off += 16) {
		uint8_t ct[16];
		for (size_t i = 0; i < 16; i++) {
			uint8_t dec = (uint8_t)(staged[off + i] ^ (uint8_t)st.first);
			(void)sap_decode_ks_byte(&st, dec);
			ct[i] = (uint8_t)(dec ^ input_mask[i]);
		}
		uint8_t pt[16];
		aes_dec_block(loader, ct, pt);
		for (size_t i = 0; i < 16; i++) {
			logical[off + i] = (uint8_t)(pt[i] ^ prev[i] ^ output_mask[i]);
		}
		memcpy(prev, ct, 16);
	}
}

static bool sap_parse_material_fields(const uint8_t material[SAP_MATERIAL_LEN],
									  uint8_t small[3][16], uint8_t large[2][576],
									  uint8_t final[16]) {
	const uint8_t *pos_mask = ampstore_sapDecoderConstants + 32;
	size_t off = 0;
	for (int f = 0; f < 3; f++) {
		uint32_t n = 0;
		for (int i = 0; i < 4; i++) {
			n = (n << 8) | (uint8_t)(material[off] ^ pos_mask[off % 16]);
			off++;
		}
		if (n != 16 || off + 16 > SAP_MATERIAL_LEN) {
			return false;
		}
		for (int i = 0; i < 16; i++) {
			small[f][i] = (uint8_t)(material[off] ^ pos_mask[off % 16]);
			off++;
		}
	}
	for (int f = 0; f < 2; f++) {
		uint32_t n = 0;
		for (int i = 0; i < 4; i++) {
			n = (n << 8) | (uint8_t)(material[off] ^ pos_mask[off % 16]);
			off++;
		}
		if (n != 576 || off + 576 > SAP_MATERIAL_LEN) {
			return false;
		}
		for (int i = 0; i < 576; i++) {
			large[f][i] = (uint8_t)(material[off] ^ pos_mask[off % 16]);
			off++;
		}
	}
	uint32_t n = 0;
	for (int i = 0; i < 4; i++) {
		n = (n << 8) | (uint8_t)(material[off] ^ pos_mask[off % 16]);
		off++;
	}
	if (n != 16 || off + 16 > SAP_MATERIAL_LEN) {
		return false;
	}
	for (int i = 0; i < 16; i++) {
		final[i] = (uint8_t)(material[off] ^ pos_mask[off % 16]);
		off++;
	}
	while (off < SAP_MATERIAL_LEN) {
		if ((uint8_t)(material[off] ^ pos_mask[off % 16]) != 0) {
			return false;
		}
		off++;
	}
	return true;
}

static uint8_t aes_mul2(uint8_t x) {
	return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0));
}

static void sap_mix_columns16(const uint8_t in[16], uint8_t out[16]) {
	for (int base = 0; base < 16; base += 4) {
		const uint8_t *c = in + base;
		for (int row = 0; row < 4; row++) {
			uint8_t v = (uint8_t)(aes_mul2(c[row]) ^ (aes_mul2(c[(row + 1) % 4]) ^ c[(row + 1) % 4]) ^
								  c[(row + 2) % 4] ^ c[(row + 3) % 4]);
			out[base + row] = v;
		}
	}
}

static uint8_t linear_apply(const uint8_t basis[8], uint8_t value) {
	uint8_t res = 0;
	for (int bit = 0; bit < 8; bit++) {
		if ((value >> bit) & 1) {
			res ^= basis[bit];
		}
	}
	return res;
}

static bool recover_sap_mac_key(const uint8_t field[576], uint8_t out[16]) {
	int prog[16][11];
	for (int idx = 0; idx < 44; idx++) {
		int src = 224 + idx;
		if (idx >= 32) {
			src = 192 + idx - 32;
		}
		int val = field[src] ^ field[48 + idx % 16];
		int div_base = (idx / 16) * 4;
		for (int digit = 0; digit < 4; digit++) {
			int div = sapMacDivisors[div_base + digit];
			prog[4 * (idx % 4) + digit][idx / 4] = sapMacWidths[(val % div) & 3];
		}
	}
	int seed = (field[193] ^ field[49]) & 15;
	for (int col = 0; col < 11; col++) {
		int cost = 0;
		for (int row = 0; row < 16; row++) {
			cost += prog[row][col];
		}
		int row = seed;
		while (cost > 32) {
			cost -= prog[row][col] - 1;
			prog[row][col] = 1;
			row = (row + 5) & 15;
		}
	}
	const uint8_t *pair_masks = ampstore_sapDecoderConstants + 596;
	uint8_t pool[576];
	memset(pool, 0, sizeof(pool));
	for (int stage = 0; stage < 9; stage++) {
		int cursor = 0;
		for (int row = 0; row < 16; row++) {
			int width = prog[row][stage + 1];
			uint8_t val = 0x66;
			for (int b = 0; b < width; b++) {
				val ^= field[sapPairSources[stage] + cursor + b];
				val ^= pair_masks[256 * stage + 16 * row + ((cursor + b) & 15)];
			}
			pool[sapPairOutputs[stage] + 2 * sapPairPermutation[row] + 1] = val;
			cursor += width;
		}
	}
	const uint8_t *word_bias = ampstore_sapDecoderConstants + 48;
	uint8_t words[144];
	for (int r = 0; r < 9; r++) {
		for (int w = 0; w < 4; w++) {
			int src_base = sapMacRawSources[r * 4 + w];
			for (int b = 0; b < 4; b++) {
				words[16 * r + 4 * w + b] =
					(uint8_t)(field[src_base + b] ^ field[208 + 4 * ((r + w) % 4) + b] ^ word_bias[b]);
			}
		}
	}
	uint8_t observed[8][4];
	int cursor = 52;
	for (int r = 0; r < 8; r++) {
		uint8_t word_cols[4][8], pair_cols[4][8];
		for (int i = 0; i < 4; i++) {
			memcpy(word_cols[i], ampstore_sapDecoderConstants + cursor, 8);
			cursor += 8;
		}
		for (int i = 0; i < 4; i++) {
			memcpy(pair_cols[i], ampstore_sapDecoderConstants + cursor, 8);
			cursor += 8;
		}
		const uint8_t *constant = ampstore_sapDecoderConstants + cursor;
		cursor += 4;
		uint8_t trans[16];
		for (int b = 0; b < 4; b++) {
			trans[b] = linear_apply(word_cols[b], words[16 * (8 - r) + 4 + b]);
		}
		uint8_t mixed[16];
		sap_mix_columns16(trans, mixed);
		for (int b = 0; b < 4; b++) {
			observed[r][b] = (uint8_t)(mixed[b] ^ constant[b]);
		}
		for (int j = 0; j < 4; j++) {
			int addr = sapMacOffsets[r] + 2 * sapMacPairs[j];
			uint8_t total = (uint8_t)(pool[addr] + pool[addr + 1]);
			observed[r][sapMacRows[j]] ^= linear_apply(pair_cols[j], total);
		}
	}
	uint8_t second[10][4], first[10][4];
	memset(second, 0, sizeof(second));
	memset(first, 0, sizeof(first));
	for (int i = 0; i < 8; i++) {
		memcpy(second[9 - i], observed[i], 4);
	}
	for (int r = 3; r < 10; r++) {
		for (int b = 0; b < 4; b++) {
			first[r][b] = (uint8_t)(second[r][b] ^ second[r - 1][b]);
		}
	}
	uint8_t last3[4], last4[4];
	{
		uint8_t diff[4];
		for (int b = 0; b < 4; b++) {
			diff[b] = (uint8_t)(first[4][b] ^ first[3][b]);
		}
		last3[0] = ampstore_sapAESInvSBox[diff[3]];
		last3[1] = ampstore_sapAESInvSBox[diff[0] ^ sapMacRcon[4]];
		last3[2] = ampstore_sapAESInvSBox[diff[1]];
		last3[3] = ampstore_sapAESInvSBox[diff[2]];
	}
	{
		uint8_t diff[4];
		for (int b = 0; b < 4; b++) {
			diff[b] = (uint8_t)(first[5][b] ^ first[4][b]);
		}
		last4[0] = ampstore_sapAESInvSBox[diff[3]];
		last4[1] = ampstore_sapAESInvSBox[diff[0] ^ sapMacRcon[5]];
		last4[2] = ampstore_sapAESInvSBox[diff[1]];
		last4[3] = ampstore_sapAESInvSBox[diff[2]];
	}
	uint8_t cur[16];
	for (int b = 0; b < 4; b++) {
		cur[b] = first[4][b];
		cur[4 + b] = second[4][b];
		cur[8 + b] = (uint8_t)(last4[b] ^ last3[b]);
		cur[12 + b] = last4[b];
	}
	for (int r = 4; r >= 1; r--) {
		uint8_t prev[16];
		memset(prev, 0, sizeof(prev));
		for (int b = 4; b < 16; b++) {
			prev[b] = (uint8_t)(cur[b] ^ cur[b - 4]);
		}
		uint8_t trans[4] = {
			(uint8_t)(sapAESSBox[prev[13]] ^ sapMacRcon[r]),
			sapAESSBox[prev[14]],
			sapAESSBox[prev[15]],
			sapAESSBox[prev[12]],
		};
		for (int b = 0; b < 4; b++) {
			prev[b] = (uint8_t)(cur[b] ^ trans[b]);
		}
		memcpy(cur, prev, 16);
	}
	// verify the recovered key reproduces the observed round keys
	uint8_t sched[176];
	memcpy(sched, cur, 16);
	uint8_t rc = 1;
	for (int r = 1; r <= 10; r++) {
		uint8_t t[4] = {
			(uint8_t)(sapAESSBox[sched[(r - 1) * 16 + 13]] ^ rc),
			sapAESSBox[sched[(r - 1) * 16 + 14]],
			sapAESSBox[sched[(r - 1) * 16 + 15]],
			sapAESSBox[sched[(r - 1) * 16 + 12]],
		};
		for (int i = 0; i < 4; i++) {
			sched[r * 16 + i] = (uint8_t)(sched[(r - 1) * 16 + i] ^ t[i]);
		}
		for (int i = 4; i < 16; i++) {
			sched[r * 16 + i] = (uint8_t)(sched[(r - 1) * 16 + i] ^ sched[r * 16 + i - 4]);
		}
		rc = aes_mul2(rc);
	}
	for (int i = 0; i < 8; i++) {
		for (int b = 0; b < 4; b++) {
			if (observed[i][b] != sched[(9 - i) * 16 + 4 + b]) {
				return false;
			}
		}
	}
	memcpy(out, cur, 16);
	return true;
}

static bool sap_session_finish(sap_session_t *s, const uint8_t *reply, size_t reply_len) {
	if (reply_len != SAP_REPLY_LEN || reply[0] != 2 || reply[17] != 0 || reply[18] != 0 ||
		reply[19] != 4 || reply[20] != 0xe0) {
		return false;
	}
	uint8_t logical[SAP_MATERIAL_LEN];
	sap_decode_key_material(reply + 21, s->loader, reply + 1, logical);
	uint8_t small[3][16], large[2][576], final[16];
	if (!sap_parse_material_fields(logical, small, large, final)) {
		return false;
	}
	if (memcmp(final, s->setup_nonce, 16) != 0) {
		return false;
	}
	if (!recover_sap_mac_key(large[1], s->mac_key)) {
		return false;
	}
	size_t size = (432 + s->profile_len + 15) & ~(size_t)15;
	if (size < 448 || size > 464) {
		return false;
	}
	memset(s->blob, 0, sizeof(s->blob));
	size_t cur = 0;
	s->blob[cur++] = 3;
	be32_store(s->blob + cur, s->device_type);
	cur += 4;
	be32_store(s->blob + cur, SAP_PROFILE_CERT_LEN);
	cur += 4;
	memcpy(s->blob + cur, s->profile_cert, SAP_PROFILE_CERT_LEN);
	cur += SAP_PROFILE_CERT_LEN;
	be32_store(s->blob + cur, s->profile_len);
	cur += 4;
	// encrypt first 16 bytes of profileInfo with profileKey=small[2]
	uint8_t enc_head[16];
	aes_enc_block(small[2], s->profile_info, enc_head);
	memcpy(s->blob + cur, enc_head, 16);
	cur += 16;
	memcpy(s->blob + cur, s->profile_info + 16, s->profile_len - 16);
	cur += s->profile_len - 16;
	be32_store(s->blob + cur, 159);
	cur += 4;
	memcpy(s->blob + cur, reply + SAP_TICKET_OFFSET, 159);
	cur += 159;
	if (cur > size) {
		return false;
	}
	s->blob_len = size;
	return true;
}

static bool sap_sign(const sap_session_t *s, const uint8_t *body, size_t body_len,
					 uint8_t *out_sig, size_t *out_len) {
	if (s->blob_len != 448 && s->blob_len != 464) {
		return false;
	}
	uint8_t nonce[16];
	if (!random_bytes(nonce, 16)) {
		return false;
	}
	uint8_t *tmp = malloc(s->blob_len + body_len);
	if (!tmp) {
		return false;
	}
	memcpy(tmp, s->blob, s->blob_len);
	memcpy(tmp + s->blob_len, body, body_len);
	uint8_t digest[20];
	sha1(tmp, s->blob_len + body_len, digest);
	free(tmp);
	uint8_t msg[32];
	memset(msg, 0, sizeof(msg));
	memcpy(msg, digest, 20);
	uint8_t prev[16];
	memcpy(prev, nonce, 16);
	for (int off = 0; off < 32; off += 16) {
		uint8_t blk[16], dec[16];
		for (int i = 0; i < 16; i++) {
			blk[i] = (uint8_t)(prev[i] ^ msg[off + i]);
		}
		aes_dec_block(s->mac_key, blk, dec);
		memcpy(prev, dec, 16);
	}
	size_t o = 0;
	out_sig[o++] = 2;
	memcpy(out_sig + o, nonce, 16);
	o += 16;
	memcpy(out_sig + o, prev, 16);
	o += 16;
	be32_store(out_sig + o, (uint32_t)s->blob_len);
	o += 4;
	memcpy(out_sig + o, s->blob, s->blob_len);
	o += s->blob_len;
	*out_len = o;
	return true;
}

// ---------------------------------------------------------------------------
// ADI Store profile and provisioning
// ---------------------------------------------------------------------------

#define ADI_PROFILE_DATA_LEN 60
#define ADI_STORE_SECONDARY_LEN 272

typedef struct {
	uint8_t key[16], iv[16], whitening[16], output_maps[4][8];
} secondary_cipher_t;

static struct {
	secondary_cipher_t state_seed_cipher;
	uint8_t state_seed_key[16], state_seed_iv[16];
	secondary_cipher_t state_secondary;
	uint8_t mixed_sources[16][3];
	uint8_t mixed_offsets[16];
	uint8_t mixed_mapped[8];
	secondary_cipher_t store_secondary;
} g_adi_params;

static void adi_params_init(void) {
	static int ready;
	if (ready) {
		return;
	}
	ready = 1;
	ampstore_tables_init();
	const uint8_t *p = adiParamStateData;
	// 48 body key + 44 schema
	const uint8_t *r = p + 92;
	memcpy(g_adi_params.state_seed_key, r, 16);
	r += 16;
	memcpy(g_adi_params.state_seed_iv, r, 16);
	r += 16;
	secondary_cipher_t *sc = &g_adi_params.state_secondary;
	memcpy(sc->key, r, 16);
	r += 16;
	memcpy(sc->iv, r, 16);
	r += 16;
	memcpy(sc->whitening, r, 16);
	r += 16;
	for (int i = 0; i < 4; i++) {
		memcpy(sc->output_maps[i], r, 8);
		r += 8;
	}
	for (int i = 0; i < 16; i++) {
		memcpy(g_adi_params.mixed_sources[i], r, 3);
		r += 3;
	}
	memcpy(g_adi_params.mixed_offsets, r, 16);
	r += 16;
	memcpy(g_adi_params.mixed_mapped, r, 8);
	const uint8_t *sp = adiParamStoreData;
	secondary_cipher_t *ss = &g_adi_params.store_secondary;
	memcpy(ss->key, sp, 16);
	memcpy(ss->iv, sp + 16, 16);
	memcpy(ss->whitening, sp + 32, 16);
	for (int i = 0; i < 4; i++) {
		memcpy(ss->output_maps[i], sp + 48 + i * 8, 8);
	}
	(void)g_adi_params.mixed_sources;
	(void)g_adi_params.mixed_offsets;
	(void)g_adi_params.mixed_mapped;
}

static void decode_state_seed(const uint8_t ciphertext[32], uint8_t out[32]) {
	uint8_t prev[16];
	memcpy(prev, g_adi_params.state_seed_iv, 16);
	for (int off = 0; off < 32; off += 16) {
		uint8_t pt[16];
		aes_dec_block(g_adi_params.state_seed_key, ciphertext + off, pt);
		for (int i = 0; i < 16; i++) {
			out[off + i] = (uint8_t)(pt[i] ^ prev[i]);
		}
		memcpy(prev, ciphertext + off, 16);
	}
}

static void decode_store_secondary(const uint8_t ciphertext[272], uint8_t out[272]) {
	const secondary_cipher_t *p = &g_adi_params.store_secondary;
	uint8_t prev[16];
	memcpy(prev, p->iv, 16);
	for (size_t off = 0; off < 272; off += 16) {
		uint8_t pt[16];
		aes_dec_block(p->key, ciphertext + off, pt);
		for (int i = 0; i < 16; i++) {
			uint8_t val = (uint8_t)(pt[i] ^ prev[i] ^ p->whitening[i]);
			out[off + (size_t)(i ^ 3)] = linear_apply(p->output_maps[i % 4], val);
		}
		memcpy(prev, ciphertext + off, 16);
	}
}

static bool recover_aes128_key(const uint8_t round10[16], uint8_t out[16]) {
	uint8_t cur[16];
	memcpy(cur, round10, 16);
	static const uint8_t rcon[10] = {0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80, 0x1b, 0x36};
	for (int r = 10; r > 0; r--) {
		uint8_t prev[16];
		memset(prev, 0, sizeof(prev));
		for (int i = 4; i < 16; i++) {
			prev[i] = (uint8_t)(cur[i] ^ cur[i - 4]);
		}
		uint8_t trans[4] = {
			(uint8_t)(sapAESSBox[prev[13]] ^ rcon[r - 1]),
			sapAESSBox[prev[14]],
			sapAESSBox[prev[15]],
			sapAESSBox[prev[12]],
		};
		for (int i = 0; i < 4; i++) {
			prev[i] = (uint8_t)(cur[i] ^ trans[i]);
		}
		memcpy(cur, prev, 16);
	}
	memcpy(out, cur, 16);
	return true;
}

static void decode_store_device_key(const uint8_t decoded[272], uint8_t out[16]) {
	const uint8_t *params = decoded + 208;
	uint8_t bases[8][8];
	for (int idx = 0; idx < 8; idx++) {
		const ampstore_matrix_codec_t *mc = &ampstore_storeMatrixCodecs[idx];
		memcpy(bases[idx], mc->basis, 8);
		for (int ci = 0; ci < 8; ci++) {
			const ampstore_matrix_column_t *col = &mc->columns[ci];
			uint8_t img = linear_apply(col->map, params[col->source]);
			for (int bit = 0; bit < 8; bit++) {
				if ((col->row_mask >> bit) & 1) {
					bases[idx][bit] ^= img;
				}
			}
		}
	}
	uint8_t final_rk[16];
	for (int i = 0; i < 16; i++) {
		int pos = 160 + i;
		uint8_t encoded = (uint8_t)(decoded[pos] ^ decoded[176 + pos % 32] ^
									ampstore_storeWordMask[i % 4] ^ adiEncodedKeyOffsets[i]);
		uint8_t inter = linear_apply(bases[i % 4], encoded);
		final_rk[i ^ 3] =
			(uint8_t)(linear_apply(storeKeyOutputMaps + 8 * (i % 4), inter) ^ adiDecodedKeyOffsets[i]);
	}
	recover_aes128_key(final_rk, out);
}

static uint32_t arith_round(uint32_t st[8], uint32_t msg, uint32_t constant) {
	uint32_t a = st[0], b = st[1], c = st[2], d = st[3], e = st[4], f = st[5], g = st[6], h = st[7];
	uint32_t first = h + rotr32(e, 25) + (rotr32(e, 6) ^ rotr32(e, 11)) + 2 * g + e + (f ^ e) +
					 msg + constant;
	uint32_t second = c - a - (a ^ c) + 2 * b + rotr32(a, 2) - rotr32(a, 13) - rotr32(a, 22);
	uint32_t out[8] = {first + second, a, b, c, d + first, e, f, g};
	memcpy(st, out, sizeof(out));
	return 0;
}

static void arith_compress(const uint32_t init_st[8], const uint8_t block[64], uint32_t out_st[8]) {
	uint32_t words[64];
	for (int i = 0; i < 16; i++) {
		words[i] = be32_load(block + i * 4);
	}
	for (int i = 16; i < 64; i++) {
		uint32_t fifteen = words[i - 15], two = words[i - 2];
		uint32_t first = rotr32(fifteen, 7) + rotr32(fifteen, 18) - (fifteen >> 3);
		uint32_t second = rotr32(two, 17) - rotr32(two, 19) - (two >> 10);
		words[i] = words[i - 7] - words[i - 16] + (first ^ second);
	}
	uint32_t st[8];
	memcpy(st, init_st, sizeof(st));
	for (int i = 0; i < 64; i++) {
		arith_round(st, words[i], adiArithHashRoundConsts[i]);
	}
	out_st[0] = st[0] - init_st[0];
	out_st[1] = st[1] - init_st[1];
	out_st[2] = st[2] - init_st[2];
	out_st[3] = st[3] + init_st[3];
	out_st[4] = st[4] - init_st[4];
	out_st[5] = st[5] + init_st[5];
	out_st[6] = st[6] ^ init_st[6];
	out_st[7] = st[7] ^ init_st[7];
}

static void arithmetic_hash(const uint8_t *message, size_t len, uint8_t out[32]) {
	uint32_t st[8];
	memcpy(st, adiArithHashInitial, sizeof(st));
	size_t complete = len - len % 64;
	uint32_t tmp[8];
	for (size_t off = 0; off < complete; off += 64) {
		arith_compress(st, message + off, tmp);
		memcpy(st, tmp, sizeof(st));
	}
	uint8_t tail[128];
	memset(tail, 0, sizeof(tail));
	size_t rem = len - complete;
	if (rem) {
		memcpy(tail, message + complete, rem);
	}
	tail[rem] = 0x80;
	size_t padded = rem >= 56 ? 128 : 64;
	uint64_t bits = (uint64_t)len * 8;
	for (int i = 0; i < 8; i++) {
		tail[padded - 8 + i] = (uint8_t)(bits >> (56 - i * 8));
	}
	for (size_t off = 0; off < padded; off += 64) {
		arith_compress(st, tail + off, tmp);
		memcpy(st, tmp, sizeof(st));
	}
	for (int i = 0; i < 8; i++) {
		be32_store(out + i * 4, st[i]);
	}
}

static void expand_arith_digest(const uint8_t digest[32], uint8_t out[64]) {
	for (int i = 0; i < 64; i++) {
		int left = (5 * i + 7) % 32;
		int right = (5 * i * i + 9) % 32;
		out[i] = (uint8_t)(digest[left] ^ (uint8_t)(digest[right] + 42));
	}
}

static void store_counter_message(const uint8_t seed[32], uint32_t counter, uint8_t out[55]) {
	memset(out, 0, 55);
	for (int i = 0; i < 4; i++) {
		uint32_t rem = counter % ampstore_counterModuli[i];
		out[i * 2] = (uint8_t)(rem >> 8);
		out[i * 2 + 1] = (uint8_t)rem;
	}
	uint32_t rolling = 0x6B532D89u;
	for (int i = 0; i < 96; i++) {
		int dst = (i + 7) % 55;
		uint8_t mixed = (uint8_t)((uint8_t)((rolling ^ 0x1A) & 0xFF) + seed[(i * 2 + 1) % 32]);
		out[dst] ^= mixed;
		rolling ^= (uint32_t)out[dst] * 0x5D809044u;
	}
}

static bool compute_otp_mac(const uint8_t hashes[3][32], const uint8_t device_key[16],
							uint8_t out[16]) {
	uint8_t state[16];
	memset(state, 0, sizeof(state));
	for (int h = 0; h < 3; h++) {
		for (int off = 0; off < 32; off += 16) {
			for (int i = 0; i < 16; i++) {
				state[i] ^= hashes[h][off + i];
			}
			uint8_t enc[16];
			aes_enc_block(device_key, state, enc);
			memcpy(state, enc, 16);
		}
	}
	memcpy(out, state, 16);
	return true;
}

static bool generate_store_otp(const uint8_t seed[32], uint32_t counter, const uint8_t device_key[16],
							   uint8_t out[16]) {
	uint8_t seed_hash[32], exp[64], cnt[55];
	arithmetic_hash(seed, 32, seed_hash);
	expand_arith_digest(seed_hash, exp);
	store_counter_message(seed, counter, cnt);
	uint8_t hashes[3][32];
	memcpy(hashes[0], seed_hash, 32);
	arithmetic_hash(exp, 64, hashes[1]);
	arithmetic_hash(cnt, 55, hashes[2]);
	return compute_otp_mac(hashes, device_key, out);
}

typedef struct {
	uint8_t profile_data[60];
	uint8_t secondary[272];
	uint8_t encrypted_seed[32];
	uint8_t extra_data[8];
} adi_state_t;

typedef struct {
	char android_id[17];
	char guid[112];
	char device_id[37];
	char store_guid[13];
	char storefront[128];
	char user_agent[192];
	adi_state_t state;
	bool has_state;
} adi_device_t;

static bool device_device_key(const adi_device_t *d, uint8_t key[16]) {
	adi_params_init();
	if (!d->has_state) {
		return false;
	}
	uint8_t decoded[272];
	decode_store_secondary(d->state.secondary, decoded);
	decode_store_device_key(decoded, key);
	return true;
}

static bool device_seed(const adi_device_t *d, uint8_t seed[32]) {
	adi_params_init();
	if (!d->has_state) {
		return false;
	}
	decode_state_seed(d->state.encrypted_seed, seed);
	return true;
}

static bool device_headers(const adi_device_t *d, int64_t unix_seconds, char *amd, size_t amd_size,
						   char *amd_m, size_t amdm_size, char *error, size_t error_size) {
	if (!d->has_state) {
		if (error && error_size) {
			error[0] = '\0';
		}
		if (amd && amd_size) {
			amd[0] = '\0';
		}
		if (amd_m && amdm_size) {
			amd_m[0] = '\0';
		}
		return true;
	}
	uint8_t seed[32], dk[16], payload[16];
	if (!device_seed(d, seed) || !device_device_key(d, dk)) {
		snprintf(error, error_size, "ampstore_device_key");
		return false;
	}
	uint32_t counter = (uint32_t)(unix_seconds / 30);
	if (!generate_store_otp(seed, counter, dk, payload)) {
		snprintf(error, error_size, "ampstore_otp");
		return false;
	}
	uint8_t hdr[24] = {0, 0, 0, 4, 0, 0, 0, 16};
	memcpy(hdr + 8, payload, 16);
	char *b64 = b64_encode_alloc(hdr, sizeof(hdr));
	if (!b64) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	snprintf(amd, amd_size, "%s", b64);
	free(b64);
	b64 = b64_encode_alloc(d->state.profile_data, sizeof(d->state.profile_data));
	if (!b64) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	snprintf(amd_m, amdm_size, "%s", b64);
	free(b64);
	return true;
}

// -- provisioning session ---------------------------------------------------

typedef struct {
	uint8_t key[16], iv[16], input_mask[16];
} selector_params_t;

typedef struct {
	uint8_t key[16], iv[16];
} spim_params_t;

typedef struct {
	uint8_t offset;
	uint8_t basis[8];
	struct {
		uint8_t source;
		uint8_t row_mask;
		uint8_t map[8];
	} columns[8];
} prov_matrix_codec_t;

typedef struct {
	prov_matrix_codec_t input[4];
	uint8_t encoded_maps[4][8];
	uint8_t decoded_maps[4][8];
	uint8_t round_key_masks[176];
} response_key_params_t;

typedef struct {
	selector_params_t selector;
	uint8_t hardware[272];
	spim_params_t spim;
	response_key_params_t response_key;
	uint8_t hash_suffix[24];
	uint8_t digest_key[16];
} prov_start_params_t;

typedef struct {
	spim_params_t spim;
	response_key_params_t response_key;
	uint8_t key_derivation_key[16];
	uint8_t auth_key[16];
} prov_end_params_t;

static void prov_read_bytes(const uint8_t **p, uint8_t *out, size_t n) {
	memcpy(out, *p, n);
	*p += n;
}

static void prov_read_matrix(const uint8_t **p, prov_matrix_codec_t *mc) {
	mc->offset = *(*p)++;
	prov_read_bytes(p, mc->basis, 8);
	for (int i = 0; i < 8; i++) {
		mc->columns[i].source = *(*p)++;
		mc->columns[i].row_mask = *(*p)++;
		prov_read_bytes(p, mc->columns[i].map, 8);
	}
}

static void prov_read_response_key(const uint8_t **p, response_key_params_t *rk) {
	for (int i = 0; i < 4; i++) {
		prov_read_matrix(p, &rk->input[i]);
	}
	for (int i = 0; i < 4; i++) {
		prov_read_bytes(p, rk->encoded_maps[i], 8);
	}
	for (int i = 0; i < 4; i++) {
		prov_read_bytes(p, rk->decoded_maps[i], 8);
	}
	prov_read_bytes(p, rk->round_key_masks, 176);
}

static void parse_prov_start(prov_start_params_t *out) {
	const uint8_t *p = adiParamRequestData;
	prov_read_bytes(&p, out->selector.key, 16);
	prov_read_bytes(&p, out->selector.iv, 16);
	prov_read_bytes(&p, out->selector.input_mask, 16);
	prov_read_bytes(&p, out->hardware, 272);
	prov_read_bytes(&p, out->spim.key, 16);
	prov_read_bytes(&p, out->spim.iv, 16);
	prov_read_response_key(&p, &out->response_key);
	prov_read_bytes(&p, out->hash_suffix, 24);
	prov_read_bytes(&p, out->digest_key, 16);
}

static void parse_prov_end(prov_end_params_t *out) {
	const uint8_t *p = ampstore_adiParamEndData;
	prov_read_bytes(&p, out->spim.key, 16);
	prov_read_bytes(&p, out->spim.iv, 16);
	prov_read_response_key(&p, &out->response_key);
	prov_read_bytes(&p, out->key_derivation_key, 16);
	prov_read_bytes(&p, out->auth_key, 16);
}

static bool invert_byte_map(const uint8_t basis[8], uint8_t out[8]) {
	uint16_t rows[8];
	for (uint8_t row = 0; row < 8; row++) {
		uint16_t val = (uint16_t)(1u << (8 + row));
		for (uint8_t col = 0; col < 8; col++) {
			if (basis[col] & (1u << row)) {
				val |= (uint16_t)(1u << col);
			}
		}
		rows[row] = val;
	}
	for (uint8_t col = 0; col < 8; col++) {
		int pivot = col;
		while (pivot < 8 && !(rows[pivot] & (1u << col))) {
			pivot++;
		}
		if (pivot == 8) {
			return false;
		}
		uint16_t t = rows[col];
		rows[col] = rows[pivot];
		rows[pivot] = t;
		for (uint8_t row = 0; row < 8; row++) {
			if (row != col && (rows[row] & (1u << col))) {
				rows[row] ^= rows[col];
			}
		}
	}
	memset(out, 0, 8);
	for (uint8_t col = 0; col < 8; col++) {
		for (uint8_t row = 0; row < 8; row++) {
			if (rows[row] & (1u << (8 + col))) {
				out[col] |= (uint8_t)(1u << row);
			}
		}
	}
	return true;
}

static bool decode_spim_material(const uint8_t ct[240], const spim_params_t *p, uint8_t out[240]) {
	uint8_t prev[16];
	memcpy(prev, p->iv, 16);
	for (size_t off = 0; off < 240; off += 16) {
		uint8_t pt[16];
		aes_dec_block(p->key, ct + off, pt);
		for (int i = 0; i < 16; i++) {
			out[off + i] = (uint8_t)(pt[i] ^ prev[i]);
		}
		memcpy(prev, ct + off, 16);
	}
	return true;
}

static bool decode_prov_response_key(const uint8_t material[240], const response_key_params_t *p,
									 uint8_t out_key[16]) {
	const uint8_t *enc_mat = material + 176;
	uint8_t inverses[4][8];
	for (int idx = 0; idx < 4; idx++) {
		const prov_matrix_codec_t *mc = &p->input[idx];
		uint8_t basis[8];
		memcpy(basis, mc->basis, 8);
		for (int ci = 0; ci < 8; ci++) {
			uint8_t img = linear_apply(mc->columns[ci].map, enc_mat[mc->columns[ci].source]);
			for (int bit = 0; bit < 8; bit++) {
				if ((mc->columns[ci].row_mask >> bit) & 1) {
					basis[bit] ^= img;
				}
			}
		}
		if (!invert_byte_map(basis, inverses[idx])) {
			return false;
		}
	}
	uint8_t sched[176];
	for (int pos = 0; pos < 176; pos++) {
		int row = pos % 4;
		uint8_t encoded = (uint8_t)(linear_apply(p->encoded_maps[row], material[pos]) ^
									p->round_key_masks[pos]);
		uint8_t decoded = linear_apply(inverses[row], encoded);
		sched[pos] = linear_apply(p->decoded_maps[row], decoded);
	}
	// verify expanded key schedule
	uint8_t check[176];
	memcpy(check, sched, 16);
	uint8_t rc = 1;
	for (int r = 1; r <= 10; r++) {
		uint8_t t[4] = {
			(uint8_t)(sapAESSBox[check[(r - 1) * 16 + 13]] ^ rc),
			sapAESSBox[check[(r - 1) * 16 + 14]],
			sapAESSBox[check[(r - 1) * 16 + 15]],
			sapAESSBox[check[(r - 1) * 16 + 12]],
		};
		for (int i = 0; i < 4; i++) {
			check[r * 16 + i] = (uint8_t)(check[(r - 1) * 16 + i] ^ t[i]);
		}
		for (int i = 4; i < 16; i++) {
			check[r * 16 + i] = (uint8_t)(check[(r - 1) * 16 + i] ^ check[r * 16 + i - 4]);
		}
		rc = aes_mul2(rc);
	}
	if (memcmp(check, sched, 176) != 0) {
		return false;
	}
	memcpy(out_key, sched, 16);
	return true;
}

static void prov_mix_state(uint8_t state[384], bool forward) {
	for (int i = 0; i < 1536; i++) {
		uint8_t first, second, third;
		if (forward) {
			first = state[(i + 384 - 13) % 384];
			second = state[(i + 384 - 57) % 384];
			third = state[(i + 384 - 155) % 384];
		} else {
			uint32_t u = (uint32_t)i;
			first = state[(u - 13u) % 384u];
			second = state[(u - 57u) % 384u];
			third = state[(u - 155u) % 384u];
		}
		int slot = i % 384;
		uint8_t v = state[slot];
		v = (uint8_t)((uint8_t)(v ^ ((first << 3) | (first >> 5))) +
					   (uint8_t)((second << 5) | (second >> 3)) -
					   (uint8_t)((third << 7) | (third >> 1)));
		state[slot] = v;
	}
}

static size_t make_hw_seed(const uint8_t hw_hash[20], const uint8_t params[128], uint8_t *out) {
	int len_sum = 43;
	for (int i = 0; i < 146; i++) {
		len_sum = (len_sum + 14 * (hw_hash[i % 20] % 177)) % 177;
	}
	size_t size = 80 + (size_t)len_sum;
	memset(out, 0xE5, size);
	uint8_t state[384];
	for (int i = 0; i < 384; i++) {
		state[i] = hw_hash[i % 20];
	}
	prov_mix_state(state, true);
	ampstore_adjust_hardware_seed(state, out, size, params);
	for (int i = 0; i < 384; i++) {
		out[i % size] ^= state[i];
	}
	for (size_t i = 0; i < 256; i++) {
		uint8_t first = out[(i + size - (7 % size)) % size];
		uint8_t second = out[(i + size - (37 % size)) % size];
		uint8_t third = out[(i + size - (177 % size)) % size];
		out[i % size] ^= (uint8_t)((first << 1) | (first >> 7));
		out[i % size] ^= (uint8_t)((second << 6) | (second >> 2));
		out[i % size] ^= (uint8_t)((third << 5) | (third >> 3));
	}
	for (size_t i = 0; i < size; i++) {
		out[i] = (uint8_t)(out[i] - 0x92);
	}
	return size;
}

static size_t mix_hw_seed(const uint8_t *data, size_t n, const uint8_t params[128], uint8_t *out) {
	int len_sum = 11;
	for (int i = 0; i < (int)n + 172; i++) {
		uint8_t dec = (uint8_t)(data[i % n] + 0x92);
		len_sum = (len_sum + 34 * (dec % 41)) % 41;
	}
	size_t size = 20 + (size_t)len_sum;
	memset(out, 0x87, size);
	uint8_t state[384];
	for (int i = 0; i < 384; i++) {
		state[i] = (uint8_t)(data[i % n] + 0x92);
	}
	prov_mix_state(state, false);
	ampstore_adjust_hardware_mixer(state, out, size, params);
	for (int i = 0; i < 384; i++) {
		out[i % size] ^= state[i];
	}
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t sz = (uint32_t)size;
		uint8_t first = out[(i - 7u) % sz];
		uint8_t second = out[(i - 37u) % sz];
		uint8_t third = out[(i - 177u) % sz];
		out[i % size] ^= (uint8_t)((first << 1) | (first >> 7));
		out[i % size] ^= (uint8_t)((second << 6) | (second >> 2));
		out[i % size] ^= (uint8_t)((third << 5) | (third >> 3));
	}
	return size;
}

static void make_hw_digest(const uint8_t hw_hash[20], const uint8_t params[256], uint8_t out[20]) {
	uint8_t seed[336];
	size_t seed_n = make_hw_seed(hw_hash, params, seed);
	uint8_t mixed[64];
	size_t mixed_n = mix_hw_seed(seed, seed_n, params + 128, mixed);
	sha1(mixed, mixed_n, out);
}

static void encrypt_prov_input(const uint8_t data[32], const uint8_t key[16], const uint8_t iv[16],
							   const uint8_t input_mask[16], uint8_t out[32]) {
	uint8_t prev[16];
	memcpy(prev, iv, 16);
	for (size_t off = 0; off < 32; off += 16) {
		uint8_t blk[16];
		for (int i = 0; i < 16; i++) {
			blk[i] = (uint8_t)(data[off + i] ^ input_mask[i] ^ prev[i]);
		}
		aes_enc_block(key, blk, out + off);
		memcpy(prev, out + off, 16);
	}
}

typedef struct {
	uint8_t challenge[384];
	size_t challenge_len;
	uint8_t start_body[160];
	uint8_t packet[260];
} store_prov_session_t;

static bool new_store_prov_session(const uint8_t *challenge, size_t challenge_len,
								   const uint8_t selector_random[64], const uint8_t hw_hash[20],
								   const uint8_t session_random[32], const uint8_t first_nonce[20],
								   const uint8_t second_nonce[20], const uint8_t padding[12],
								   const uint8_t nonce[16], uint32_t unix_seconds,
								   store_prov_session_t *sess) {
	if (challenge_len < 324 || challenge_len > sizeof(sess->challenge)) {
		return false;
	}
	if (be32_load(challenge) != 4 || be32_load(challenge + 4) != 240 ||
		be32_load(challenge + 264) != 52 || be32_load(challenge + 268) != 4) {
		return false;
	}
	prov_start_params_t start;
	parse_prov_start(&start);
	uint8_t selected[32];
	size_t sn = 0;
	for (int i = 0; i < 64 && sn < 32; i++) {
		if (selector_random[i]) {
			selected[sn++] = selector_random[i];
		}
	}
	if (sn != 32) {
		return false;
	}
	uint8_t source_key[16], source_iv[16], zero_mask[16] = {0};
	memcpy(source_key, adiParamRequestData + 988, 16);
	memcpy(source_iv, adiParamRequestData + 1004, 16);
	uint8_t sel_in[32];
	encrypt_prov_input(selected, source_key, source_iv, zero_mask, sel_in);
	for (int i = 0; i < 32; i++) {
		sel_in[i] ^= start.selector.input_mask[i % 16];
	}
	uint8_t enc_mat[32];
	encrypt_prov_input(sel_in, start.selector.key, start.selector.iv, start.selector.input_mask, enc_mat);
	uint8_t hw_digest[20];
	make_hw_digest(hw_hash, start.hardware, hw_digest);
	uint8_t hw_enc[16];
	aes_enc_block(start.hardware + 256, hw_digest, hw_enc);
	uint8_t hw_tag[20];
	memcpy(hw_tag, hw_enc, 16);
	memcpy(hw_tag + 16, hw_digest + 16, 4);

	uint8_t start_body[160];
	memset(start_body, 0, sizeof(start_body));
	be32_store(start_body, 32);
	memcpy(start_body + 4, enc_mat, 32);
	be32_store(start_body + 36, 32);
	memcpy(start_body + 40, session_random, 32);
	memcpy(start_body + 72, hw_tag, 20);
	memcpy(start_body + 92, first_nonce, 20);
	memcpy(start_body + 112, second_nonce, 20);
	be64_store(start_body + 132, 0xFFFFFFFFFFFFFFFFULL);
	be32_store(start_body + 140, unix_seconds);
	be32_store(start_body + 144, 2);
	memcpy(start_body + 148, padding, 12);

	uint8_t material[240];
	decode_spim_material(challenge + 8, &start.spim, material);
	uint8_t resp_key[16];
	if (!decode_prov_response_key(material, &start.response_key, resp_key)) {
		return false;
	}
	uint8_t prev[16], ct[144];
	memcpy(prev, nonce, 16);
	for (size_t off = 0; off < 144; off += 16) {
		uint8_t blk[16];
		for (int i = 0; i < 16; i++) {
			blk[i] = (uint8_t)(prev[i] ^ start_body[off + i]);
		}
		aes_enc_block(resp_key, blk, ct + off);
		memcpy(prev, ct + off, 16);
	}
	uint8_t dig_param[16];
	aes_dec_block(start.digest_key, challenge + 248, dig_param);
	uint8_t tag_in[144 + 16 + 24];
	memcpy(tag_in, ct, 144);
	memcpy(tag_in + 144, dig_param, 16);
	memcpy(tag_in + 160, start.hash_suffix, 24);
	uint8_t tag[32];
	sha256_ctx sc;
	sha256_init(&sc);
	sha256_update(&sc, tag_in, sizeof(tag_in));
	sha256_final(&sc, tag);

	memset(sess, 0, sizeof(*sess));
	memcpy(sess->challenge, challenge, challenge_len);
	sess->challenge_len = challenge_len;
	memcpy(sess->start_body, start_body, 160);
	sess->packet[3] = 4;
	memcpy(sess->packet + 4, nonce, 16);
	sess->packet[23] = 144;
	memcpy(sess->packet + 24, ct, 144);
	memcpy(sess->packet + 168, tag, 32);
	memcpy(sess->packet + 200, challenge + 264, 60);
	return true;
}

static bool check_end_packet_format(const uint8_t *pkt, size_t len) {
	if (len != 311 && len != 375 && len != 487 && len != 503) {
		return false;
	}
	return be32_load(pkt) == 4 && be32_load(pkt + 20) == len - 55 &&
		   be32_load(pkt + len - 31) == 0xED9281D8u;
}

static void transform_end_digest(const uint8_t digest[20], const uint8_t key[16], uint8_t out[20]) {
	uint8_t enc[16];
	aes_enc_block(key, digest, enc);
	memcpy(out, enc, 16);
	memcpy(out + 16, digest + 16, 4);
}

static bool verify_end_packet(const uint8_t *pkt, size_t len, const uint8_t auth_key[16]) {
	if (!check_end_packet_format(pkt, len)) {
		return false;
	}
	uint8_t sum[20];
	sha1(pkt + 4, len - 31, sum);
	uint8_t exp[20];
	transform_end_digest(sum, auth_key, exp);
	return memcmp(exp, pkt + len - 27, 20) == 0;
}

static bool finish_store_prov_session(const store_prov_session_t *sess, const uint8_t *ptm,
									  size_t ptm_len, const uint8_t trust_key[16],
									  adi_state_t *state) {
	prov_end_params_t end;
	parse_prov_end(&end);
	if (!verify_end_packet(ptm, ptm_len, end.auth_key)) {
		return false;
	}
	uint8_t material[240];
	decode_spim_material(sess->challenge + 8, &end.spim, material);
	uint8_t resp_key[16];
	if (!decode_prov_response_key(material, &end.response_key, resp_key)) {
		return false;
	}
	uint8_t inter[16], payload_key[16];
	aes_enc_block(resp_key, trust_key, inter);
	aes_enc_block(end.key_derivation_key, inter, payload_key);
	size_t size = ptm_len - 55;
	if (size != 320) {
		return false;
	}
	uint8_t payload[320];
	uint8_t prev[16];
	memcpy(prev, ptm + 4, 16);
	for (size_t off = 0; off < size; off += 16) {
		uint8_t pt[16];
		aes_dec_block(payload_key, ptm + 24 + off, pt);
		size_t n = size - off < 16 ? size - off : 16;
		for (size_t i = 0; i < n; i++) {
			payload[off + i] = (uint8_t)(pt[i] ^ prev[i]);
		}
		memcpy(prev, ptm + 24 + off, 16);
	}
	if (be32_load(payload) != 272 || be32_load(payload + 276) != 32) {
		return false;
	}
	if (memcmp(sess->start_body + 40, payload + 280, 32) != 0) {
		return false;
	}
	memset(state, 0, sizeof(*state));
	memcpy(state->profile_data, sess->start_body + 72, 60);
	memcpy(state->secondary, payload + 4, 272);
	memcpy(state->encrypted_seed, sess->start_body + 4, 32);
	return true;
}

// ---------------------------------------------------------------------------
// persistence and HTTP helpers
// ---------------------------------------------------------------------------

static char g_store_root[512];
static bool g_store_root_ready;

void ampstore_set_root(const char *sd_root) {
	snprintf(g_store_root, sizeof(g_store_root), "%s", sd_root && sd_root[0] ? sd_root : "");
	g_store_root_ready = g_store_root[0] != '\0';
}

static void store_device_path(char *out, size_t size) {
	snprintf(out, size, "%s/.local/amp-account/device.txt", g_store_root);
}

static void sha1_str(const char *s, uint8_t out[20]) {
	sha1(s, strlen(s), out);
}

static void make_device_ids(adi_device_t *d) {
	uint8_t raw[8];
	if (!random_bytes(raw, sizeof(raw))) {
		memset(raw, 0x5a, sizeof(raw));
	}
	hex_encode(raw, sizeof(raw), d->android_id, sizeof(d->android_id));
	snprintf(d->guid, sizeof(d->guid), "%s", ampfairplay_guid());
	char buf[128];
	snprintf(buf, sizeof(buf), "hiro:store-guid:v1:%s", d->android_id);
	uint8_t sum[20];
	sha1_str(buf, sum);
	char hx[41];
	hex_encode(sum, 20, hx, sizeof(hx));
	for (int i = 0; i < 12; i++) {
		d->store_guid[i] = (char)toupper((unsigned char)hx[i]);
	}
	d->store_guid[12] = '\0';
	snprintf(buf, sizeof(buf), "hiro:device-id:v1:%s", d->android_id);
	sha1_str(buf, sum);
	hex_encode(sum, 20, hx, sizeof(hx));
	snprintf(d->device_id, sizeof(d->device_id), "%.8s-%.4s-%.4s-%.4s-%.12s", hx, hx + 8, hx + 12,
			 hx + 16, hx + 20);
	snprintf(d->storefront, sizeof(d->storefront), "143441-1,29");
	snprintf(d->user_agent, sizeof(d->user_agent),
			 "Music/6.0 Android/14 model/Pixel 8 build/UQ1A.240205.004 (dt:66)");
	d->has_state = false;
}

static bool hex_field(const char *s, uint8_t *out, size_t want) {
	size_t n = strlen(s);
	size_t got = 0;
	if (n != want * 2) {
		return false;
	}
	if (!hex_decode(s, n, out, want, &got)) {
		return false;
	}
	return got == want;
}

static bool device_load(adi_device_t *d) {
	memset(d, 0, sizeof(*d));
	if (!g_store_root_ready) {
		make_device_ids(d);
		return false;
	}
	char path[768];
	store_device_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	bool ok = false;
	if (f) {
		char line[2048];
		while (fgets(line, sizeof(line), f)) {
			line[strcspn(line, "\r\n")] = '\0';
			char *eq = strchr(line, '=');
			if (!eq) {
				continue;
			}
			*eq = '\0';
			const char *val = eq + 1;
			if (strcmp(line, "android_id") == 0) {
				snprintf(d->android_id, sizeof(d->android_id), "%s", val);
			} else if (strcmp(line, "guid") == 0) {
				snprintf(d->guid, sizeof(d->guid), "%s", val);
			} else if (strcmp(line, "device_id") == 0) {
				snprintf(d->device_id, sizeof(d->device_id), "%s", val);
			} else if (strcmp(line, "store_guid") == 0) {
				snprintf(d->store_guid, sizeof(d->store_guid), "%s", val);
			} else if (strcmp(line, "storefront") == 0) {
				snprintf(d->storefront, sizeof(d->storefront), "%s", val);
			} else if (strcmp(line, "user_agent") == 0) {
				snprintf(d->user_agent, sizeof(d->user_agent), "%s", val);
			} else if (strcmp(line, "profile_data") == 0) {
				ok = hex_field(val, d->state.profile_data, 60) || ok;
				d->has_state = d->has_state || ok;
			} else if (strcmp(line, "secondary") == 0) {
				ok = hex_field(val, d->state.secondary, 272) || ok;
			} else if (strcmp(line, "encrypted_seed") == 0) {
				ok = hex_field(val, d->state.encrypted_seed, 32) || ok;
			} else if (strcmp(line, "extra_data") == 0) {
				hex_field(val, d->state.extra_data, 8);
			}
		}
		fclose(f);
	}
	if (d->android_id[0] == '\0' || d->guid[0] == '\0' || d->device_id[0] == '\0' ||
		d->store_guid[0] == '\0') {
		make_device_ids(d);
	}
	if (!d->has_state) {
		memset(d->state.profile_data, 0, sizeof(d->state.profile_data));
		memset(d->state.secondary, 0, sizeof(d->state.secondary));
		memset(d->state.encrypted_seed, 0, sizeof(d->state.encrypted_seed));
		memset(d->state.extra_data, 0, sizeof(d->state.extra_data));
	}
	return d->has_state;
}

static bool device_save(const adi_device_t *d) {
	if (!g_store_root_ready) {
		return false;
	}
	char dir[640];
	snprintf(dir, sizeof(dir), "%s", g_store_root);
	mkdir(dir, 0755);
	snprintf(dir, sizeof(dir), "%s/.local", g_store_root);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	snprintf(dir, sizeof(dir), "%s/.local/amp-account", g_store_root);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	char path[768], tmp[800];
	store_device_path(path, sizeof(path));
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return false;
	}
	fprintf(f, "android_id=%s\nguid=%s\ndevice_id=%s\nstore_guid=%s\nstorefront=%s\nuser_agent=%s\n",
			d->android_id, d->guid, d->device_id, d->store_guid, d->storefront, d->user_agent);
	char hex[600];
	if (d->has_state) {
		hex_encode(d->state.profile_data, 60, hex, sizeof(hex));
		fprintf(f, "profile_data=%s\n", hex);
		hex_encode(d->state.secondary, 272, hex, sizeof(hex));
		fprintf(f, "secondary=%s\n", hex);
		hex_encode(d->state.encrypted_seed, 32, hex, sizeof(hex));
		fprintf(f, "encrypted_seed=%s\n", hex);
		hex_encode(d->state.extra_data, 8, hex, sizeof(hex));
		fprintf(f, "extra_data=%s\n", hex);
	}
	bool ok = fclose(f) == 0;
	if (ok) {
		chmod(tmp, 0600);
		ok = rename(tmp, path) == 0;
	}
	if (!ok) {
		remove(tmp);
	}
	return ok;
}

static const char *locale_for_storefront(const char *sf) {
	if (!sf) {
		return "en-US";
	}
	if (strncmp(sf, "143462", 6) == 0) {
		return "ja-JP";
	}
	if (strncmp(sf, "143465", 6) == 0) {
		return "zh-CN";
	}
	if (strncmp(sf, "143466", 6) == 0) {
		return "ko-KR";
	}
	if (strncmp(sf, "143441", 6) == 0) {
		return "en-US";
	}
	return "en-US";
}

static bool header_get(const char *headers, const char *name, char *out, size_t out_size) {
	size_t nl = strlen(name);
	const char *line = headers;
	while (line && *line) {
		const char *eol = strchr(line, '\n');
		size_t len = eol ? (size_t)(eol - line) : strlen(line);
		if (len > 0 && line[len - 1] == '\r') {
			len--;
		}
		if (len > nl && strncasecmp(line, name, nl) == 0 && line[nl] == ':') {
			const char *v = line + nl + 1;
			size_t vlen = (size_t)(line + len - v);
			while (vlen > 0 && (*v == ' ' || *v == '\t')) {
				v++;
				vlen--;
			}
			while (vlen > 0 && (v[vlen - 1] == ' ' || v[vlen - 1] == '\t')) {
				vlen--;
			}
			if (vlen >= out_size) {
				vlen = out_size - 1;
			}
			memcpy(out, v, vlen);
			out[vlen] = '\0';
			return true;
		}
		line = eol ? eol + 1 : NULL;
	}
	if (out_size) {
		out[0] = '\0';
	}
	return false;
}

static bool cookie_pair_name_value(const char *pair, char *name, size_t name_size, char *value,
								   size_t value_size) {
	const char *eq = strchr(pair, '=');
	if (!eq || eq == pair) {
		return false;
	}
	size_t nl = (size_t)(eq - pair);
	if (nl >= name_size) {
		nl = name_size - 1;
	}
	memcpy(name, pair, nl);
	name[nl] = '\0';
	const char *v = eq + 1;
	size_t vl = strlen(v);
	if (vl >= value_size) {
		vl = value_size - 1;
	}
	memcpy(value, v, vl);
	value[vl] = '\0';
	return true;
}

static void cookie_jar_put(char *jar, size_t jar_size, const char *pair) {
	char name[128], value[2048] = "";
	if (!cookie_pair_name_value(pair, name, sizeof(name), value, sizeof(value))) {
		return;
	}
	char out[4096];
	size_t used = 0;
	out[0] = '\0';
	const char *p = jar;
	while (*p) {
		const char *semi = strstr(p, "; ");
		size_t len = semi ? (size_t)(semi - p) : strlen(p);
		if (len > 0) {
			char n[128], v[2048];
			char part[2200];
			size_t copy = len < sizeof(part) - 1 ? len : sizeof(part) - 1;
			memcpy(part, p, copy);
			part[copy] = '\0';
			if (cookie_pair_name_value(part, n, sizeof(n), v, sizeof(v)) &&
				strcmp(n, name) != 0) {
				size_t need = strlen(part) + (used ? 2 : 0);
				if (used + need + 1 < sizeof(out) && used + need + 1 < jar_size) {
					if (used) {
						memcpy(out + used, "; ", 2);
						used += 2;
					}
					memcpy(out + used, part, strlen(part));
					used += strlen(part);
					out[used] = '\0';
				}
			}
		}
		if (!semi) {
			break;
		}
		p = semi + 2;
	}
	size_t add = strlen(pair) + (used ? 2 : 0);
	if (used + add + 1 < sizeof(out) && used + add + 1 < jar_size) {
		if (used) {
			memcpy(out + used, "; ", 2);
			used += 2;
		}
		memcpy(out + used, pair, strlen(pair));
		out[used + strlen(pair)] = '\0';
		snprintf(jar, jar_size, "%s", out);
	}
}

static void cookie_jar_merge(char *jar, size_t jar_size, const char *pairs) {
	const char *p = pairs;
	while (p && *p) {
		const char *semi = strstr(p, "; ");
		size_t len = semi ? (size_t)(semi - p) : strlen(p);
		if (len > 0 && len < 2048) {
			char part[2048];
			memcpy(part, p, len);
			part[len] = '\0';
			cookie_jar_put(jar, jar_size, part);
		}
		if (!semi) {
			break;
		}
		p = semi + 2;
	}
}

typedef struct {
	int status;
	char *body;
	size_t body_len;
	char headers[8192];
	char cookies[4096];
} store_http_reply_t;

static void store_reply_free(store_http_reply_t *r) {
	free(r->body);
	memset(r, 0, sizeof(*r));
}

static bool store_http(const char *url, const char *method, const char *extra_headers,
					   const char *user_agent, const char *body, size_t body_len,
					   const char *content_type, store_http_reply_t *reply,
					   char *error, size_t error_size) {
	memset(reply, 0, sizeof(*reply));
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = method;
	req.extra_headers = extra_headers;
	req.body = body;
	req.body_len = body_len;
	req.content_type = content_type;
	req.user_agent = user_agent;
	req.want_error_body = true;
	req.allow_empty_body = true;
	req.http_11 = true;
	req.collect_cookies = reply->cookies;
	req.collect_cookies_size = sizeof(reply->cookies);
	req.collect_headers = reply->headers;
	req.collect_headers_size = sizeof(reply->headers);
	int status = 0;
	bool ok = http_request(url, &req, &reply->body, &reply->body_len, 512 * 1024, 30, &status);
	reply->status = status;
	if (!ok) {
		if (!error || !error_size || !error[0]) {
			snprintf(error, error_size, "%s",
					 http_last_error() ? http_last_error() : "ampstore_http");
		}
		store_reply_free(reply);
		return false;
	}
	if (!reply->body) {
		reply->body = strdup("");
	}
	return true;
}

// ---------------------------------------------------------------------------
// URL bag, SAP setup, Store login and AMP tokens
// ---------------------------------------------------------------------------

typedef struct {
	char auth_url[256];
	char sap_setup_url[256];
	char sap_cert_url[256];
	char amd_finish_url[256];
	char api_token_url[256];
	char create_music_token_url[256];
	char signed_headers[8][64];
	int signed_header_count;
	char signed_fields[8][64];
	int signed_field_count;
} store_bag_t;

static void bag_defaults(store_bag_t *b) {
	memset(b, 0, sizeof(*b));
	snprintf(b->auth_url, sizeof(b->auth_url), "https://auth.itunes.apple.com/auth/v1/native");
	snprintf(b->sap_setup_url, sizeof(b->sap_setup_url), "https://fpinit.itunes.apple.com/v1/signSapSetup");
	snprintf(b->sap_cert_url, sizeof(b->sap_cert_url), "https://s.mzstatic.com/sap/setupCert.plist");
	snprintf(b->amd_finish_url, sizeof(b->amd_finish_url),
			 "https://auth.itunes.apple.com/auth/v1/otp/1.5/finish");
	snprintf(b->api_token_url, sizeof(b->api_token_url),
			 "https://sf-api-token-service.itunes.apple.com/apiToken");
	snprintf(b->create_music_token_url, sizeof(b->create_music_token_url),
			 "https://play.itunes.apple.com/WebObjects/MZPlay.woa/wa/createMusicToken");
	static const char *const dh[] = {"x-apple-store-front", "x-apple-client-application",
									 "x-request-timestamp", "x-apple-amd-m", "x-dsid"};
	static const char *const df[] = {"clientId"};
	for (size_t i = 0; i < sizeof(dh) / sizeof(*dh); i++) {
		snprintf(b->signed_headers[b->signed_header_count++], 64, "%s", dh[i]);
	}
	for (size_t i = 0; i < sizeof(df) / sizeof(*df); i++) {
		snprintf(b->signed_fields[b->signed_field_count++], 64, "%s", df[i]);
	}
}

static void json_str_or(const json_doc_t *doc, int obj, const char *key, char *out, size_t size,
						const char *fallback) {
	char tmp[512] = "";
	if (obj >= 0 && json_obj_str(doc, obj, key, tmp, sizeof(tmp)) && tmp[0]) {
		snprintf(out, size, "%s", tmp);
	} else {
		snprintf(out, size, "%s", fallback ? fallback : "");
	}
}

static bool bag_fetch(const adi_device_t *dev, store_bag_t *bag, char *error, size_t error_size) {
	bag_defaults(bag);
	char url[512];
	snprintf(url, sizeof(url), "https://init.itunes.apple.com/bag.xml?ix=6&format=json&locale=%s",
			 locale_for_storefront(dev->storefront));
	store_http_reply_t r;
	if (!store_http(url, "GET", NULL, dev->user_agent, NULL, 0, NULL, &r, error, error_size) ||
		r.status != 200) {
		if (error && error_size && !error[0]) {
			snprintf(error, error_size, "ampstore_bag_http_%d", r.status);
		}
		store_reply_free(&r);
		return false;
	}
	json_doc_t doc;
	if (!json_parse(r.body, &doc)) {
		store_reply_free(&r);
		snprintf(error, error_size, "ampstore_bag_json");
		return false;
	}
	int root = json_root(&doc);
	json_str_or(&doc, root, "authenticateAccount", bag->auth_url, sizeof(bag->auth_url),
				bag->auth_url);
	json_str_or(&doc, root, "sign-sap-setup", bag->sap_setup_url, sizeof(bag->sap_setup_url),
				bag->sap_setup_url);
	json_str_or(&doc, root, "sign-sap-setup-cert", bag->sap_cert_url, sizeof(bag->sap_cert_url),
				bag->sap_cert_url);
	json_str_or(&doc, root, "amd-finish-provisioning", bag->amd_finish_url,
				sizeof(bag->amd_finish_url), bag->amd_finish_url);
	json_str_or(&doc, root, "sf-api-token-service-url", bag->api_token_url,
				sizeof(bag->api_token_url), bag->api_token_url);
	json_str_or(&doc, root, "createMusicToken", bag->create_music_token_url,
				sizeof(bag->create_music_token_url), bag->create_music_token_url);
	int spec = json_path(&doc, root, "signed-actions.apiToken.apiToken");
	if (spec >= 0) {
		int hs = json_get(&doc, spec, "headers");
		int fs = json_get(&doc, spec, "fields");
		if (hs >= 0 && json_len(&doc, hs) > 0) {
			bag->signed_header_count = 0;
			int n = json_len(&doc, hs);
			for (int i = 0; i < n && bag->signed_header_count < 8; i++) {
				char tmp[128];
				if (json_str(&doc, json_at(&doc, hs, i), tmp, sizeof(tmp))) {
					snprintf(bag->signed_headers[bag->signed_header_count++], 64, "%.63s", tmp);
				}
			}
		}
		if (fs >= 0 && json_len(&doc, fs) > 0) {
			bag->signed_field_count = 0;
			int n = json_len(&doc, fs);
			for (int i = 0; i < n && bag->signed_field_count < 8; i++) {
				char tmp[128];
				if (json_str(&doc, json_at(&doc, fs, i), tmp, sizeof(tmp))) {
					snprintf(bag->signed_fields[bag->signed_field_count++], 64, "%.63s", tmp);
				}
			}
		}
	}
	json_free(&doc);
	store_reply_free(&r);
	return true;
}

static bool extract_bytes_node(const plist_t *p, int node, uint8_t *out, size_t out_size,
							   size_t *out_len) {
	if (node < 0 || node >= p->count) {
		return false;
	}
	if (p->nodes[node].kind == PLIST_DATA) {
		size_t n = 0;
		const uint8_t *d = plist_data(p, node, &n);
		if (!d || n > out_size) {
			return false;
		}
		memcpy(out, d, n);
		*out_len = n;
		return true;
	}
	if (p->nodes[node].kind == PLIST_STRING) {
		const char *s = plist_str(p, node);
		if (!s) {
			return false;
		}
		size_t n = 0;
		if (!b64_decode_into(s, out, out_size, &n)) {
			return false;
		}
		*out_len = n;
		return true;
	}
	return false;
}

static bool open_sap_session(const adi_device_t *dev, const store_bag_t *bag, sap_session_t *sap,
							 int64_t now, char *cookies, size_t cookies_size, char *error,
							 size_t error_size) {
	(void)now;
	// Best-effort registration probe the Android Music client sends first.
	{
		store_http_reply_t probe;
		store_http("https://xp.apple.com/register", "GET", NULL, dev->user_agent, NULL, 0, NULL,
				   &probe, NULL, 0);
		if (cookies && probe.cookies[0]) {
			cookie_jar_merge(cookies, cookies_size, probe.cookies);
		}
		store_reply_free(&probe);
	}
	char lang[64];
	snprintf(lang, sizeof(lang), "Accept-Language: %s\r\n", locale_for_storefront(dev->storefront));
	store_http_reply_t cert;
	if (!store_http(bag->sap_cert_url, "GET", lang, dev->user_agent, NULL, 0, NULL, &cert, error,
					error_size) ||
		cert.status != 200) {
		if (error && error_size && !error[0]) {
			snprintf(error, error_size, "ampstore_sap_cert_http_%d", cert.status);
		}
		store_reply_free(&cert);
		return false;
	}
	if (cookies && cert.cookies[0]) {
		cookie_jar_merge(cookies, cookies_size, cert.cookies);
	}
	plist_t cp;
	if (!plist_parse(cert.body, cert.body_len, &cp)) {
		store_reply_free(&cert);
		snprintf(error, error_size, "ampstore_sap_cert_plist");
		return false;
	}
	uint8_t cert_container[4096];
	size_t cert_len = 0;
	int cert_node = plist_get(&cp, "sign-sap-setup-cert");
	bool have_cert = cert_node >= 0 &&
					 extract_bytes_node(&cp, cert_node, cert_container, sizeof(cert_container),
										&cert_len);
	plist_free(&cp);
	store_reply_free(&cert);
	if (!have_cert) {
		snprintf(error, error_size, "ampstore_sap_cert_missing");
		return false;
	}
	uint8_t sap_req[SAP_PKT_LEN];
	if (!sap_session_init(cert_container, cert_len, 66, sap, sap_req)) {
		snprintf(error, error_size, "ampstore_sap_init");
		return false;
	}
	plistw_t w;
	plistw_init(&w);
	plistw_dict_begin(&w, NULL);
	plistw_data(&w, "sign-sap-setup-buffer", sap_req, sizeof(sap_req));
	plistw_dict_end(&w);
	if (!w.ok) {
		plistw_free(&w);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	static const char head[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
		"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n";
	static const char tail[] = "\n</plist>\n";
	size_t blen = strlen(head) + w.len + strlen(tail);
	char *body = malloc(blen + 1);
	if (!body) {
		plistw_free(&w);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	memcpy(body, head, strlen(head));
	memcpy(body + strlen(head), w.buf, w.len);
	memcpy(body + strlen(head) + w.len, tail, strlen(tail) + 1);
	plistw_free(&w);
	store_http_reply_t setup;
	bool ok = store_http(bag->sap_setup_url, "POST", lang, dev->user_agent, body, blen,
						 "application/x-apple-plist", &setup, error, error_size);
	free(body);
	if (cookies && setup.cookies[0]) {
		cookie_jar_merge(cookies, cookies_size, setup.cookies);
	}
	if (!ok || setup.status != 200) {
		if (error && error_size && !error[0]) {
			snprintf(error, error_size, "ampstore_sap_setup_http_%d", setup.status);
		}
		store_reply_free(&setup);
		return false;
	}
	plist_t sp;
	if (!plist_parse(setup.body, setup.body_len, &sp)) {
		store_reply_free(&setup);
		snprintf(error, error_size, "ampstore_sap_setup_plist");
		return false;
	}
	uint8_t reply[SAP_REPLY_LEN];
	size_t reply_len = 0;
	bool have_reply = extract_bytes_node(&sp, plist_get(&sp, "sign-sap-setup-buffer"), reply,
										 sizeof(reply), &reply_len);
	plist_free(&sp);
	store_reply_free(&setup);
	if (!have_reply) {
	}
	if (!have_reply || !sap_session_finish(sap, reply, reply_len)) {
		snprintf(error, error_size, "ampstore_sap_finish");
		return false;
	}
	return true;
}

static bool extract_prov_form_bytes(const plist_t *p, const char *key, uint8_t *out,
									size_t out_size, size_t *out_len) {
	return extract_bytes_node(p, plist_get(p, key), out, out_size, out_len);
}

static bool provision_store_from_spim(const adi_device_t *dev, const store_bag_t *bag,
									  const uint8_t *spim, size_t spim_len, adi_state_t *state,
									  char *error, size_t error_size) {
	uint8_t selector[64], session_random[32], n1[20], n2[20], padding[12], nonce[16];
	if (!random_bytes(selector, sizeof(selector)) || !random_bytes(session_random, sizeof(session_random)) ||
		!random_bytes(n1, sizeof(n1)) || !random_bytes(n2, sizeof(n2)) ||
		!random_bytes(padding, sizeof(padding)) || !random_bytes(nonce, sizeof(nonce))) {
		snprintf(error, error_size, "ampstore_entropy");
		return false;
	}
	// Generate 32 non-zero selector bytes.
	uint8_t sel[64];
	for (int i = 0; i < 64; i++) {
		sel[i] = selector[i];
		if (sel[i] == 0) {
			sel[i] = (uint8_t)(0x31 + (i * 17));
		}
	}
	uint8_t hw_hash[20];
	char buf[128];
	snprintf(buf, sizeof(buf), "hiro:hardware:v1:%s", dev->android_id);
	sha1_str(buf, hw_hash);
	store_prov_session_t sess;
	uint32_t now = (uint32_t)time(NULL);
	if (!new_store_prov_session(spim, spim_len, sel, hw_hash, session_random, n1, n2, padding,
								nonce, now, &sess)) {
		snprintf(error, error_size, "ampstore_prov_session");
		return false;
	}
	plistw_t w;
	plistw_init(&w);
	plistw_dict_begin(&w, NULL);
	char *client_b64 = b64_encode_alloc(sess.packet, sizeof(sess.packet));
	if (!client_b64) {
		plistw_free(&w);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	plistw_string(&w, "clientData", client_b64);
	free(client_b64);
	plistw_string(&w, "guid", dev->store_guid);
	plistw_dict_end(&w);
	if (!w.ok) {
		plistw_free(&w);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	static const char head[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
		"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n";
	static const char tail[] = "\n</plist>\n";
	size_t blen = strlen(head) + w.len + strlen(tail);
	char *body = malloc(blen + 1);
	if (!body) {
		plistw_free(&w);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	memcpy(body, head, strlen(head));
	memcpy(body + strlen(head), w.buf, w.len);
	memcpy(body + strlen(head) + w.len, tail, strlen(tail) + 1);
	plistw_free(&w);
	char lang[64];
	snprintf(lang, sizeof(lang), "Accept-Language: %s\r\n", locale_for_storefront(dev->storefront));
	store_http_reply_t r;
	bool ok = store_http(bag->amd_finish_url, "POST", lang, dev->user_agent, body, blen,
						 "application/x-apple-plist", &r, error, error_size);
	free(body);
	if (!ok || r.status != 200) {
		if (error && error_size && !error[0]) {
			snprintf(error, error_size, "ampstore_prov_http_%d", r.status);
		}
		store_reply_free(&r);
		return false;
	}
	plist_t p;
	if (!plist_parse(r.body, r.body_len, &p)) {
		store_reply_free(&r);
		snprintf(error, error_size, "ampstore_prov_plist");
		return false;
	}
	uint8_t ptm[512], trust[32];
	size_t ptm_len = 0, trust_len = 0;
	bool have_ptm = extract_prov_form_bytes(&p, "settingInfo", ptm, sizeof(ptm), &ptm_len);
	bool have_trust = extract_prov_form_bytes(&p, "transportKey", trust, sizeof(trust), &trust_len);
	plist_free(&p);
	store_reply_free(&r);
	if (!have_ptm || !have_trust || trust_len != 16) {
		snprintf(error, error_size, "ampstore_prov_fields");
		return false;
	}
	if (!finish_store_prov_session(&sess, ptm, ptm_len, trust, state)) {
		snprintf(error, error_size, "ampstore_prov_finish");
		return false;
	}
	return true;
}

static bool build_plist_login_body(const char *apple_id, const char *password, const char *code,
								   const char *guid, bool attempt2, char **body_out,
								   size_t *body_len_out) {
	plistw_t w;
	plistw_init(&w);
	if (!w.ok) {
		return false;
	}
	plistw_dict_begin(&w, NULL);
	plistw_string(&w, "appleId", apple_id);
	plistw_string(&w, "attempt", attempt2 ? "2" : "1");
	plistw_string(&w, "createSession", "true");
	plistw_string(&w, "guid", guid);
	char pwcode[256];
	snprintf(pwcode, sizeof(pwcode), "%s%s", password, code && code[0] ? code : "");
	plistw_string(&w, "password", pwcode);
	memset(pwcode, 0, sizeof(pwcode));
	plistw_string(&w, "rmp", "0");
	plistw_string(&w, "why", "signIn");
	plistw_dict_end(&w);
	if (!w.ok) {
		plistw_free(&w);
		return false;
	}
	static const char head[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
		"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n";
	static const char tail[] = "\n</plist>\n";
	size_t blen = strlen(head) + w.len + strlen(tail);
	char *body = malloc(blen + 1);
	if (!body) {
		plistw_free(&w);
		return false;
	}
	memcpy(body, head, strlen(head));
	memcpy(body + strlen(head), w.buf, w.len);
	memcpy(body + strlen(head) + w.len, tail, strlen(tail) + 1);
	plistw_free(&w);
	*body_out = body;
	*body_len_out = blen;
	return true;
}

static void plist_node_text(const plist_t *p, int node, char *out, size_t out_size) {
	if (out_size) {
		out[0] = '\0';
	}
	if (node < 0 || node >= p->count) {
		return;
	}
	if (p->nodes[node].kind == PLIST_STRING) {
		snprintf(out, out_size, "%s", p->nodes[node].str ? p->nodes[node].str : "");
	} else if (p->nodes[node].kind == PLIST_INT) {
		snprintf(out, out_size, "%lld", p->nodes[node].i);
	}
}

static long long plist_node_int(const plist_t *p, int node) {
	if (node < 0 || node >= p->count) {
		return 0;
	}
	if (p->nodes[node].kind == PLIST_INT) {
		return p->nodes[node].i;
	}
	if (p->nodes[node].kind == PLIST_STRING && p->nodes[node].str) {
		return strtoll(p->nodes[node].str, NULL, 10);
	}
	return 0;
}

static void collect_body_cookies_plist(const plist_t *p, char *jar, size_t jar_size) {
	int cnode = plist_get(p, "cookies");
	if (cnode < 0) {
		return;
	}
	if (p->nodes[cnode].kind == PLIST_DICT) {
		for (int i = 0; i < p->count; i++) {
			if (p->nodes[i].parent != cnode || !p->nodes[i].key) {
				continue;
			}
			const char *name = p->nodes[i].key;
			const char *value = NULL;
			if (p->nodes[i].kind == PLIST_STRING) {
				value = p->nodes[i].str;
			} else if (p->nodes[i].kind == PLIST_DICT) {
				value = plist_str(p, plist_get_in(p, i, "value"));
			}
			if (name && value && value[0]) {
				char pair[2200];
				snprintf(pair, sizeof(pair), "%s=%s", name, value);
				cookie_jar_put(jar, jar_size, pair);
			}
		}
	}
}

static bool build_signed_actions_payload(const store_bag_t *bag, const char *url,
										 const char *storefront, const char *amd_m,
										 const char *dsid, char *out, size_t out_size) {
	out[0] = '\0';
	size_t used = 0;
	for (int i = 0; i < bag->signed_header_count; i++) {
		const char *h = bag->signed_headers[i];
		const char *v = NULL;
		if (strcasecmp(h, "X-Apple-Store-Front") == 0) {
			v = storefront;
		} else if (strcasecmp(h, "x-apple-amd-m") == 0) {
			v = amd_m;
		} else if (strcasecmp(h, "x-dsid") == 0) {
			v = dsid;
		} else if (strcasecmp(h, "x-apple-client-application") == 0 ||
				   strcasecmp(h, "x-request-timestamp") == 0) {
			v = NULL;
		}
		if (!v || !v[0]) {
			continue;
		}
		size_t vl = strlen(v);
		if (used + vl + 1 >= out_size) {
			return false;
		}
		memcpy(out + used, v, vl);
		used += vl;
		out[used] = '\0';
	}
	for (int i = 0; i < bag->signed_field_count; i++) {
		const char *f = bag->signed_fields[i];
		const char *v = NULL;
		if (strcasecmp(f, "clientId") == 0) {
			v = strstr(url, "clientId=");
			if (v) {
				v += 9;
				char tmp[128];
				size_t n = 0;
				while (v[n] && v[n] != '&' && n + 1 < sizeof(tmp)) {
					tmp[n] = v[n];
					n++;
				}
				tmp[n] = '\0';
				if (used + n + 1 >= out_size) {
					return false;
				}
				memcpy(out + used, tmp, n);
				used += n;
				out[used] = '\0';
			}
			continue;
		}
		(void)v;
	}
	return true;
}

static bool json_or_plist_get_token(const store_http_reply_t *r, char *out, size_t out_size) {
	if (!r->body || !r->body_len) {
		return false;
	}
	const char *trim = r->body;
	while (*trim && (*trim == ' ' || *trim == '\n' || *trim == '\r' || *trim == '\t')) {
		trim++;
	}
	if (*trim == '{') {
		json_doc_t doc;
		if (json_parse(r->body, &doc)) {
			int root = json_root(&doc);
			static const char *keys[] = {"token", "musicToken", "music_token", "mediaUserToken",
										 "media_user_token"};
			bool ok = false;
			for (size_t i = 0; i < sizeof(keys) / sizeof(*keys); i++) {
				if (json_obj_str(&doc, root, keys[i], out, out_size) && out[0]) {
					ok = true;
					break;
				}
			}
			json_free(&doc);
			if (ok) {
				return true;
			}
		}
	}
	plist_t p;
	if (plist_parse(r->body, r->body_len, &p)) {
		int node = plist_get(&p, "token");
		if (node < 0) {
			node = plist_get(&p, "musicToken");
		}
		if (node < 0) {
			node = plist_get(&p, "music_token");
		}
		if (node < 0) {
			node = plist_get(&p, "mediaUserToken");
		}
		if (node >= 0 && plist_str(&p, node) && plist_str(&p, node)[0]) {
			snprintf(out, out_size, "%s", plist_str(&p, node));
			plist_free(&p);
			return true;
		}
		plist_free(&p);
	}
	return false;
}

static bool exchange_tokens(const adi_device_t *dev, const store_bag_t *bag, const sap_session_t *sap,
							const char *dsid, const char *password_token, const char *storefront,
							char *cookies, size_t cookies_size, const char *guid, char *dev_token,
							size_t dev_token_size, char *music_token, size_t music_token_size,
							char *error, size_t error_size) {
	char amd[256] = "", amd_m[256] = "";
	if (!dev->has_state ||
		!device_headers(dev, (int64_t)time(NULL), amd, sizeof(amd), amd_m, sizeof(amd_m), error,
						error_size)) {
		return false;
	}
	char sign_data[1024];
	char url[512];
	snprintf(url, sizeof(url), "%s?clientId=musicAndroid&version=1", bag->api_token_url);
	if (!build_signed_actions_payload(bag, url, storefront, amd_m, dsid, sign_data,
									  sizeof(sign_data))) {
		snprintf(error, error_size, "ampstore_sign_payload");
		return false;
	}
	uint8_t sig[600];
	size_t sig_len = 0;
	if (!sap_sign(sap, (const uint8_t *)sign_data, strlen(sign_data), sig, &sig_len)) {
		snprintf(error, error_size, "ampstore_sign");
		return false;
	}
	char *sig_b64 = b64_encode_alloc(sig, sig_len);
	if (!sig_b64) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	size_t hcap = strlen(sig_b64) + strlen(cookies) + strlen(amd) + strlen(amd_m) + strlen(dsid) +
				  strlen(password_token) + strlen(storefront) + 1024;
	char *hdrs = malloc(hcap);
	if (!hdrs) {
		free(sig_b64);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	snprintf(hdrs, hcap,
			 "Accept: */*\r\n"
			 "Accept-Language: %s\r\n"
			 "X-Apple-Store-Front: %s\r\n"
			 "X-Dsid: %s\r\n"
			 "X-Token: %s\r\n"
			 "X-Apple-AMD: %s\r\n"
			 "X-Apple-AMD-M: %s\r\n"
			 "X-Apple-ActionSignature: %s\r\n"
			 "Cookie: %s\r\n",
			 locale_for_storefront(storefront), storefront, dsid, password_token, amd, amd_m,
			 sig_b64, cookies);
	free(sig_b64);
	store_http_reply_t r;
	bool ok = store_http(url, "GET", hdrs, dev->user_agent, NULL, 0, NULL, &r, error, error_size);
	free(hdrs);
	if (!ok || r.status != 200) {
		if (error && error_size && !error[0]) {
			snprintf(error, error_size, "ampstore_api_token_http_%d", r.status);
		}
		store_reply_free(&r);
		return false;
	}
	char api_tok[2048] = "";
	if (!json_or_plist_get_token(&r, api_tok, sizeof(api_tok))) {
		store_reply_free(&r);
		snprintf(error, error_size, "ampstore_api_token_missing");
		return false;
	}
	if (r.cookies[0]) {
		cookie_jar_merge(cookies, cookies_size, r.cookies);
	}
	store_reply_free(&r);
	if (dev_token && dev_token_size) {
		snprintf(dev_token, dev_token_size, "%s", api_tok);
	}

	// createMusicToken: unsigned POST, JSON request, same Store cookies/AMD headers.
	long long now_ms = (long long)time(NULL) * 1000LL;
	char body[4096];
	snprintf(body, sizeof(body),
			 "{\"guid\":\"%s\",\"assertion\":\"%s\",\"tcc-acceptance-date\":\"%lld\"}", guid,
			 api_tok, now_ms);
	hcap = strlen(cookies) + strlen(amd) + strlen(amd_m) + strlen(dsid) + strlen(password_token) +
		   strlen(storefront) + strlen(dev->user_agent) * 2 + 1024;
	hdrs = malloc(hcap);
	if (!hdrs) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	snprintf(hdrs, hcap,
			 "Accept: application/json\r\n"
			 "Accept-Language: %s\r\n"
			 "X-Apple-Requesting-Bundle-Id: com.apple.android.music\r\n"
			 "X-Apple-Requesting-Bundle-Version: %s\r\n"
			 "X-Apple-Store-Front: %s\r\n"
			 "X-Dsid: %s\r\n"
			 "X-Token: %s\r\n"
			 "X-Apple-AMD: %s\r\n"
			 "X-Apple-AMD-M: %s\r\n"
			 "Cookie: %s\r\n",
			 locale_for_storefront(storefront), dev->user_agent, storefront, dsid, password_token,
			 amd, amd_m, cookies);
	ok = store_http(bag->create_music_token_url, "POST", hdrs, dev->user_agent, body,
					strlen(body), "application/json; charset=UTF-8", &r, error, error_size);
	free(hdrs);
	if (!ok || r.status != 200) {
		if (error && error_size && !error[0]) {
			snprintf(error, error_size, "ampstore_music_token_http_%d", r.status);
		}
		store_reply_free(&r);
		return false;
	}
	char mut[2048] = "";
	if (r.cookies[0]) {
		cookie_jar_merge(cookies, cookies_size, r.cookies);
	}
	if (!json_or_plist_get_token(&r, mut, sizeof(mut))) {
		store_reply_free(&r);
		snprintf(error, error_size, "ampstore_music_token_missing");
		return false;
	}
	store_reply_free(&r);
	if (music_token && music_token_size) {
		snprintf(music_token, music_token_size, "%s", mut);
	}
	return true;
}

typedef struct {
	char dsid[128];
	char password_token[1024];
	char storefront[128];
	char guid[128];
	char cookies[4096];
} store_login_result_t;

static ampstore_result_t login_attempt(adi_device_t *dev, const store_bag_t *bag,
									   const sap_session_t *sap, const char *apple_id,
									   const char *password, const char *code, bool is_2fa,
									   store_login_result_t *out, int *security_code, char *error,
									   size_t error_size, bool *saw_sp, uint8_t *spim,
									   size_t *spim_len) {
	*saw_sp = false;
	*spim_len = 0;
	*security_code = 0;
	char *body = NULL;
	size_t body_len = 0;
	if (!build_plist_login_body(apple_id, password, code, dev->guid, is_2fa, &body, &body_len)) {
		snprintf(error, error_size, "amp_out_of_memory");
		return AMPSTORE_FAILED;
	}
	uint8_t sig[600];
	size_t sig_len = 0;
	if (!sap_sign(sap, (const uint8_t *)body, body_len, sig, &sig_len)) {
		free(body);
		snprintf(error, error_size, "ampstore_sign");
		return AMPSTORE_FAILED;
	}
	char *sig_b64 = b64_encode_alloc(sig, sig_len);
	if (!sig_b64) {
		free(body);
		snprintf(error, error_size, "amp_out_of_memory");
		return AMPSTORE_FAILED;
	}
	char amd[256] = "", amd_m[256] = "";
	if (!device_headers(dev, (int64_t)time(NULL), amd, sizeof(amd), amd_m, sizeof(amd_m), error,
						error_size)) {
		free(sig_b64);
		free(body);
		return AMPSTORE_FAILED;
	}
	char lang[64];
	snprintf(lang, sizeof(lang), "Accept-Language: %s\r\n", locale_for_storefront(dev->storefront));
	size_t hcap = strlen(sig_b64) + strlen(amd) + strlen(amd_m) + strlen(dev->storefront) +
				  strlen(out->cookies) + 1024;
	char *hdrs = malloc(hcap);
	if (!hdrs) {
		free(sig_b64);
		free(body);
		snprintf(error, error_size, "amp_out_of_memory");
		return AMPSTORE_FAILED;
	}
	int h = snprintf(hdrs, hcap,
					 "%s"
					 "X-Apple-Store-Front: %s\r\n"
					 "X-Apple-ActionSignature: %s\r\n",
					 lang, dev->storefront, sig_b64);
	if (amd[0]) {
		h += snprintf(hdrs + h, hcap - (size_t)h, "X-Apple-AMD: %s\r\n", amd);
	}
	if (amd_m[0]) {
		h += snprintf(hdrs + h, hcap - (size_t)h, "X-Apple-AMD-M: %s\r\n", amd_m);
	}
	if (out->cookies[0]) {
		snprintf(hdrs + h, hcap - (size_t)h, "Cookie: %s\r\n", out->cookies);
	}
	free(sig_b64);
	store_http_reply_t r;
	bool ok = store_http(bag->auth_url, "POST", hdrs, dev->user_agent, body, body_len,
						 "application/x-apple-plist", &r, error, error_size);
	free(hdrs);
	memset(body, 0, body_len);
	free(body);
	if (!ok) {
		store_reply_free(&r);
		return AMPSTORE_FAILED;
	}
	cookie_jar_merge(out->cookies, sizeof(out->cookies), r.cookies);
	plist_t p;
	bool parsed = plist_parse(r.body, r.body_len, &p);
	if (r.status != 200) {
		if (error && error_size && !error[0]) {
			snprintf(error, error_size, "ampstore_auth_http_%d", r.status);
		}
		if (parsed) {
			plist_free(&p);
		}
		store_reply_free(&r);
		return AMPSTORE_FAILED;
	}
	if (!parsed) {
		store_reply_free(&r);
		snprintf(error, error_size, "ampstore_auth_plist");
		return AMPSTORE_FAILED;
	}
	collect_body_cookies_plist(&p, out->cookies, sizeof(out->cookies));
	char customer[512] = "", failure[128] = "", action_kind[128] = "";
	plist_node_text(&p, plist_get(&p, "customerMessage"), customer, sizeof(customer));
	plist_node_text(&p, plist_get(&p, "failureType"), failure, sizeof(failure));
	int act = plist_get(&p, "action");
	if (act >= 0) {
		plist_node_text(&p, plist_get_in(&p, act, "kind"), action_kind, sizeof(action_kind));
	}
	char amd_action[64] = "";
	bool has_amd_action = header_get(r.headers, "X-Apple-AMD-Action", amd_action,
									 sizeof(amd_action));
	bool sp = (has_amd_action && strcasecmp(amd_action, "SP") == 0) ||
			  strncmp(customer, "AMD-Action::SP", 14) == 0;
	if (sp) {
		char amd_data[2048] = "";
		if (header_get(r.headers, "X-Apple-AMD-Data", amd_data, sizeof(amd_data))) {
			uint8_t decoded[512];
			size_t decoded_len = 0;
			if (b64_decode_into(amd_data, decoded, sizeof(decoded), &decoded_len) &&
				decoded_len <= 512) {
				memcpy(spim, decoded, decoded_len);
				*spim_len = decoded_len;
				*saw_sp = true;
			}
		}
		plist_free(&p);
		store_reply_free(&r);
		if (!*saw_sp) {
			snprintf(error, error_size, "ampstore_sp_missing");
			return AMPSTORE_FAILED;
		}
		return AMPSTORE_FAILED;
	}
	char dsid[128] = "", pt[1024] = "";
	plist_node_text(&p, plist_get(&p, "dsPersonId"), dsid, sizeof(dsid));
	plist_node_text(&p, plist_get(&p, "passwordToken"), pt, sizeof(pt));
	long long ecode = plist_node_int(&p, plist_get(&p, "errorCode"));
	if (ecode) {
		*security_code = (int)ecode;
	}
	char next_sf[128] = "";
	header_get(r.headers, "X-Set-Apple-Store-Front", next_sf, sizeof(next_sf));
	if (next_sf[0]) {
		snprintf(out->storefront, sizeof(out->storefront), "%s", next_sf);
	}
	bool needs_2fa = ecode == -22947 ||
					 ((!failure[0]) && strcmp(customer, "MZFinance.BadLogin.Configurator_message") == 0);
	plist_free(&p);
	store_reply_free(&r);
	if (needs_2fa || !dsid[0] || !pt[0]) {
		if (needs_2fa && !is_2fa) {
			return AMPSTORE_NEED_2FA;
		}
		if (needs_2fa) {
			snprintf(error, error_size, "ampstore_2fa_rejected");
		} else {
			if (error && error_size && !error[0]) {
				snprintf(error, error_size, "ampstore_store_refused");
			}
		}
		return AMPSTORE_FAILED;
	}
	snprintf(out->dsid, sizeof(out->dsid), "%s", dsid);
	snprintf(out->password_token, sizeof(out->password_token), "%s", pt);
	snprintf(out->guid, sizeof(out->guid), "%s", dev->guid);
	(void)action_kind;
	return AMPSTORE_OK;
}

ampstore_result_t ampstore_login(const char *apple_id, const char *password, const char *code,
								 bool is_2fa, ampstore_session_t *out, int *security_code,
								 char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (security_code) {
		*security_code = 0;
	}
	if (!apple_id || !apple_id[0] || !password || !password[0] || !out) {
		snprintf(error, error_size, "ampstore_bad_args");
		return AMPSTORE_FAILED;
	}
	memset(out, 0, sizeof(*out));
	adi_device_t dev;
	device_load(&dev);
	store_bag_t bag;
	if (!bag_fetch(&dev, &bag, error, error_size)) {
		return AMPSTORE_FAILED;
	}
	store_login_result_t lr;
	memset(&lr, 0, sizeof(lr));
	snprintf(lr.storefront, sizeof(lr.storefront), "%s", dev.storefront);
	sap_session_t sap;
	if (!open_sap_session(&dev, &bag, &sap, (int64_t)time(NULL), lr.cookies, sizeof(lr.cookies),
						  error, error_size)) {
		return AMPSTORE_FAILED;
	}
	for (int round = 0; round < 3; round++) {
		bool saw_sp = false;
		uint8_t spim[512];
		size_t spim_len = 0;
		ampstore_result_t res = login_attempt(&dev, &bag, &sap, apple_id, password, code, is_2fa,
											  &lr, security_code, error, error_size, &saw_sp, spim,
											  &spim_len);
		if (res == AMPSTORE_OK) {
			break;
		}
		if (saw_sp && !dev.has_state) {
			adi_state_t st;
			if (!provision_store_from_spim(&dev, &bag, spim, spim_len, &st, error, error_size)) {
				return AMPSTORE_FAILED;
			}
			dev.state = st;
			dev.has_state = true;
			if (lr.storefront[0]) {
				snprintf(dev.storefront, sizeof(dev.storefront), "%s", lr.storefront);
			}
			if (!device_save(&dev)) {
				snprintf(error, error_size, "ampstore_no_card");
				return AMPSTORE_FAILED;
			}
			// retry the same login attempt now that AMD headers are available
			continue;
		}
		if (res == AMPSTORE_NEED_2FA) {
			if (lr.storefront[0]) {
				snprintf(dev.storefront, sizeof(dev.storefront), "%s", lr.storefront);
				(void)device_save(&dev);
			}
			return AMPSTORE_NEED_2FA;
		}
		return AMPSTORE_FAILED;
	}
	char storefront[128];
	snprintf(storefront, sizeof(storefront), "%s",
			 lr.storefront[0] ? lr.storefront : dev.storefront);
	snprintf(dev.storefront, sizeof(dev.storefront), "%s", storefront);
	(void)device_save(&dev);
	char api_tok[2048] = "", mut[2048] = "";
	if (!exchange_tokens(&dev, &bag, &sap, lr.dsid, lr.password_token, storefront, lr.cookies,
						 sizeof(lr.cookies), lr.guid[0] ? lr.guid : dev.guid, api_tok,
						 sizeof(api_tok), mut, sizeof(mut), error, error_size)) {
		return AMPSTORE_FAILED;
	}
	snprintf(out->dsid, sizeof(out->dsid), "%s", lr.dsid);
	snprintf(out->password_token, sizeof(out->password_token), "%s", lr.password_token);
	snprintf(out->storefront, sizeof(out->storefront), "%s", storefront);
	snprintf(out->cookies, sizeof(out->cookies), "%s", lr.cookies);
	snprintf(out->guid, sizeof(out->guid), "%s", lr.guid[0] ? lr.guid : dev.guid);
	snprintf(out->user_agent, sizeof(out->user_agent), "%s", dev.user_agent);
	snprintf(out->dev_token, sizeof(out->dev_token), "%s", api_tok);
	snprintf(out->music_user_token, sizeof(out->music_user_token), "%s", mut);
	return AMPSTORE_OK;
}

bool ampstore_tokens(const ampstore_session_t *session, char *dev_token, size_t dev_size,
					 char *music_user_token, size_t music_size, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!session || !session->dsid[0] || !session->password_token[0] || !dev_token || !music_user_token) {
		snprintf(error, error_size, "ampstore_bad_args");
		return false;
	}
	adi_device_t dev;
	if (!device_load(&dev)) {
		snprintf(error, error_size, "ampstore_no_device");
		return false;
	}
	if (session->storefront[0]) {
		snprintf(dev.storefront, sizeof(dev.storefront), "%s", session->storefront);
	}
	if (session->user_agent[0]) {
		snprintf(dev.user_agent, sizeof(dev.user_agent), "%s", session->user_agent);
	}
	store_bag_t bag;
	if (!bag_fetch(&dev, &bag, error, error_size)) {
		return false;
	}
	char jar[4096];
	snprintf(jar, sizeof(jar), "%s", session->cookies);
	sap_session_t sap;
	if (!open_sap_session(&dev, &bag, &sap, (int64_t)time(NULL), jar, sizeof(jar), error,
						  error_size)) {
		return false;
	}
	return exchange_tokens(&dev, &bag, &sap, session->dsid, session->password_token,
						   session->storefront[0] ? session->storefront : dev.storefront, jar,
						   sizeof(jar), session->guid[0] ? session->guid : dev.guid, dev_token,
						   dev_size, music_user_token, music_size, error, error_size);
}

bool ampstore_amd_headers(char *amd, size_t amd_size, char *amd_m, size_t amd_m_size,
						  char *error, size_t error_size) {
	if (amd && amd_size) {
		amd[0] = '\0';
	}
	if (amd_m && amd_m_size) {
		amd_m[0] = '\0';
	}
	adi_device_t dev;
	if (!device_load(&dev) || !dev.has_state) {
		return false;
	}
	return device_headers(&dev, (int64_t)time(NULL), amd, amd_size, amd_m, amd_m_size, error,
						  error_size);
}

bool ampstore_sign_data(const char *data, size_t len, char *sig_b64, size_t sig_size,
						char *error, size_t error_size) {
	if (sig_b64 && sig_size) {
		sig_b64[0] = '\0';
	}
	adi_device_t dev;
	if (!device_load(&dev) || !dev.has_state) {
		snprintf(error, error_size, "ampstore_no_device");
		return false;
	}
	store_bag_t bag;
	if (!bag_fetch(&dev, &bag, error, error_size)) {
		return false;
	}
	char jar[256] = "";
	sap_session_t sap;
	if (!open_sap_session(&dev, &bag, &sap, (int64_t)time(NULL), jar, sizeof(jar), error,
						  error_size)) {
		return false;
	}
	uint8_t sig[600];
	size_t sig_len = 0;
	if (!sap_sign(&sap, (const uint8_t *)data, len, sig, &sig_len)) {
		snprintf(error, error_size, "ampstore_sign");
		return false;
	}
	char *b = b64_encode_alloc(sig, sig_len);
	if (!b) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	snprintf(sig_b64, sig_size, "%s", b);
	free(b);
	return true;
}
