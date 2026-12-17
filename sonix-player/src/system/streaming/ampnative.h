#ifndef AMPNATIVE_H
#define AMPNATIVE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The native sign-in: the Android Apple Music Store flow (SAP action signing,
// local ADI/Store provisioning, AMD headers) and the media token exchange,
// run on the player itself. Nothing translated -- the same requests the
// Android app sends, made with the player's own sockets.
//
// What a sign-in leaves behind on the card is the session: the Store identity
// (DSID, password token, Store-Front, cookies), the device GUID/user agent,
// and the developer + media-user tokens minted from it. Those tokens are what
// the per-account catalog, lyrics and playback answers need.

typedef enum {
	AMPNATIVE_OK = 0,   // signed in, no second factor asked
	AMPNATIVE_2FA,      // a code from a trusted device is wanted next
	AMPNATIVE_FAILED,
} ampnative_result_t;

// Where the card is: the session lives under <root>/.local/amp-account.
void ampnative_set_root(const char *sd_root);

// Signs in with the typed Apple ID and password. Both are wiped by the
// caller as soon as this returns. On AMPNATIVE_2FA the session state is
// kept and ampnative_2fa finishes the flow with the code.
ampnative_result_t ampnative_signin(const char *apple_id, const char *password, char *error,
									size_t error_size);

// The six-digit code from a trusted device. The identity is validated with
// it, then the sign-in runs again -- the server remembers the second factor.
ampnative_result_t ampnative_2fa(const char *apple_id, const char *password, const char *code,
								 char *error, size_t error_size);

// True when the card holds a session.
bool ampnative_signed_in(void);

// The music app token, fetched fresh from the session (the token is what
// the per-account catalog calls carry). False when there is no session or
// the token cannot be had.
bool ampnative_music_token(char *out, size_t out_size, char *error, size_t error_size);

// Forgets the session on the card.
void ampnative_logout(void);

// The per-account catalog's two tokens, minted on demand from the card's
// session cookies: the developer ("media API") token and the music user
// token that rides beside it. False when there is no session or the
// minting fails; `error` says which.
typedef struct {
	char dev_token[2048];
	char music_user_token[2048];
	char dsid[128];
	bool authenticated;
} ampnative_me_t;
bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size);

// Fetches the FairPlay CKC for one track: the WebPlayback license endpoint for
// skd://itunes.apple.com/afs_... keys (the media user token alone), or Apple's
// /music/fps endpoint for enhanced-HLS skd://itunes.apple.com/p... keys (the
// Store session cookies from sign-in). `spc` is the binary SPC v2 request; the
// decoded CKC bytes are malloc'd in `*ckc` and owned by the caller.
bool ampnative_fps_license(const char *adam_id, const char *key_uri, const uint8_t *spc,
						   size_t spc_len, uint8_t **ckc, size_t *ckc_len, char *error,
						   size_t error_size);

#endif // AMPNATIVE_H
