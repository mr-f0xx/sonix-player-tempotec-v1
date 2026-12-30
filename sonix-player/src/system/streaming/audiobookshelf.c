#include "audiobookshelf.h"

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/net/http.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define API_BODY_LIMIT (2 * 1024 * 1024)
#define API_TIMEOUT 12

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t credentials_io_lock = PTHREAD_MUTEX_INITIALIZER;

static char g_server[ABS_SERVER_MAX];
static char g_user_id[ABS_ID_MAX];
static char g_username[ABS_USER_MAX];
static char g_token[ABS_TOKEN_MAX];
static char g_library_id[ABS_ID_MAX];
static char g_library_name[200];
static bool g_remembered;
static unsigned api_inflight;
static char g_last_error[192];
static char credentials_path[600];

static void reason(char *out, size_t size, const char *text) {
	if (out && size) {
		snprintf(out, size, "%s", text);
	}
}

static void set_last_error(const char *text) {
	pthread_mutex_lock(&lock);
	snprintf(g_last_error, sizeof(g_last_error), "%s", text ? text : "");
	pthread_mutex_unlock(&lock);
}

static bool valid_text(const char *text, size_t capacity) {
	return text && strnlen(text, capacity) < capacity;
}

bool abs_normalize_server(const char *raw, char *out, size_t out_size, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!raw || !raw[0] || !out || !out_size) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		return false;
	}
	bool secure = strncasecmp(raw, "https://", 8) == 0;
	if (!secure && strncasecmp(raw, "http://", 7) != 0) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		return false;
	}
	const char *authority = raw + (secure ? 8 : 7);
	if (!*authority || *authority == '/' || strpbrk(authority, "@?#\\")) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)authority; *p; p++) {
		if (isspace(*p) || *p < 32 || *p == 127) {
			reason(error, error_size, "audiobookshelf_invalid_url");
			return false;
		}
	}
	const char *end = strchr(authority, '/');
	if (!end) end = authority + strlen(authority);
	const char *colon = memchr(authority, ':', (size_t)(end - authority));
	const char *host_end = colon ? colon : end;
	if (host_end == authority || host_end - authority >= 256) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)authority; p < (const unsigned char *)host_end; p++) {
		if (!isalnum(*p) && *p != '.' && *p != '-' && *p != '_') {
			reason(error, error_size, "audiobookshelf_invalid_url");
			return false;
		}
	}
	if (colon) {
		unsigned port = 0;
		for (const char *p = colon + 1; p < end; p++) {
			if (*p < '0' || *p > '9' || (port = port * 10 + (unsigned)(*p - '0')) > 65535) {
				reason(error, error_size, "audiobookshelf_invalid_url");
				return false;
			}
		}
		if (!port) {
			reason(error, error_size, "audiobookshelf_invalid_url");
			return false;
		}
	}
	size_t len = strlen(raw);
	while (len && raw[len - 1] == '/') {
		len--;
	}
	if (len >= sizeof(g_server)) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		return false;
	}
	memcpy(out, raw, len);
	out[len] = '\0';
	// Accept a pasted /api URL as well as the documented server base.
	if (len >= 4 && strcmp(out + len - 4, "/api") == 0) {
		out[len - 4] = '\0';
	}
	return true;
}

static bool write_string(FILE *f, const char *s) {
	if (fputc('"', f) == EOF) {
		return false;
	}
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		if (*p == '"' || *p == '\\') {
			if (fputc('\\', f) == EOF || fputc(*p, f) == EOF) {
				return false;
			}
		} else if (*p < 32) {
			if (fprintf(f, "\\u%04x", *p) < 0) {
				return false;
			}
		} else if (fputc(*p, f) == EOF) {
			return false;
		}
	}
	return fputc('"', f) != EOF;
}

static bool save_credentials_file(void) {
	if (!credentials_path[0]) {
		return false;
	}
	char tmp[sizeof(credentials_path) + 8];
	snprintf(tmp, sizeof(tmp), "%s.tmp", credentials_path);
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		return false;
	}
	if (fchmod(fd, 0600) != 0) {
		close(fd);
		unlink(tmp);
		return false;
	}
	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		return false;
	}
	pthread_mutex_lock(&lock);
	bool ok = fputs("{\"server\":", f) >= 0 && write_string(f, g_server) && fputs(",\"userId\":", f) >= 0 &&
				  write_string(f, g_user_id) && fputs(",\"username\":", f) >= 0 && write_string(f, g_username) &&
				  fputs(",\"token\":", f) >= 0 && write_string(f, g_token) && fputs(",\"libraryId\":", f) >= 0 &&
				  write_string(f, g_library_id) && fputs(",\"libraryName\":", f) >= 0 &&
				  write_string(f, g_library_name) && fputs("}\n", f) >= 0;
	pthread_mutex_unlock(&lock);
	if (fflush(f) != 0 || fsync(fd) != 0) {
		ok = false;
	}
	if (fclose(f) != 0) {
		ok = false;
	}
	if (ok) {
		ok = rename(tmp, credentials_path) == 0;
	}
	if (!ok) {
		unlink(tmp);
	}
	return ok;
}

static bool delete_credentials_file(void) {
	return !credentials_path[0] || unlink(credentials_path) == 0 || errno == ENOENT;
}

