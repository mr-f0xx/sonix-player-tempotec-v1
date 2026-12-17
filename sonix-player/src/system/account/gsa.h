#ifndef GSA_H
#define GSA_H

// The GrandSlam client: Apple ID sign-in spoken natively -- SRP-6a (srp.c)
// framed in XML plist (plistxml.c) over the player's own HTTP stack. No
// Apple code runs for any of this.

#include <stdbool.h>
#include <stddef.h>

#include <stdint.h>

#include "srp.h"

// The anisette headers every GrandSlam request carries. They come from the
// anisette module, which assembles the full ten the protocol wants: the
// machine data fetched from the configured anisette server, and the rest
// derived on the device.
#define GSA_ANISETTE_MAX 12

// The identity the GrandSlam route accepts: Apple's fraud detection of
// October 2026 refuses anisette provisioned through the Android ADI when
// The client identity Apple's GrandSlam reads. Since 2026-10 the OTP and
// the claimed identity are validated as a pair: the identity must match
// whatever machine profile the anisette server's ADI was provisioned
// under, so the working value is always the server's /v3/client_info
// answer. The two macros below are only offline fallbacks.
#define GSA_CLIENT_INFO \
	"<PC> <Windows;6.2(0,0);9200> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
#define GSA_CLIENT_INFO_MAC \
	"<MacBookPro13,2> <macOS;13.1;22C65> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
// The iTunes claim rides the October 2026 wave of sign-in refusals
// (-80045, -22411, edge 503s): accounts the akd identities draw a fraud
// verdict on go through as the desktop iTunes client. The user agent
// pairs with it -- an old CFNetwork, the one iTunes 12.7 for Windows
// shipped -- and the pair is what the edge cross-checks.
#define GSA_CLIENT_INFO_ITUNES \
	"<PC> <Windows;6.2(0,0);9200> <com.apple.AuthKit/1 (com.apple.iTunes/12.12.4.1)>"
#define GSA_USER_AGENT_ITUNES "akd/1.0 CFNetwork/808.1.4"

typedef struct {
	char key[64];
	char value[512];
} gsa_anisette_kv_t;

typedef struct {
	gsa_anisette_kv_t kv[GSA_ANISETTE_MAX];
	int count;
	// The user agent of the server that minted the one-time password. The
	// OTP and the identity are validated as a pair, and the pair includes
	// the client self-description the server vouches for: the request's
	// User-Agent says the same thing its /v3/client_info did.
	char user_agent[128];
} gsa_anisette_t;

typedef enum {
	GSA_OK = 0,          // signed in, no second factor asked
	GSA_NEEDS_2FA_TOTP,  // trusted-device code
	GSA_NEEDS_2FA_SMS,   // sms code
	GSA_FAILED,
} gsa_result_t;

typedef struct {
	gsa_result_t result;
	char error[192];
	char adsid[128];
	char idms_token[1024]; // GsIdmsToken, the identity token for the 2FA hop
	char pt_token[1024];   // PasswordToken from the spd, when present
	// The init answer's pieces, what the complete step consumes: the caller
	// runs init once and the complete reuses its session -- the server
	// refuses a second init that carries the same A.
	char session[512]; // the c cookie the init hands out
	uint8_t salt[64];
	int salt_len;
	uint8_t b_pub[256];
	int b_len;
	long long iters;
	char sp[16]; // the password protocol the server picked: s2k or s2k_fo
	// The session cookies both GrandSlam POSTs set: the media API's token
	// service wants this jar back verbatim on its two calls.
	char cookies[3072];
	// The session's own keys from the spd, what the app-token requests sign
	// with. Zeroed after use by the caller that is done with them.
	uint8_t sk[64];
	int sk_len;
	uint8_t c[256]; // Apple's c runs 168 bytes; 64 clipped it to nothing
	int c_len;
	// The SRP session the complete established. The second factor does not
	// open a new one: the validate marks THIS session, and the re-complete
	// replays its M1 to bring the cookies home.
	srp_session_t srp;
	bool has_srp;
} gsa_login_t;

// The two sign-in steps. `a` is the caller's 32 random bytes. Init keeps
// the server's answer (the session cookie, the salt, B, the iterations) in
// `out`; complete consumes them -- the server refuses a second init with
// the same A, so the pair is one-shot.
bool gsa_login_init(const gsa_anisette_t *anisette, const char *username, const uint8_t *a,
					size_t a_len, gsa_login_t *out, char *error, size_t error_size);
bool gsa_login_complete(const gsa_anisette_t *anisette, const char *username,
						const char *password, const uint8_t *a, size_t a_len,
						gsa_login_t *out, char *error, size_t error_size);

// The complete again, over the SAME SRP session the first one opened: the
// validate marks that session as second-factor-passed, and this replay is
// what Apple answers with the full payload -- the cookies included. The
// login struct must carry has_srp from a complete that asked for the code.
bool gsa_login_recomplete(const gsa_anisette_t *anisette, const char *username,
						  gsa_login_t *out, char *error, size_t error_size);

// The second factor: the six-digit code from a trusted device.
bool gsa_2fa_totp(const gsa_anisette_t *anisette, const gsa_login_t *login, const char *code,
				  char *error, size_t error_size, char *collect_cookies,
				  size_t collect_cookies_size);

// Triggers the second-factor code push to the account's trusted devices:
// the /auth/verify/trusteddevice hop the real clients call once the SRP
// login answers with the second-factor ask. `adsid` + `idms` are the
// identity the pending sign-in issued.
bool gsa_2fa_request_code(const gsa_anisette_t *anisette, const char *adsid,
						  const char *idms, char *error, size_t error_size);

// The app token an Apple service rides on, the "apptokens" operation: asked
// with the session's identity (adsid + GsIdmsToken) and signed with the
// session key, it returns the token `app_name` recognises. The music app's
// name is what the per-account catalog token comes through.
bool gsa_app_token(const gsa_anisette_t *anisette, const gsa_login_t *login,
				   const char *app_name, char *out, size_t out_size, char *error,
				   size_t error_size);

// The media API's two tokens, minted from the login's cookie jar exactly the
// way the Android client's own request context does it: the developer
// ("media API") token from sf-api-token-service, then the per-account music
// user token asserted against it. `guid` is the device id the anisette set
// already carries.
bool gsa_media_tokens(const gsa_anisette_t *anisette, const char *cookies,
					  const char *guid, char *dev, size_t dev_size, char *mus,
					  size_t mus_size, char *error, size_t error_size);

#endif /* GSA_H */
