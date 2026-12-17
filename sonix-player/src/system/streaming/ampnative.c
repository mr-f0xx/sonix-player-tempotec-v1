#include "ampnative.h"

#include "src/system/account/gsa.h"
#include "src/system/account/plistxml.h"
#include "src/system/core/base64.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"
#include "ampfairplay.h"
#include "ampstore.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

// The session on the card is four things: the identity pair, the session
// keys, and the music token. Everything but the music token is long-lived;
// the token is fetched fresh, the way a one-time password would not be.

#define AMPNATIVE_DIR ".local/amp-account"
#define MUSIC_APP_NAME "com.apple.music.gnome"

static char account_root[512];
static bool root_ready;

void ampnative_set_root(const char *sd_root) {
	snprintf(account_root, sizeof(account_root), "%s", sd_root && sd_root[0] ? sd_root : "");
	root_ready = account_root[0] != '\0';
	ampstore_set_root(account_root);
}

static void session_path(char *out, size_t size) {
	snprintf(out, size, "%s/" AMPNATIVE_DIR "/session.txt", account_root);
}

// The session file, one key per line. The GsIdmsToken runs long, so the
// lines are read generously.
typedef struct {
	char adsid[128];
	char idms[1024];
	char pt[1024];
	char music[2048];
	uint8_t sk[64];
	int sk_len;
	uint8_t c[256]; // Apple's c runs 168 bytes; 64 clipped it to nothing
	int c_len;
	char cookies[4096];
	// The Store session that /music/fps and the WebPlayback endpoint judge:
	// the Android Apple Music Store login sets these (mz_at0, mz_at_ssl,
	// X-Dsid, amp, ...), plus the Store password token and Store-Front value.
	char store_cookies[4096];
	char store_pt[1024];
	char store_dsid[128];
	char storefront[128];
	char dev_token[2048];
	char music_user_token[2048];
	char user_agent[192];
	char guid[128];
} native_session_t;