void abs_init(void) {
	credentials_path[0] = '\0';
	const char *path = config_path();
	if (path && path[0] && strlen(path) < sizeof(credentials_path) - 40) {
		snprintf(credentials_path, sizeof(credentials_path), "%s", path);
		char *slash = strrchr(credentials_path, '/');
		if (slash) {
			slash[1] = '\0';
		} else {
			credentials_path[0] = '\0';
		}
		strcat(credentials_path, "audiobookshelf-credentials.json");
	}
	char server[ABS_SERVER_MAX] = {0};
	char user_id[ABS_ID_MAX] = {0};
	char username[ABS_USER_MAX] = {0};
	char token[ABS_TOKEN_MAX] = {0};
	char library_id[ABS_ID_MAX] = {0};
	char library_name[200] = {0};
	char text[8192];
	int fd = credentials_path[0] ? open(credentials_path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC) : -1;
	bool have = false;
	if (fd >= 0) {
		struct stat st;
		if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size < (off_t)sizeof(text)) {
			FILE *f = fdopen(fd, "r");
			if (f) {
				size_t n = fread(text, 1, sizeof(text) - 1, f);
				text[n] = '\0';
				json_doc_t doc;
				if (!ferror(f) && json_parse(text, &doc)) {
					int root = json_root(&doc);
					have = json_str_exact(&doc, json_get(&doc, root, "server"), server, sizeof(server)) &&
						   json_str_exact(&doc, json_get(&doc, root, "userId"), user_id, sizeof(user_id)) &&
						   json_str_exact(&doc, json_get(&doc, root, "username"), username, sizeof(username)) &&
						   json_str_exact(&doc, json_get(&doc, root, "token"), token, sizeof(token)) && token[0] &&
						   abs_normalize_server(server, server, sizeof(server), NULL, 0);
					if (have) {
						json_str_exact(&doc, json_get(&doc, root, "libraryId"), library_id, sizeof(library_id));
						json_str_exact(&doc, json_get(&doc, root, "libraryName"), library_name, sizeof(library_name));
					}
					json_free(&doc);
				}
				fclose(f);
				fd = -1;
			}
		}
		if (fd >= 0) {
			close(fd);
		}
	}
	pthread_mutex_lock(&lock);
	if (have) {
		snprintf(g_server, sizeof(g_server), "%s", server);
		snprintf(g_user_id, sizeof(g_user_id), "%s", user_id);
		snprintf(g_username, sizeof(g_username), "%s", username);
		snprintf(g_token, sizeof(g_token), "%s", token);
		snprintf(g_library_id, sizeof(g_library_id), "%s", library_id);
		snprintf(g_library_name, sizeof(g_library_name), "%s", library_name);
		g_remembered = true;
	} else {
		g_server[0] = g_user_id[0] = g_username[0] = g_token[0] = g_library_id[0] = g_library_name[0] = '\0';
		g_remembered = false;
	}
	pthread_mutex_unlock(&lock);
	memset(server, 0, sizeof(server));
	memset(user_id, 0, sizeof(user_id));
	memset(username, 0, sizeof(username));
	memset(token, 0, sizeof(token));
	memset(text, 0, sizeof(text));
}

static void snapshot(char *server, size_t server_size, char *token, size_t token_size) {
	pthread_mutex_lock(&lock);
	if (server) {
		snprintf(server, server_size, "%s", g_server);
	}
	if (token) {
		snprintf(token, token_size, "%s", g_token);
	}
	pthread_mutex_unlock(&lock);
}

// Builds the full request URL for `path` (server-relative, starting with '/').
// Returns false when not logged in.
static bool api_url(const char *path, char *out, size_t size) {
	char server[ABS_SERVER_MAX];
	snapshot(server, sizeof(server), NULL, 0);
	if (!server[0] || !path || path[0] != '/') {
		return false;
	}
	return snprintf(out, size, "%s%s", server, path) < (int)size;
}

static void auth_header(char *out, size_t size) {
	char token[ABS_TOKEN_MAX];
	snapshot(NULL, 0, token, sizeof(token));
	if (token[0]) {
		snprintf(out, size, "Authorization: Bearer %s\r\n", token);
	} else {
		out[0] = '\0';
	}
	memset(token, 0, sizeof(token));
}

// One blocking REST call. On success *body_out holds the malloc'd body (may be
// an empty string when allow_empty) and *status_out the HTTP status.
static bool api_call(const char *method, const char *path, const char *json_body, bool allow_empty, char **body_out,
					 size_t *len_out, int *status_out, char *error, size_t error_size) {
	reason(error, error_size, "");
	char url[ABS_URL_MAX];
	if (!api_url(path, url, sizeof(url))) {
		reason(error, error_size, "audiobookshelf_not_configured");
		return false;
	}
	char header[ABS_TOKEN_MAX + 32];
	auth_header(header, sizeof(header));
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = method;
	req.extra_headers = header[0] ? header : NULL;
	req.body = json_body;
	req.body_len = json_body ? strlen(json_body) : 0;
	req.content_type = json_body ? "application/json" : NULL;
	req.want_error_body = true;
	req.allow_empty_body = allow_empty;
	req.no_https_downgrade = true;
	req.accept_gzip = true;
	char *body = NULL;
	size_t len = 0;
	int status = 0;
	pthread_mutex_lock(&lock);
	api_inflight++;
	pthread_mutex_unlock(&lock);
	bool fetched = http_request(url, &req, &body, &len, API_BODY_LIMIT + 1, API_TIMEOUT, &status);
	memset(url, 0, sizeof(url));
	memset(header, 0, sizeof(header));
	pthread_mutex_lock(&lock);
	api_inflight--;
	pthread_mutex_unlock(&lock);
	if (body_out) {
		*body_out = body;
	}
	if (len_out) {
		*len_out = len;
	}
	if (status_out) {
		*status_out = status;
	}
	if (status == 401 || status == 403) {
		reason(error, error_size, "audiobookshelf_auth_failed");
		set_last_error("audiobookshelf_auth_failed");
		return false;
	}
	if (!fetched) {
		reason(error, error_size, http_last_error() ? http_last_error() : "audiobookshelf_connection_failed");
		set_last_error(error[0] ? error : "audiobookshelf_connection_failed");
		return false;
	}
	if (len > API_BODY_LIMIT) {
		reason(error, error_size, "audiobookshelf_response_too_large");
		set_last_error("audiobookshelf_response_too_large");
		return false;
	}
	return true;
}

static bool api_json(const char *method, const char *path, const char *json_body, bool allow_empty, char **body_out,
					 json_doc_t *doc, char *error, size_t error_size) {
	size_t len = 0;
	int status = 0;
	if (!api_call(method, path, json_body, allow_empty, body_out, &len, &status, error, error_size)) {
		return false;
	}
	if (status < 200 || status >= 300) {
		reason(error, error_size, "audiobookshelf_connection_failed");
		set_last_error("audiobookshelf_connection_failed");
		free(*body_out);
		*body_out = NULL;
		return false;
	}
	if (!*body_out || !json_parse_limited(*body_out, doc, 65536)) {
		reason(error, error_size, "audiobookshelf_invalid_response");
		set_last_error("audiobookshelf_invalid_response");
		free(*body_out);
		*body_out = NULL;
		return false;
	}
	return true;
}

static void json_escape_into(char *out, size_t size, const char *in) {
	size_t n = 0;
	for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && n + 6 < size; p++) {
		if (*p == '"' || *p == '\\') {
			out[n++] = '\\';
			out[n++] = (char)*p;
		} else if (*p < 0x20) {
			n += (size_t)snprintf(out + n, size - n, "\\u%04x", *p);
		} else {
			out[n++] = (char)*p;
		}
	}
	out[n] = '\0';
}

