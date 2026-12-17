#ifndef AMPSTORE_H
#define AMPSTORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Android Apple Music (6.5.3) native Store sign-in: device identity and local
// ADI provisioning, SAP action signing, Store login/2FA, and the AMP API/media
// token exchange. Everything runs in C on the player; no guest runtime and no
// third-party anisette server.

typedef struct {
	char dsid[128];
	char password_token[1024];
	char storefront[128];
	char cookies[4096];
	char guid[128];
	char user_agent[192];
	char dev_token[2048];
	char music_user_token[2048];
} ampstore_session_t;

typedef enum {
	AMPSTORE_OK = 0,
	AMPSTORE_NEED_2FA,
	AMPSTORE_FAILED,
} ampstore_result_t;

// Where the card is: device identity/profile live under
// <root>/.local/amp-account/device.txt.
void ampstore_set_root(const char *sd_root);

// Android Apple Music sign-in. `code` may be NULL/empty for attempt 1; on
// AMPSTORE_NEED_2FA call again with the six-digit code and is_2fa=true.
// `security_code` is Apple's -22947 code when the Store asks for 2FA (or 0).
ampstore_result_t ampstore_login(const char *apple_id, const char *password, const char *code,
								 bool is_2fa, ampstore_session_t *out, int *security_code,
								 char *error, size_t error_size);

// Exchanges the stored Store session for a fresh AMP developer token and
// media-user token using the device's SAP session.
bool ampstore_tokens(const ampstore_session_t *session, char *dev_token, size_t dev_size,
					 char *music_user_token, size_t music_size, char *error, size_t error_size);

// Fresh X-Apple-AMD / X-Apple-AMD-M headers from the persisted Store device
// profile (empty strings when no profile has been provisioned yet).
bool ampstore_amd_headers(char *amd, size_t amd_size, char *amd_m, size_t amd_m_size,
						  char *error, size_t error_size);

// Signs an arbitrary request body with the persisted device's SAP action key
// (X-Apple-ActionSignature base64), opening a SAP session if needed.
bool ampstore_sign_data(const char *data, size_t len, char *sig_b64, size_t sig_size,
						char *error, size_t error_size);

#endif // AMPSTORE_H