static void hex_encode(const uint8_t *in, size_t len, char *out, size_t out_size) {
	for (size_t i = 0; i < len && (i * 2 + 2) < out_size; i++) {
		snprintf(out + i * 2, 3, "%02x", in[i]);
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

static bool hex_decode(const char *in, uint8_t *out, size_t out_size, size_t *out_len) {
	size_t n = 0;
	for (size_t i = 0; in[i] && in[i + 1] && n < out_size; i += 2) {
		int hi = hex_val(in[i]), lo = hex_val(in[i + 1]);
		if (hi < 0 || lo < 0) {
			return false;
		}
		out[n++] = (uint8_t)(hi * 16 + lo);
	}
	*out_len = n;
	return n > 0;
}

static bool session_save(const native_session_t *s) {
	if (!root_ready) {
		return false;
	}
	char dir[640];
	if (mkdir(account_root, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	snprintf(dir, sizeof(dir), "%s/.local", account_root);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	snprintf(dir, sizeof(dir), "%s/" AMPNATIVE_DIR, account_root);
	if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
		return false;
	}
	char path[768];
	session_path(path, sizeof(path));
	char tmp[800];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "w");
	if (!f) {
		return false;
	}
	char sk_hex[129], c_hex[2 * sizeof(((native_session_t *)0)->c) + 1];
	hex_encode(s->sk, (size_t)s->sk_len, sk_hex, sizeof(sk_hex));
	hex_encode(s->c, (size_t)s->c_len, c_hex, sizeof(c_hex));
	fprintf(f, "adsid=%s\nidms=%s\npt=%s\nmusic=%s\nsk=%s\nc=%s\n", s->adsid, s->idms, s->pt,
			s->music, sk_hex, c_hex);
	fprintf(f, "store_pt=%s\nstore_dsid=%s\nstorefront=%s\n", s->store_pt, s->store_dsid,
			s->storefront);
	fprintf(f, "dev=%s\nmus=%s\n", s->dev_token, s->music_user_token);
	fprintf(f, "user_agent=%s\n", s->user_agent);
	fprintf(f, "guid=%s\n", s->guid);
	fprintf(f, "cookies=%s\n", s->cookies);
	fprintf(f, "store_cookies=%s\n", s->store_cookies);
	bool ok = fclose(f) == 0;
	if (ok) {
		ok = rename(tmp, path) == 0;
	}
	if (!ok) {
		remove(tmp);
	}
	return ok;
}

static bool session_load(native_session_t *s) {
	memset(s, 0, sizeof(*s));
	if (!root_ready) {
		return false;
	}
	char path[768];
	session_path(path, sizeof(path));
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	char line[4600];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *eq = strchr(line, '=');
		if (!eq) {
			continue;
		}
		*eq = '\0';
		const char *value = eq + 1;
		if (strcmp(line, "adsid") == 0) {
			snprintf(s->adsid, sizeof(s->adsid), "%s", value);
		} else if (strcmp(line, "idms") == 0) {
			snprintf(s->idms, sizeof(s->idms), "%s", value);
		} else if (strcmp(line, "pt") == 0) {
			snprintf(s->pt, sizeof(s->pt), "%s", value);
		} else if (strcmp(line, "music") == 0) {
			snprintf(s->music, sizeof(s->music), "%s", value);
		} else if (strcmp(line, "sk") == 0) {
			size_t len = 0;
			hex_decode(value, s->sk, sizeof(s->sk), &len);
			s->sk_len = (int)len;
		} else if (strcmp(line, "c") == 0) {
			size_t len = 0;
			hex_decode(value, s->c, sizeof(s->c), &len);
			s->c_len = (int)len;
		} else if (strcmp(line, "store_pt") == 0) {
			snprintf(s->store_pt, sizeof(s->store_pt), "%s", value);
		} else if (strcmp(line, "store_dsid") == 0) {
			snprintf(s->store_dsid, sizeof(s->store_dsid), "%s", value);
		} else if (strcmp(line, "storefront") == 0) {
			snprintf(s->storefront, sizeof(s->storefront), "%s", value);
		} else if (strcmp(line, "dev") == 0) {
			snprintf(s->dev_token, sizeof(s->dev_token), "%s", value);
		} else if (strcmp(line, "mus") == 0) {
			snprintf(s->music_user_token, sizeof(s->music_user_token), "%s", value);
		} else if (strcmp(line, "user_agent") == 0) {
			snprintf(s->user_agent, sizeof(s->user_agent), "%s", value);
		} else if (strcmp(line, "guid") == 0) {
			snprintf(s->guid, sizeof(s->guid), "%s", value);
		} else if (strcmp(line, "cookies") == 0) {
			snprintf(s->cookies, sizeof(s->cookies), "%s", value);
		} else if (strcmp(line, "store_cookies") == 0) {
			snprintf(s->store_cookies, sizeof(s->store_cookies), "%s", value);
		}
	}
	fclose(f);
	return (s->adsid[0] && s->idms[0]) ||
		   (s->store_dsid[0] && s->store_pt[0] && s->store_cookies[0]);
}

// A file alone is not a session: the second-factor-pending state saves one
// too (identity, no cookies), and calling that signed in would gate the
// page on nothing -- the account row said signed in while every call
// answered "no session", and the sign-in row hid behind the lie.
bool ampnative_signed_in(void) {
	native_session_t s;
	return session_load(&s) && s.store_dsid[0] && s.store_pt[0] && s.store_cookies[0];
}

static bool session_from_store(const ampstore_session_t *src, native_session_t *dst) {
	memset(dst, 0, sizeof(*dst));
	snprintf(dst->store_dsid, sizeof(dst->store_dsid), "%s", src->dsid);
	snprintf(dst->store_pt, sizeof(dst->store_pt), "%s", src->password_token);
	snprintf(dst->storefront, sizeof(dst->storefront), "%s", src->storefront);
	snprintf(dst->store_cookies, sizeof(dst->store_cookies), "%s", src->cookies);
	snprintf(dst->cookies, sizeof(dst->cookies), "%s", src->cookies);
	snprintf(dst->adsid, sizeof(dst->adsid), "%s", src->dsid);
	snprintf(dst->dev_token, sizeof(dst->dev_token), "%s", src->dev_token);
	snprintf(dst->music_user_token, sizeof(dst->music_user_token), "%s", src->music_user_token);
	snprintf(dst->user_agent, sizeof(dst->user_agent), "%s", src->user_agent);
	snprintf(dst->guid, sizeof(dst->guid), "%s", src->guid);
	return session_save(dst);
}

ampnative_result_t ampnative_signin(const char *apple_id, const char *password, char *error,
									size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!apple_id || !apple_id[0] || !password || !password[0]) {
		snprintf(error, error_size, "ampnative_bad_args");
		return AMPNATIVE_FAILED;
	}
	ampstore_session_t ss;
	int security_code = 0;
	ampstore_result_t r = ampstore_login(apple_id, password, NULL, false, &ss, &security_code,
										 error, error_size);
	if (r == AMPSTORE_NEED_2FA) {
		if (security_code) {
			fprintf(stderr, "ampnative: Android Store asked for 2FA (code %d)\n", security_code);
		}
		return AMPNATIVE_2FA;
	}
	if (r != AMPSTORE_OK) {
		memset(&ss, 0, sizeof(ss));
		return AMPNATIVE_FAILED;
	}
	native_session_t s;
	bool saved = session_from_store(&ss, &s);
	memset(&ss, 0, sizeof(ss));
	memset(&s, 0, sizeof(s));
	if (!saved) {
		snprintf(error, error_size, "ampnative_no_card");
		return AMPNATIVE_FAILED;
	}
	return AMPNATIVE_OK;
}