bool abs_authenticate(const abs_credentials_t *credentials, bool remember, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!credentials || !valid_text(credentials->server, sizeof(credentials->server)) ||
		!valid_text(credentials->username, sizeof(credentials->username)) ||
		!valid_text(credentials->password, sizeof(credentials->password)) || !credentials->username[0] ||
		!credentials->password[0]) {
		reason(error, error_size, "audiobookshelf_invalid_credentials");
		return false;
	}
	char server[ABS_SERVER_MAX];
	if (!abs_normalize_server(credentials->server, server, sizeof(server), error, error_size)) {
		return false;
	}
	// POST /login with the password once; the token is what is kept.
	char user_json[ABS_USER_MAX * 2 + 16];
	char pass_json[ABS_PASSWORD_MAX * 2 + 16];
	json_escape_into(user_json, sizeof(user_json), credentials->username);
	json_escape_into(pass_json, sizeof(pass_json), credentials->password);
	char body[ABS_USER_MAX * 2 + ABS_PASSWORD_MAX * 2 + 64];
	snprintf(body, sizeof(body), "{\"username\":\"%s\",\"password\":\"%s\"}", user_json, pass_json);
	memset(user_json, 0, sizeof(user_json));
	memset(pass_json, 0, sizeof(pass_json));
	char url[ABS_URL_MAX];
	if (snprintf(url, sizeof(url), "%s/login", server) >= (int)sizeof(url)) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		memset(body, 0, sizeof(body));
		return false;
	}
	http_req_t req;
	memset(&req, 0, sizeof(req));
	req.method = "POST";
	req.body = body;
	req.body_len = strlen(body);
	req.content_type = "application/json";
	req.want_error_body = true;
	req.no_https_downgrade = true;
	req.accept_gzip = true;
	char *resp = NULL;
	size_t len = 0;
	int status = 0;
	pthread_mutex_lock(&lock);
	api_inflight++;
	pthread_mutex_unlock(&lock);
	bool fetched = http_request(url, &req, &resp, &len, API_BODY_LIMIT + 1, API_TIMEOUT, &status);
	memset(url, 0, sizeof(url));
	memset(body, 0, sizeof(body));
	pthread_mutex_lock(&lock);
	api_inflight--;
	pthread_mutex_unlock(&lock);
	if (status == 401 || status == 403) {
		free(resp);
		reason(error, error_size, "audiobookshelf_auth_failed");
		set_last_error("audiobookshelf_auth_failed");
		return false;
	}
	if (!fetched || status < 200 || status >= 300 || !resp) {
		free(resp);
		reason(error, error_size, http_last_error() ? http_last_error() : "audiobookshelf_connection_failed");
		set_last_error(error[0] ? error : "audiobookshelf_connection_failed");
		return false;
	}
	json_doc_t doc;
	if (!json_parse_limited(resp, &doc, 65536)) {
		free(resp);
		reason(error, error_size, "audiobookshelf_invalid_response");
		set_last_error("audiobookshelf_invalid_response");
		return false;
	}
	int root = json_root(&doc);
	int user = json_get(&doc, root, "user");
	char user_id[ABS_ID_MAX] = {0};
	char username[ABS_USER_MAX] = {0};
	char token[ABS_TOKEN_MAX] = {0};
	char default_library[ABS_ID_MAX] = {0};
	bool ok = json_str_exact(&doc, json_get(&doc, user, "id"), user_id, sizeof(user_id)) && user_id[0] &&
			  json_str_exact(&doc, json_get(&doc, user, "token"), token, sizeof(token)) && token[0];
	json_str_exact(&doc, json_get(&doc, user, "username"), username, sizeof(username));
	json_str_exact(&doc, json_get(&doc, root, "userDefaultLibraryId"), default_library, sizeof(default_library));
	json_free(&doc);
	free(resp);
	if (!ok) {
		reason(error, error_size, "audiobookshelf_invalid_response");
		set_last_error("audiobookshelf_invalid_response");
		memset(token, 0, sizeof(token));
		return false;
	}
	pthread_mutex_lock(&credentials_io_lock);
	pthread_mutex_lock(&lock);
	snprintf(g_server, sizeof(g_server), "%s", server);
	snprintf(g_user_id, sizeof(g_user_id), "%s", user_id);
	snprintf(g_username, sizeof(g_username), "%s", username[0] ? username : credentials->username);
	snprintf(g_token, sizeof(g_token), "%s", token);
	snprintf(g_library_id, sizeof(g_library_id), "%s", default_library);
	g_library_name[0] = '\0';
	g_remembered = remember;
	pthread_mutex_unlock(&lock);
	bool saved = remember ? save_credentials_file() : delete_credentials_file();
	pthread_mutex_unlock(&credentials_io_lock);
	memset(token, 0, sizeof(token));
	memset(user_id, 0, sizeof(user_id));
	if (!saved) {
		reason(error, error_size, "audiobookshelf_cannot_save_credentials");
		set_last_error("audiobookshelf_cannot_save_credentials");
		return false;
	}
	set_last_error("");
	return true;
}

bool abs_set_remember(bool remember, char *error, size_t error_size) {
	reason(error, error_size, "");
	pthread_mutex_lock(&credentials_io_lock);
	bool ok = remember ? save_credentials_file() : delete_credentials_file();
	pthread_mutex_lock(&lock);
	g_remembered = remember;
	pthread_mutex_unlock(&lock);
	pthread_mutex_unlock(&credentials_io_lock);
	if (!ok) {
		reason(error, error_size, "audiobookshelf_cannot_save_credentials");
		return false;
	}
	return true;
}

void abs_account_info(abs_account_info_t *out) {
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	pthread_mutex_lock(&lock);
	snprintf(out->server, sizeof(out->server), "%s", g_server);
	snprintf(out->user_id, sizeof(out->user_id), "%s", g_user_id);
	snprintf(out->username, sizeof(out->username), "%s", g_username);
	snprintf(out->library_id, sizeof(out->library_id), "%s", g_library_id);
	snprintf(out->library_name, sizeof(out->library_name), "%s", g_library_name);
	out->logged_in = g_server[0] && g_token[0];
	out->remembered = g_remembered;
	pthread_mutex_unlock(&lock);
}

