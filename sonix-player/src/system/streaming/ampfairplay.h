#ifndef AMPFAIRPLAY_H
#define AMPFAIRPLAY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Native FairPlay Streaming for Apple Music.
//
// Builds a production SPC v2 message (the same exchange the Android client
// performs), unwraps Apple's CKC reply with the session materials, and yields
// the AES-128-CBC content key and IV used by the samples. No Apple libraries,
// no emulated runtime, no persistent-key blob.

typedef struct {
	uint8_t sk[16];
	uint8_t r1[44];
	uint8_t anti_replay_seed[16];
} ampfairplay_spc_materials_t;

typedef struct {
	uint8_t key[16];
	uint8_t iv[16];
} ampfairplay_key_t;

#define AMPFAIRPLAY_SPC_MAX 8192
#define AMPFAIRPLAY_CKC_MAX 16384

// Builds one SPC v2 request for `key_uri` and `adam_id`. The returned buffer is
// malloc'd and owned by the caller; the materials are needed to unwrap the CKC.
// Returns false with `error` filled on failure.
bool ampfairplay_build_spc(const char *key_uri, const char *adam_id, uint8_t **spc,
						   size_t *spc_len, ampfairplay_spc_materials_t *materials,
						   char *error, size_t error_size);

// Decrypts a CKC (the decoded bytes of the base64 "ckc"/"license" field) into
// the playable AES-128-CBC key/IV.
bool ampfairplay_unwrap_ckc(const uint8_t *ckc, size_t ckc_len,
							const ampfairplay_spc_materials_t *materials,
							ampfairplay_key_t *key, char *error, size_t error_size);

// The FairPlay device GUID (111 characters) for the player's fixed Android
// identity. Exposed for the FPS request body.
const char *ampfairplay_guid(void);

// Decrypts a FairPlay sample's protected bytes in place with the key/IV from
// CKC. Only whole 16-byte blocks are decrypted; a trailing partial block stays
// plaintext. The CBC IV resets at the start of every sample.
void ampfairplay_decrypt_sample(const ampfairplay_key_t *key, uint8_t *data, size_t len);

// Inverse of decrypt_sample, for host tests that build FairPlay-protected
// fixtures (whole 16-byte blocks only).
void ampfairplay_encrypt_sample(const ampfairplay_key_t *key, uint8_t *data, size_t len);

// Raw AES-128 block helpers shared with the native Store/SAP sign-in.
void ampfairplay_aes128_encrypt_block(const uint8_t key[16], uint8_t block[16]);
void ampfairplay_aes128_decrypt_block(const uint8_t key[16], uint8_t block[16]);

// Exposed for host tests: the client-side D(R2) derivation.
void ampfairplay_dask(const uint8_t r2[21], uint8_t dask[16]);

#endif // AMPFAIRPLAY_H