ampnative_result_t ampnative_2fa(const char *apple_id, const char *password, const char *code,
								 char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!apple_id || !apple_id[0] || !password || !password[0] || !code || !code[0]) {
		snprintf(error, error_size, "ampnative_bad_args");
		return AMPNATIVE_FAILED;
	}
	ampstore_session_t ss;
	int security_code = 0;
	ampstore_result_t r = ampstore_login(apple_id, password, code, true, &ss, &security_code,
										 error, error_size);
	if (r == AMPSTORE_NEED_2FA) {
		snprintf(error, error_size, "ampnative_2fa_needed");
		return AMPNATIVE_2FA;
	}
	if (r != AMPSTORE_OK) {
		memset(&ss, 0, sizeof(ss));
		return AMPNATIVE_FAILED;
	}
	native_session_t s;
	bool saved = session_from_store(&ss, &s);
	memset(&ss, 0, sizeof(ss));
	memset(&s, 0, sizeof(s));
	if (!saved) {
		snprintf(error, error_size, "ampnative_no_card");
		return AMPNATIVE_FAILED;
	}
	return AMPNATIVE_OK;
}

bool ampnative_music_token(char *out, size_t out_size, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!out || !out_size) {
		return false;
	}
	out[0] = '\0';
	native_session_t s;
	if (!session_load(&s) || (!s.music[0] && !s.music_user_token[0])) {
		snprintf(error, error_size, "ampnative_no_session");
		return false;
	}
	snprintf(out, out_size, "%s", s.music[0] ? s.music : s.music_user_token);
	return true;
}

void ampnative_logout(void) {
	if (!root_ready) {
		return;
	}
	char path[768];
	session_path(path, sizeof(path));
	remove(path);
}

// ---------------------------------------------------------------------------
// the media API's two tokens, minted from the card's own session
// ---------------------------------------------------------------------------
static const char *session_guid(const native_session_t *s) {
	return s && s->guid[0] ? s->guid : ampfairplay_guid();
}


bool ampnative_me(ampnative_me_t *out, char *error, size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (!out) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	native_session_t s;
	if (!session_load(&s)) {
		snprintf(error, error_size, "ampnative_no_session");
		return false;
	}
	if (s.dev_token[0] && s.music_user_token[0]) {
		snprintf(out->dev_token, sizeof(out->dev_token), "%s", s.dev_token);
		snprintf(out->music_user_token, sizeof(out->music_user_token), "%s",
				 s.music_user_token);
	} else {
		ampstore_session_t ss;
		memset(&ss, 0, sizeof(ss));
		snprintf(ss.dsid, sizeof(ss.dsid), "%s", s.store_dsid[0] ? s.store_dsid : s.adsid);
		snprintf(ss.password_token, sizeof(ss.password_token), "%s", s.store_pt[0] ? s.store_pt : s.pt);
		snprintf(ss.storefront, sizeof(ss.storefront), "%s", s.storefront);
		snprintf(ss.cookies, sizeof(ss.cookies), "%s", s.store_cookies[0] ? s.store_cookies : s.cookies);
		snprintf(ss.guid, sizeof(ss.guid), "%s", session_guid(&s));
		bool ok = ampstore_tokens(&ss, out->dev_token, sizeof(out->dev_token),
								  out->music_user_token, sizeof(out->music_user_token), error,
								  error_size);
		memset(&ss, 0, sizeof(ss));
		if (!ok) {
			return false;
		}
		snprintf(s.dev_token, sizeof(s.dev_token), "%s", out->dev_token);
		snprintf(s.music_user_token, sizeof(s.music_user_token), "%s", out->music_user_token);
		(void)session_save(&s);
	}
	snprintf(out->dsid, sizeof(out->dsid), "%s", s.store_dsid[0] ? s.store_dsid : s.adsid);
	out->authenticated = true;
	return true;
}