bool abs_logged_in(void) {
	pthread_mutex_lock(&lock);
	bool ok = g_server[0] && g_token[0];
	pthread_mutex_unlock(&lock);
	return ok;
}

bool abs_set_library(const char *library_id, const char *library_name) {
	pthread_mutex_lock(&lock);
	snprintf(g_library_id, sizeof(g_library_id), "%s", library_id ? library_id : "");
	snprintf(g_library_name, sizeof(g_library_name), "%s", library_name ? library_name : "");
	pthread_mutex_unlock(&lock);
	if (g_remembered) {
		pthread_mutex_lock(&credentials_io_lock);
		bool ok = save_credentials_file();
		pthread_mutex_unlock(&credentials_io_lock);
		return ok;
	}
	return true;
}

bool abs_forget(void) {
	pthread_mutex_lock(&credentials_io_lock);
	bool removed = delete_credentials_file();
	pthread_mutex_lock(&lock);
	g_server[0] = g_user_id[0] = g_username[0] = g_token[0] = g_library_id[0] = g_library_name[0] = '\0';
	g_remembered = false;
	pthread_mutex_unlock(&lock);
	pthread_mutex_unlock(&credentials_io_lock);
	return removed;
}

bool abs_logout_and_forget(void) {
	char url[ABS_URL_MAX];
	if (api_url("/logout", url, sizeof(url))) {
		char header[ABS_TOKEN_MAX + 32];
		auth_header(header, sizeof(header));
		http_req_t req;
		memset(&req, 0, sizeof(req));
		req.method = "POST";
		req.extra_headers = header[0] ? header : NULL;
		req.body = "{}";
		req.body_len = 2;
		req.content_type = "application/json";
		req.allow_empty_body = true;
		req.no_https_downgrade = true;
		char *resp = NULL;
		size_t len = 0;
		int status = 0;
		pthread_mutex_lock(&lock);
		api_inflight++;
		pthread_mutex_unlock(&lock);
		(void)http_request(url, &req, &resp, &len, 1024, API_TIMEOUT, &status);
		memset(url, 0, sizeof(url));
		memset(header, 0, sizeof(header));
		free(resp);
		pthread_mutex_lock(&lock);
		api_inflight--;
		pthread_mutex_unlock(&lock);
	}
	return abs_forget();
}

bool abs_ping(char *error, size_t error_size) {
	char *body = NULL;
	json_doc_t doc;
	if (!api_json("GET", "/api/authorize", NULL, false, &body, &doc, error, error_size)) {
		return false;
	}
	int root = json_root(&doc);
	char user_id[ABS_ID_MAX] = {0};
	bool ok = json_str_exact(&doc, json_get(&doc, root, "id"), user_id, sizeof(user_id)) && user_id[0];
	json_free(&doc);
	free(body);
	if (!ok) {
		reason(error, error_size, "audiobookshelf_invalid_response");
		return false;
	}
	return true;
}

bool abs_api_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = api_inflight > 0;
	pthread_mutex_unlock(&lock);
	return busy;
}

const char *abs_last_error(void) {
	pthread_mutex_lock(&lock);
	static char copy[192];
	snprintf(copy, sizeof(copy), "%s", g_last_error);
	pthread_mutex_unlock(&lock);
	return copy;
}

void abs_headers_for_url(const char *for_url, char *out, size_t out_size) {
	if (!out || !out_size) {
		return;
	}
	out[0] = '\0';
	if (!for_url || !for_url[0]) {
		return;
	}
	char server[ABS_SERVER_MAX];
	snapshot(server, sizeof(server), NULL, 0);
	if (!server[0]) {
		return;
	}
	// Compare scheme, host and port exactly: the token must never leak to a
	// different origin (redirect target, cover CDN, ...).
	bool secure = strncasecmp(server, "https://", 8) == 0;
	const char *server_auth = server + (secure ? 8 : 7);
	const char *url_auth = NULL;
	if (strncasecmp(for_url, "https://", 8) == 0) {
		url_auth = for_url + 8;
		if (!secure) {
			return;
		}
	} else if (strncasecmp(for_url, "http://", 7) == 0) {
		url_auth = for_url + 7;
		if (secure) {
			return;
		}
	} else {
		return;
	}
	const char *server_end = strchr(server_auth, '/');
	if (!server_end) server_end = server_auth + strlen(server_auth);
	const char *url_end = strchr(url_auth, '/');
	if (!url_end) url_end = url_auth + strlen(url_auth);
	if ((size_t)(url_end - url_auth) != (size_t)(server_end - server_auth) ||
		strncasecmp(url_auth, server_auth, (size_t)(server_end - server_auth)) != 0) {
		return;
	}
	char header[ABS_TOKEN_MAX + 32];
	auth_header(header, sizeof(header));
	snprintf(out, out_size, "%s", header);
	memset(header, 0, sizeof(header));
}

static bool identifier(const json_doc_t *doc, int obj, char *out, size_t size) {
	int tok = json_get(doc, obj, "id");
	if (tok < 0) {
		return false;
	}
	return json_str_exact(doc, tok, out, size) && out[0];
}

// Reads one minified library item (or a library) into `out`.
static bool parse_entry(const json_doc_t *doc, int obj, bool is_library, abs_entry_t *out) {
	memset(out, 0, sizeof(*out));
	out->progress = -1;
	if (is_library) {
		out->kind = ABS_ITEM_LIBRARY;
		if (!identifier(doc, obj, out->id, sizeof(out->id))) {
			return false;
		}
		json_obj_str(doc, obj, "name", out->title, sizeof(out->title));
		json_obj_str(doc, obj, "mediaType", out->media_type, sizeof(out->media_type));
		if (!out->title[0]) {
			snprintf(out->title, sizeof(out->title), "%s", out->id);
		}
		return true;
	}
	out->kind = ABS_ITEM_BOOK;
	if (!identifier(doc, obj, out->id, sizeof(out->id))) {
		return false;
	}
	int media = json_get(doc, obj, "media");
	int metadata = json_get(doc, media, "metadata");
	json_obj_str(doc, metadata, "title", out->title, sizeof(out->title));
	json_obj_str(doc, metadata, "authorName", out->author, sizeof(out->author));
	json_obj_str(doc, metadata, "narratorName", out->narrator, sizeof(out->narrator));
	json_obj_str(doc, metadata, "seriesName", out->series, sizeof(out->series));
	json_obj_str(doc, metadata, "seriesSequence", out->series_sequence, sizeof(out->series_sequence));
	if (!out->title[0]) {
		json_obj_str(doc, obj, "title", out->title, sizeof(out->title));
	}
	if (!out->title[0]) {
		snprintf(out->title, sizeof(out->title), "%s", out->id);
	}
	double duration = json_obj_double(doc, media, "duration", 0);
	out->duration = duration > 0 && duration < 2147483647.0 ? (int)duration : 0;
	out->num_files = (int)json_obj_long(doc, media, "numAudioFiles", 0);
	{
		char cover[256] = {0};
		out->has_cover = json_obj_str(doc, media, "coverPath", cover, sizeof(cover)) && cover[0];
	}
	// Media progress may ride along on items-in-progress / personalized shelves.
	int progress = json_get(doc, obj, "mediaProgress");
	if (progress >= 0) {
		out->progress = json_obj_double(doc, progress, "progress", -1);
		out->current_time = json_obj_double(doc, progress, "currentTime", 0);
		out->is_finished = json_obj_bool(doc, progress, "isFinished", false);
	}
	return true;
}

int abs_browse(abs_browse_t browse, const char *id, const char *query, int offset, abs_entry_t *entries, int limit,
			   bool *more, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (more) {
		*more = false;
	}
	if (!entries || limit <= 0 || limit > ABS_PAGE_SIZE || offset < 0) {
		reason(error, error_size, "audiobookshelf_invalid_response");
		return -1;
	}
	char path[ABS_URL_MAX];
	int page = offset / ABS_PAGE_SIZE;
	switch (browse) {
	case ABS_BROWSE_LIBRARIES:
		snprintf(path, sizeof(path), "/api/libraries");
		break;
	case ABS_BROWSE_ITEMS:
		if (!id || !id[0]) {
			reason(error, error_size, "audiobookshelf_invalid_id");
			return -1;
		}
		snprintf(path, sizeof(path), "/api/libraries/%s/items?minified=1&limit=%d&page=%d&sort=title&desc=0", id,
				 ABS_PAGE_SIZE, page);
		break;
	case ABS_BROWSE_RECENT:
		if (!id || !id[0]) {
			reason(error, error_size, "audiobookshelf_invalid_id");
			return -1;
		}
		snprintf(path, sizeof(path), "/api/libraries/%s/items?minified=1&limit=%d&page=%d&sort=addedAt&desc=1", id,
				 ABS_PAGE_SIZE, page);
		break;
	case ABS_BROWSE_CONTINUE:
		snprintf(path, sizeof(path), "/api/me/items-in-progress?limit=%d", ABS_PAGE_SIZE);
		break;
	case ABS_BROWSE_SEARCH: {
		if (!id || !id[0] || !query || !query[0]) {
			reason(error, error_size, "audiobookshelf_invalid_id");
			return -1;
		}
		char encoded[512];
		http_url_encode(query, encoded, sizeof(encoded));
		snprintf(path, sizeof(path), "/api/libraries/%s/search?q=%s", id, encoded);
		break;
	}
	default:
		reason(error, error_size, "audiobookshelf_invalid_response");
		return -1;
	}
	char *body = NULL;
	json_doc_t doc;
	if (!api_json("GET", path, NULL, false, &body, &doc, error, error_size)) {
		return -1;
	}
	int root = json_root(&doc);
	int count = 0;
	if (browse == ABS_BROWSE_LIBRARIES) {
		int libraries = json_get(&doc, root, "libraries");
		int n = json_len(&doc, libraries);
		for (int i = 0; i < n && count < limit; i++) {
			int obj = json_at(&doc, libraries, i);
			abs_entry_t entry;
			if (!parse_entry(&doc, obj, true, &entry)) {
				continue;
			}
			// The player speaks audiobooks; podcast libraries are a different
			// media type with episodes instead of books.
			if (entry.media_type[0] && strcmp(entry.media_type, "book") != 0) {
				continue;
			}
			entries[count++] = entry;
		}
	} else if (browse == ABS_BROWSE_CONTINUE) {
		int items = json_get(&doc, root, "libraryItems");
		int n = json_len(&doc, items);
		for (int i = 0; i < n && count < limit; i++) {
			int obj = json_at(&doc, items, i);
			abs_entry_t entry;
			if (!parse_entry(&doc, obj, false, &entry)) {
				continue;
			}
			entries[count++] = entry;
		}
	} else if (browse == ABS_BROWSE_SEARCH) {
		int books = json_get(&doc, root, "book");
		int n = json_len(&doc, books);
		for (int i = 0; i < n && count < limit; i++) {
			int obj = json_at(&doc, books, i);
			int item = json_get(&doc, obj, "libraryItem");
			abs_entry_t entry;
			if (!parse_entry(&doc, item, false, &entry)) {
				continue;
			}
			entries[count++] = entry;
		}
	} else {
		int results = json_get(&doc, root, "results");
		int n = json_len(&doc, results);
		for (int i = 0; i < n && count < limit; i++) {
			int obj = json_at(&doc, results, i);
			abs_entry_t entry;
			if (!parse_entry(&doc, obj, false, &entry)) {
				continue;
			}
			entries[count++] = entry;
		}
		long total = json_obj_long(&doc, root, "total", 0);
		if (more && total > 0) {
			*more = (long)(offset + count) < total;
		}
	}
	json_free(&doc);
	free(body);
	return count;
}

static void parse_book(const json_doc_t *doc, int item, abs_book_t *out) {
	memset(out, 0, sizeof(*out));
	out->progress = -1;
	identifier(doc, item, out->id, sizeof(out->id));
	int media = json_get(doc, item, "media");
	int metadata = json_get(doc, media, "metadata");
	json_obj_str(doc, metadata, "title", out->title, sizeof(out->title));
	json_obj_str(doc, metadata, "authorName", out->author, sizeof(out->author));
	json_obj_str(doc, metadata, "narratorName", out->narrator, sizeof(out->narrator));
	json_obj_str(doc, metadata, "seriesName", out->series, sizeof(out->series));
	json_obj_str(doc, metadata, "seriesSequence", out->series_sequence, sizeof(out->series_sequence));
	json_obj_str(doc, metadata, "description", out->description, sizeof(out->description));
	json_obj_str(doc, metadata, "publisher", out->publisher, sizeof(out->publisher));
	json_obj_str(doc, metadata, "publishedYear", out->published_year, sizeof(out->published_year));
	json_obj_str(doc, metadata, "language", out->language, sizeof(out->language));
	out->duration = json_obj_double(doc, media, "duration", 0);
	out->num_files = (int)json_obj_long(doc, media, "numAudioFiles", 0);
	{
		char cover[256] = {0};
		out->has_cover = json_obj_str(doc, media, "coverPath", cover, sizeof(cover)) && cover[0];
	}
	out->explicit_content = json_obj_bool(doc, metadata, "explicit", false);
	int progress = json_get(doc, item, "mediaProgress");
	if (progress >= 0) {
		out->progress = json_obj_double(doc, progress, "progress", -1);
		out->current_time = json_obj_double(doc, progress, "currentTime", 0);
		out->is_finished = json_obj_bool(doc, progress, "isFinished", false);
	}
}