// ---------------------------------------------------------------------------
// FairPlay CKC fetch (FPS + WebPlayback license endpoint)
// ---------------------------------------------------------------------------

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

bool ampnative_fps_license(const char *adam_id, const char *key_uri, const uint8_t *spc,
						   size_t spc_len, uint8_t **ckc, size_t *ckc_len, char *error,
						   size_t error_size) {
	if (error && error_size) {
		error[0] = '\0';
	}
	if (ckc) {
		*ckc = NULL;
	}
	if (ckc_len) {
		*ckc_len = 0;
	}
	if (!adam_id || !adam_id[0] || !key_uri || !key_uri[0] || !spc || !spc_len || !ckc ||
		!ckc_len) {
		snprintf(error, error_size, "ampnative_bad_args");
		return false;
	}
	native_session_t s;
	if (!session_load(&s) || !s.adsid[0] || !s.cookies[0]) {
		snprintf(error, error_size, "ampnative_no_session");
		return false;
	}
	char *spc_b64 = b64_encode_alloc(spc, spc_len);
	if (!spc_b64) {
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	static const char web_prefix[] = "skd://itunes.apple.com/afs_";
	bool webplay = strncmp(key_uri, web_prefix, sizeof(web_prefix) - 1) == 0;
	char *headers = NULL;
	char *body = NULL;
	const char *url = NULL;
	if (webplay) {
		ampnative_me_t me;
		if (!ampnative_me(&me, error, error_size)) {
			free(spc_b64);
			return false;
		}
		size_t hlen = strlen(me.dev_token) + strlen(me.music_user_token) + 256;
		headers = malloc(hlen);
		if (!headers) {
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		snprintf(headers, hlen,
				 "Authorization: Bearer %s\r\n"
				 "X-Apple-Music-User-Token: %s\r\n"
				 "Origin: https://music.apple.com\r\n"
				 "Referer: https://music.apple.com/\r\n",
				 me.dev_token, me.music_user_token);
		memset(&me, 0, sizeof(me));
		size_t blen = strlen(adam_id) + strlen(key_uri) + strlen(spc_b64) + 256;
		body = malloc(blen);
		if (!body) {
			free(headers);
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		snprintf(body, blen,
				 "{\"adamId\":\"%s\",\"challenge\":\"%s\",\"isLibrary\":false,"
				 "\"key-system\":\"com.apple.fps\",\"uri\":\"%s\",\"user-initiated\":true}",
				 adam_id, spc_b64, key_uri);
		url = "https://play.music.apple.com/WebObjects/MZPlay.woa/wa/acquireWebPlaybackLicense";
	} else {
		if (!s.store_cookies[0]) {
			free(spc_b64);
			snprintf(error, error_size, "ampnative_store_required");
			return false;
		}
		const char *dsid = s.store_dsid[0] ? s.store_dsid : s.adsid;
		const char *pt = s.store_pt[0] ? s.store_pt : s.pt;
		size_t blen = strlen(adam_id) + strlen(key_uri) + strlen(spc_b64) + 256;
		body = malloc(blen);
		if (!body) {
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		snprintf(body, blen,
				 "{\"guid\":\"%s\",\"offline\":\"true\",\"adamId\":\"%s\",\"spc\":\"%s\","
				 "\"keyUri\":\"%s\"}",
				 session_guid(&s), adam_id, spc_b64, key_uri);
		char sig_b64[1024] = "";
		(void)ampstore_sign_data(body, strlen(body), sig_b64, sizeof(sig_b64), NULL, 0);
		size_t hlen = strlen(s.store_cookies) + strlen(dsid) + strlen(pt) + strlen(s.storefront) +
					  strlen(sig_b64) + 1536;
		headers = malloc(hlen);
		if (!headers) {
			free(body);
			free(spc_b64);
			snprintf(error, error_size, "amp_out_of_memory");
			return false;
		}
		size_t h = 0;
		h += (size_t)snprintf(headers + h, hlen - h, "Cookie: %s\r\nX-Dsid: %s\r\n",
							  s.store_cookies, dsid);
		if (pt[0]) {
			h += (size_t)snprintf(headers + h, hlen - h, "X-Token: %s\r\n", pt);
		}
		if (s.storefront[0]) {
			h += (size_t)snprintf(headers + h, hlen - h, "X-Apple-Store-Front: %s\r\n",
								  s.storefront);
		}
		char amd[256] = "", amd_m[256] = "";
		if (ampstore_amd_headers(amd, sizeof(amd), amd_m, sizeof(amd_m), NULL, 0)) {
			if (amd[0]) {
				h += (size_t)snprintf(headers + h, hlen - h, "X-Apple-AMD: %s\r\n", amd);
			}
			if (amd_m[0]) {
				h += (size_t)snprintf(headers + h, hlen - h, "X-Apple-AMD-M: %s\r\n", amd_m);
			}
		}
		if (sig_b64[0]) {
			h += (size_t)snprintf(headers + h, hlen - h, "X-Apple-ActionSignature: %s\r\n",
								  sig_b64);
		}
		snprintf(headers + h, hlen - h, "Accept-Language: en-US\r\n");
		url = "https://play.itunes.apple.com/WebObjects/MZPlay.woa/music/fps";
	}
	free(spc_b64);
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "POST";
	req.content_type = "application/json";
	req.extra_headers = headers;
	req.body = body;
	req.body_len = strlen(body);
	req.want_error_body = true;
	req.allow_empty_body = true;
	req.http_11 = true;
	req.user_agent = webplay ? NULL
							 : (s.user_agent[0]
									? s.user_agent
									: "Music/6.0 Android/14 model/Pixel 8 build/UQ1A.240205.004 (dt:66)");
	char *resp = NULL;
	size_t resp_len = 0;
	int status = 0;
	bool ok = http_request(url, &req, &resp, &resp_len, 512 * 1024, 30, &status);
	free(headers);
	free(body);
	if (!ok || status != 200) {
		snprintf(error, error_size, "%s", http_last_error() ? http_last_error() : "amp_fps_failed");
		if (status) {
			fprintf(stderr, "ampnative: fps http %d\n", status);
		}
		free(resp);
		return false;
	}
	if (!resp) {
		snprintf(error, error_size, "amp_fps_empty");
		return false;
	}
	if (resp[0] != '{') {
		fprintf(stderr, "ampnative: fps refused (%.200s)\n", resp);
		free(resp);
		snprintf(error, error_size, "amp_fps_rejected");
		return false;
	}
	json_doc_t doc;
	if (!json_parse(resp, &doc)) {
		free(resp);
		snprintf(error, error_size, "amp_fps_bad_json");
		return false;
	}
	int root = json_root(&doc);
	long st = json_obj_long(&doc, root, "status", 0);
	long ecode = json_obj_long(&doc, root, "errorCode", 0);
	const char *field = webplay ? "license" : "ckc";
	char *b64 = malloc(32768);
	if (!b64) {
		json_free(&doc);
		free(resp);
		snprintf(error, error_size, "amp_out_of_memory");
		return false;
	}
	bool got = json_obj_str(&doc, root, field, b64, 32768) && b64[0];
	if (st != 0 || !got) {
		fprintf(stderr, "ampnative: fps rejected status=%ld errorCode=%ld field=%d\n", st,
				ecode, got ? 1 : 0);
		free(b64);
		json_free(&doc);
		free(resp);
		snprintf(error, error_size, "amp_fps_rejected");
		return false;
	}
	size_t decoded_len = 0;
	uint8_t *decoded = base64_decode(b64, strlen(b64), AMPFAIRPLAY_CKC_MAX, &decoded_len);
	free(b64);
	json_free(&doc);
	free(resp);
	if (!decoded || decoded_len < 28) {
		free(decoded);
		snprintf(error, error_size, "amp_fps_bad_ckc");
		return false;
	}
	*ckc = decoded;
	*ckc_len = decoded_len;
	return true;
}