bool abs_get_book(const char *item_id, abs_book_t *out, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!item_id || !item_id[0] || !out) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	char path[ABS_URL_MAX];
	snprintf(path, sizeof(path), "/api/items/%s", item_id);
	char *body = NULL;
	json_doc_t doc;
	if (!api_json("GET", path, NULL, false, &body, &doc, error, error_size)) {
		return false;
	}
	parse_book(&doc, json_root(&doc), out);
	json_free(&doc);
	free(body);
	return true;
}

int abs_get_files(const char *item_id, abs_file_t *files, int max, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!item_id || !item_id[0] || !files || max <= 0) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return -1;
	}
	char path[ABS_URL_MAX];
	snprintf(path, sizeof(path), "/api/items/%s", item_id);
	char *body = NULL;
	json_doc_t doc;
	if (!api_json("GET", path, NULL, false, &body, &doc, error, error_size)) {
		return -1;
	}
	int root = json_root(&doc);
	int media = json_get(&doc, root, "media");
	int audio_files = json_get(&doc, media, "audioFiles");
	int n = json_len(&doc, audio_files);
	int count = 0;
	for (int i = 0; i < n && count < max; i++) {
		int obj = json_at(&doc, audio_files, i);
		abs_file_t *file = &files[count];
		memset(file, 0, sizeof(*file));
		int ino_tok = json_get(&doc, obj, "ino");
		if (ino_tok >= 0 && doc.toks[ino_tok].type == JSON_NUMBER) {
			const json_tok_t *t = &doc.toks[ino_tok];
			size_t len = (size_t)(t->end - t->start);
			if (len && len < sizeof(file->ino)) {
				memcpy(file->ino, doc.text + t->start, len);
				file->ino[len] = '\0';
			}
		} else {
			json_str_exact(&doc, ino_tok, file->ino, sizeof(file->ino));
		}
		int file_metadata = json_get(&doc, obj, "metadata");
		json_obj_str(&doc, file_metadata, "filename", file->filename, sizeof(file->filename));
		char ext[16] = {0};
		json_obj_str(&doc, file_metadata, "ext", ext, sizeof(ext));
		snprintf(file->ext, sizeof(file->ext), "%s", ext[0] == '.' ? ext + 1 : ext);
		for (char *p = file->ext; *p; p++) {
			if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
		}
		file->duration = json_obj_double(&doc, obj, "duration", 0);
		if (!file->ino[0] || !file->filename[0]) {
			continue;
		}
		count++;
	}
	json_free(&doc);
	free(body);
	return count;
}

bool abs_ext_streamable(const char *ext) {
	if (!ext || !ext[0]) {
		return false;
	}
	return strcasecmp(ext, "mp3") == 0 || strcasecmp(ext, "flac") == 0 || strcasecmp(ext, "opus") == 0 ||
		   strcasecmp(ext, "dsf") == 0 || strcasecmp(ext, "dff") == 0;
}

bool abs_track_is_hls(const abs_track_t *track) {
	if (!track) {
		return true;
	}
	if (strstr(track->content_url, "/hls/") || strstr(track->mime, "mpegurl") || strstr(track->mime, "dash")) {
		return true;
	}
	return false;
}

// Percent-encodes a server-relative path segment by segment, preserving '/'.
static void encode_path(const char *in, char *out, size_t size) {
	size_t n = 0;
	const char *p = in;
	while (*p && n + 4 < size) {
		const char *slash = strchr(p, '/');
		size_t seg = slash ? (size_t)(slash - p) : strlen(p);
		if (seg) {
			char segment[1024];
			if (seg >= sizeof(segment)) {
				seg = sizeof(segment) - 1;
			}
			memcpy(segment, p, seg);
			segment[seg] = '\0';
			char encoded[3072];
			http_url_encode(segment, encoded, sizeof(encoded));
			size_t len = strlen(encoded);
			if (n + len >= size) {
				break;
			}
			memcpy(out + n, encoded, len);
			n += len;
		}
		if (!slash) {
			break;
		}
		if (n + 1 >= size) {
			break;
		}
		out[n++] = '/';
		p = slash + 1;
	}
	out[n] = '\0';
}

bool abs_track_stream_url(const abs_track_t *track, char *out, size_t size, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!track || !track->content_url[0] || !out || !size) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	if (abs_track_is_hls(track)) {
		reason(error, error_size, "audiobookshelf_hls_unsupported");
		return false;
	}
	char server[ABS_SERVER_MAX];
	char token[ABS_TOKEN_MAX];
	snapshot(server, sizeof(server), token, sizeof(token));
	if (!server[0]) {
		reason(error, error_size, "audiobookshelf_not_configured");
		return false;
	}
	char encoded[3072];
	encode_path(track->content_url, encoded, sizeof(encoded));
	int n = snprintf(out, size, "%s%s?token=%s", server, encoded, token);
	memset(token, 0, sizeof(token));
	if (n < 0 || (size_t)n >= size) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		return false;
	}
	return true;
}

bool abs_file_download_url(const char *item_id, const char *ino, char *out, size_t size, char *error,
						   size_t error_size) {
	reason(error, error_size, "");
	if (!item_id || !item_id[0] || !ino || !ino[0] || !out || !size) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	char server[ABS_SERVER_MAX];
	char token[ABS_TOKEN_MAX];
	snapshot(server, sizeof(server), token, sizeof(token));
	if (!server[0]) {
		reason(error, error_size, "audiobookshelf_not_configured");
		return false;
	}
	int n = snprintf(out, size, "%s/api/items/%s/file/%s/download?token=%s", server, item_id, ino, token);
	memset(token, 0, sizeof(token));
	if (n < 0 || (size_t)n >= size) {
		reason(error, error_size, "audiobookshelf_invalid_url");
		return false;
	}
	return true;
}

bool abs_cover_url(const char *item_id, char *out, size_t size) {
	if (!item_id || !item_id[0] || !out || !size) {
		return false;
	}
	char server[ABS_SERVER_MAX];
	char token[ABS_TOKEN_MAX];
	snapshot(server, sizeof(server), token, sizeof(token));
	if (!server[0]) {
		return false;
	}
	int n = snprintf(out, size, "%s/api/items/%s/cover?token=%s", server, item_id, token);
	memset(token, 0, sizeof(token));
	return n >= 0 && (size_t)n < size;
}

static void parse_tracks(const json_doc_t *doc, int tracks_arr, abs_session_t *session) {
	int n = json_len(doc, tracks_arr);
	session->track_count = 0;
	for (int i = 0; i < n && session->track_count < ABS_MAX_TRACKS; i++) {
		int obj = json_at(doc, tracks_arr, i);
		abs_track_t *track = &session->tracks[session->track_count];
		memset(track, 0, sizeof(*track));
		track->index = (int)json_obj_long(doc, obj, "index", i + 1);
		json_obj_str(doc, obj, "title", track->title, sizeof(track->title));
		json_obj_str(doc, obj, "contentUrl", track->content_url, sizeof(track->content_url));
		json_obj_str(doc, obj, "mimeType", track->mime, sizeof(track->mime));
		track->duration = json_obj_double(doc, obj, "duration", 0);
		track->start_offset = json_obj_double(doc, obj, "startOffset", 0);
		int metadata = json_get(doc, obj, "metadata");
		char ext[16] = {0};
		json_obj_str(doc, metadata, "ext", ext, sizeof(ext));
		if (ext[0] == '.') {
			snprintf(track->ext, sizeof(track->ext), "%s", ext + 1);
		} else {
			snprintf(track->ext, sizeof(track->ext), "%s", ext);
		}
		if (!track->ext[0]) {
			// Fall back to the content URL's extension.
			const char *dot = strrchr(track->content_url, '.');
			if (dot && dot[1]) {
				snprintf(track->ext, sizeof(track->ext), "%s", dot + 1);
				for (char *p = track->ext; *p; p++) {
					if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
					if (*p == '/' || *p == '?' || *p == ' ') *p = '\0';
				}
			}
		}
		if (!track->content_url[0]) {
			continue;
		}
		session->track_count++;
	}
}

static void parse_chapters(const json_doc_t *doc, int chapters_arr, abs_session_t *session) {
	int n = json_len(doc, chapters_arr);
	session->chapter_count = 0;
	for (int i = 0; i < n && session->chapter_count < ABS_MAX_CHAPTERS; i++) {
		int obj = json_at(doc, chapters_arr, i);
		abs_chapter_t *chapter = &session->chapters[session->chapter_count];
		memset(chapter, 0, sizeof(*chapter));
		chapter->id = (int)json_obj_long(doc, obj, "id", i);
		json_obj_str(doc, obj, "title", chapter->title, sizeof(chapter->title));
		chapter->start = json_obj_double(doc, obj, "start", 0);
		chapter->end = json_obj_double(doc, obj, "end", 0);
		if (!chapter->title[0]) {
			snprintf(chapter->title, sizeof(chapter->title), "Chapter %d", i + 1);
		}
		session->chapter_count++;
	}
}

bool abs_open_session(const char *item_id, abs_session_t *out, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!item_id || !item_id[0] || !out) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	memset(out, 0, sizeof(*out));
	out->book.progress = -1;
	char path[ABS_URL_MAX];
	snprintf(path, sizeof(path), "/api/items/%s/play", item_id);
	// The server decides direct play vs transcode; ask for direct play of the
	// original files, which is what the player's decoders read.
	const char *body = "{\"mediaPlayer\":\"html5\",\"forceDirect\":true}";
	char *resp = NULL;
	json_doc_t doc;
	if (!api_json("POST", path, body, false, &resp, &doc, error, error_size)) {
		return false;
	}
	int root = json_root(&doc);
	identifier(&doc, root, out->session_id, sizeof(out->session_id));
	// The session's own id is at the root as "id"; the book it belongs to is
	// "itemId", which is not the same field and must not be read as one.
	if (!json_str_exact(&doc, json_get(&doc, root, "itemId"), out->item_id, sizeof(out->item_id))) {
		out->item_id[0] = '\0';
	}
	if (!out->item_id[0]) {
		snprintf(out->item_id, sizeof(out->item_id), "%s", item_id);
	}
	out->duration = json_obj_double(&doc, root, "duration", 0);
	out->current_time = json_obj_double(&doc, root, "currentTime", 0);
	int metadata = json_get(&doc, root, "mediaMetadata");
	json_obj_str(&doc, metadata, "title", out->book.title, sizeof(out->book.title));
	json_obj_str(&doc, metadata, "authorName", out->book.author, sizeof(out->book.author));
	json_obj_str(&doc, metadata, "narratorName", out->book.narrator, sizeof(out->book.narrator));
	json_obj_str(&doc, metadata, "seriesName", out->book.series, sizeof(out->book.series));
	json_obj_str(&doc, metadata, "seriesSequence", out->book.series_sequence, sizeof(out->book.series_sequence));
	json_obj_str(&doc, metadata, "description", out->book.description, sizeof(out->book.description));
	json_obj_str(&doc, metadata, "publisher", out->book.publisher, sizeof(out->book.publisher));
	json_obj_str(&doc, metadata, "publishedYear", out->book.published_year, sizeof(out->book.published_year));
	json_obj_str(&doc, metadata, "language", out->book.language, sizeof(out->book.language));
	out->book.duration = out->duration;
	out->book.current_time = out->current_time;
	parse_tracks(&doc, json_get(&doc, root, "audioTracks"), out);
	parse_chapters(&doc, json_get(&doc, root, "chapters"), out);
	json_free(&doc);
	free(resp);
	if (!out->session_id[0] || out->track_count == 0) {
		reason(error, error_size, "audiobookshelf_invalid_response");
		set_last_error("audiobookshelf_invalid_response");
		return false;
	}
	// A transcoded (HLS) session cannot be decoded by the RAM ring. Fall back
	// to the original files through the download endpoint, which is direct
	// play of the same bytes the session would have transcoded.
	bool any_hls = false;
	for (int i = 0; i < out->track_count; i++) {
		if (abs_track_is_hls(&out->tracks[i])) {
			any_hls = true;
			break;
		}
	}
	if (any_hls) {
		abs_book_t book;
		if (abs_get_book(item_id, &book, NULL, 0)) {
			// Rebuild tracks from the item's audio files.
			char detail_path[ABS_URL_MAX];
			snprintf(detail_path, sizeof(detail_path), "/api/items/%s", item_id);
			char *detail_body = NULL;
			json_doc_t detail_doc;
			if (api_json("GET", detail_path, NULL, false, &detail_body, &detail_doc, NULL, 0)) {
				int detail_root = json_root(&detail_doc);
				int media = json_get(&detail_doc, detail_root, "media");
				int files = json_get(&detail_doc, media, "audioFiles");
				int n = json_len(&detail_doc, files);
				int rebuilt = 0;
				double offset = 0;
				for (int i = 0; i < n && rebuilt < ABS_MAX_TRACKS; i++) {
					int obj = json_at(&detail_doc, files, i);
					int file_metadata = json_get(&detail_doc, obj, "metadata");
					char ino[ABS_ID_MAX] = {0};
					identifier(&detail_doc, obj, ino, sizeof(ino));
					// The download URL needs the file's ino, not the item id.
					int ino_tok = json_get(&detail_doc, obj, "ino");
					if (ino_tok >= 0 && detail_doc.toks[ino_tok].type == JSON_NUMBER) {
						const json_tok_t *t = &detail_doc.toks[ino_tok];
						size_t len = (size_t)(t->end - t->start);
						if (len && len < sizeof(ino)) {
							memcpy(ino, detail_doc.text + t->start, len);
							ino[len] = '\0';
						}
					}
					if (!ino[0]) {
						continue;
					}
					abs_track_t *track = &out->tracks[rebuilt];
					memset(track, 0, sizeof(*track));
					track->index = (int)json_obj_long(&detail_doc, obj, "index", i + 1);
					json_obj_str(&detail_doc, file_metadata, "filename", track->title, sizeof(track->title));
					json_obj_str(&detail_doc, obj, "mimeType", track->mime, sizeof(track->mime));
					char ext[16] = {0};
					json_obj_str(&detail_doc, file_metadata, "ext", ext, sizeof(ext));
					snprintf(track->ext, sizeof(track->ext), "%s", ext[0] == '.' ? ext + 1 : ext);
					track->duration = json_obj_double(&detail_doc, obj, "duration", 0);
					track->start_offset = offset;
					offset += track->duration;
					// Encode the ino as the content URL's file segment marker:
					// the stream module rebuilds the download URL from it.
					snprintf(track->content_url, sizeof(track->content_url), "/api/items/%s/file/%s/download",
							 item_id, ino);
					rebuilt++;
				}
				json_free(&detail_doc);
				free(detail_body);
				if (rebuilt > 0) {
					out->track_count = rebuilt;
				}
			}
		}
	}
	set_last_error("");
	return true;
}

bool abs_sync_session(const char *session_id, double current_time, double time_listened, double duration,
					  char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!session_id || !session_id[0]) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	char path[ABS_URL_MAX];
	snprintf(path, sizeof(path), "/api/session/%s/sync", session_id);
	char body[256];
	snprintf(body, sizeof(body), "{\"currentTime\":%.3f,\"timeListened\":%.3f,\"duration\":%.3f}", current_time,
			 time_listened, duration);
	char *resp = NULL;
	json_doc_t doc;
	if (!api_json("POST", path, body, false, &resp, &doc, error, error_size)) {
		return false;
	}
	json_free(&doc);
	free(resp);
	return true;
}

bool abs_close_session(const char *session_id, double current_time, double time_listened, double duration,
					   char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!session_id || !session_id[0]) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	char path[ABS_URL_MAX];
	snprintf(path, sizeof(path), "/api/session/%s/close", session_id);
	char body[256];
	snprintf(body, sizeof(body), "{\"currentTime\":%.3f,\"timeListened\":%.3f,\"duration\":%.3f}", current_time,
			 time_listened, duration);
	char *resp = NULL;
	json_doc_t doc;
	if (!api_json("POST", path, body, false, &resp, &doc, error, error_size)) {
		return false;
	}
	json_free(&doc);
	free(resp);
	return true;
}

bool abs_get_progress(const char *item_id, abs_progress_t *out, char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!item_id || !item_id[0] || !out) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	memset(out, 0, sizeof(*out));
	char path[ABS_URL_MAX];
	snprintf(path, sizeof(path), "/api/me/progress/%s", item_id);
	char *resp = NULL;
	json_doc_t doc;
	if (!api_json("GET", path, NULL, false, &resp, &doc, error, error_size)) {
		return false;
	}
	int root = json_root(&doc);
	out->duration = json_obj_double(&doc, root, "duration", 0);
	out->progress = json_obj_double(&doc, root, "progress", 0);
	out->current_time = json_obj_double(&doc, root, "currentTime", 0);
	out->is_finished = json_obj_bool(&doc, root, "isFinished", false);
	out->hide_from_continue = json_obj_bool(&doc, root, "hideFromContinueListening", false);
	json_free(&doc);
	free(resp);
	return true;
}

bool abs_update_progress(const char *item_id, double current_time, double duration, bool is_finished,
						 char *error, size_t error_size) {
	reason(error, error_size, "");
	if (!item_id || !item_id[0]) {
		reason(error, error_size, "audiobookshelf_invalid_id");
		return false;
	}
	char path[ABS_URL_MAX];
	snprintf(path, sizeof(path), "/api/me/progress/%s", item_id);
	double progress = duration > 0 ? current_time / duration : 0;
	if (progress < 0) progress = 0;
	if (progress > 1) progress = 1;
	char body[256];
	snprintf(body, sizeof(body), "{\"duration\":%.3f,\"progress\":%.6f,\"currentTime\":%.3f,\"isFinished\":%s}",
			 duration, progress, current_time, is_finished ? "true" : "false");
	char *resp = NULL;
	json_doc_t doc;
	if (!api_json("PATCH", path, body, false, &resp, &doc, error, error_size)) {
		return false;
	}
	json_free(&doc);
	free(resp);
	return true;
}
