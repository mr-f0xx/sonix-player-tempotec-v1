// Regression test for podcast episodes that go through long analytics and
// attribution redirect chains (podtrac, pdst.fm, mgln.ai, pscrb.fm,
// megaphone). The enclosure of shows like The Daily, Pod Save America and
// The Yard can take eight or more hops before the audio; a cap of five
// redirects made http_stream_open() fail with no error at all, which the
// podcast page showed as "Cannot reach the podcast server".
//
// Plain C: loopback only, no SDL, ALSA or external network.
// Build: cc -I.. -std=gnu11 -Wall -Wextra -Werror test_http_redirects.c
//                          ../src/system/net/http.c ../src/system/net/tls.c
//                          ../src/system/core/config.c -lpthread -ldl -lm

#include "../src/system/net/http.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *tr(const char *key) {
	return key;
}

static int failures;

#define CHECK(cond)                                                              \
	do {                                                                     \
		if (!(cond)) {                                                   \
			failures++;                                              \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
		}                                                                \
	} while (0)

typedef enum { LOC_ABSOLUTE, LOC_RELATIVE, LOC_SCHEME_RELATIVE } loc_style_t;

typedef struct {
	int hops; // number of 302 responses before the final 200
	loc_style_t style;
	int port;
	bool listening;
	bool stop;
	pthread_t thread;
} server_t;

static const char payload[] = "PODCAST-AUDIO-REGRESSION-FIXTURE";

// One connection at a time: every hop is a fresh TCP connection because
// http.c sends "Connection: close" and reads no redirect body.
static void serve_one(int fd, const server_t *s) {
	char req[4096];
	size_t used = 0;
	while (used + 1 < sizeof(req)) {
		ssize_t n = recv(fd, req + used, sizeof(req) - used - 1, 0);
		if (n <= 0) {
			close(fd);
			return;
		}
		used += (size_t)n;
		req[used] = '\0';
		if (strstr(req, "\r\n\r\n") || strstr(req, "\n\n")) {
			break;
		}
	}

	char path[512] = "/";
	if (sscanf(req, "GET %511s", path) != 1) {
		close(fd);
		return;
	}
	int hop = 0;
	const char *p = strrchr(path, '/');
	if (p && sscanf(p + 1, "%d", &hop) != 1) {
		hop = 0;
	}

	char response[4096];
	int len;
	if (hop < s->hops) {
		char loc[1024];
		if (s->style == LOC_ABSOLUTE) {
			snprintf(loc, sizeof(loc), "http://127.0.0.1:%d/hop/%d", s->port, hop + 1);
		} else if (s->style == LOC_RELATIVE) {
			// Asked for /dir/hop/N, answer relative to that directory.
			snprintf(loc, sizeof(loc), "hop/%d", hop + 1);
		} else {
			snprintf(loc, sizeof(loc), "//127.0.0.1:%d/hop/%d", s->port, hop + 1);
		}
		len = snprintf(response, sizeof(response),
					   "HTTP/1.0 302 Found\r\n"
					   "Location: %s\r\n"
					   "Content-Length: 0\r\n"
					   "Connection: close\r\n"
					   "\r\n",
					   loc);
	} else {
		len = snprintf(response, sizeof(response),
					   "HTTP/1.0 200 OK\r\n"
					   "Content-Type: audio/mpeg\r\n"
					   "Content-Length: %zu\r\n"
					   "Connection: close\r\n"
					   "\r\n"
					   "%s",
					   sizeof(payload) - 1, payload);
	}
	if (len > 0 && (size_t)len < sizeof(response)) {
		ssize_t sent = 0;
		while (sent < len) {
			ssize_t n = send(fd, response + sent, (size_t)(len - sent), MSG_NOSIGNAL);
			if (n <= 0) {
				break;
			}
			sent += n;
		}
	}
	close(fd);
}

static void *server_run(void *arg) {
	server_t *s = arg;
	int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_fd < 0) {
		return NULL;
	}
	int one = 1;
	setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (bind(listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(listen_fd, 16) != 0) {
		close(listen_fd);
		return NULL;
	}
	socklen_t len = sizeof(addr);
	if (getsockname(listen_fd, (struct sockaddr *)&addr, &len) != 0) {
		close(listen_fd);
		return NULL;
	}
	s->port = ntohs(addr.sin_port);
	s->listening = true;

	while (!s->stop) {
		struct pollfd pfd = {.fd = listen_fd, .events = POLLIN};
		if (poll(&pfd, 1, 100) <= 0) {
			continue;
		}
		int fd = accept(listen_fd, NULL, NULL);
		if (fd >= 0) {
			serve_one(fd, s);
		}
	}
	close(listen_fd);
	return NULL;
}

static void server_start(server_t *s, int hops, loc_style_t style) {
	memset(s, 0, sizeof(*s));
	s->hops = hops;
	s->style = style;
	if (pthread_create(&s->thread, NULL, server_run, s) != 0) {
		return;
	}
	while (!s->listening && !s->stop) {
		usleep(10000);
	}
}

static void server_stop(server_t *s) {
	s->stop = true;
	pthread_join(s->thread, NULL);
}

static void make_url(char *out, size_t size, const server_t *s, const char *path) {
	snprintf(out, size, "http://127.0.0.1:%d%s", s->port, path);
}

static void test_stream_chain(int hops, loc_style_t style) {
	server_t s;
	server_start(&s, hops, style);
	CHECK(s.port > 0);

	char url[256];
	const char *start = style == LOC_RELATIVE ? "/dir/hop/0" : "/hop/0";
	make_url(url, sizeof(url), &s, start);

	http_stream_t st;
	memset(&st, 0, sizeof(st));
	bool ok = http_stream_open(&st, url, 5);
	CHECK(ok);
	if (ok) {
		CHECK(st.content_type[0] && strcmp(st.content_type, "audio/mpeg") == 0);
		CHECK((size_t)st.content_length == sizeof(payload) - 1);
		CHECK(strstr(http_last_final_url(), "/hop/") != NULL);
		char buf[128];
		int n = http_stream_read(&st, buf, sizeof(buf));
		CHECK(n == (int)(sizeof(payload) - 1));
		CHECK(n > 0 && memcmp(buf, payload, (size_t)n) == 0);
		http_stream_close(&st);
	}
	server_stop(&s);
}

static void test_get_chain(int hops) {
	server_t s;
	server_start(&s, hops, LOC_ABSOLUTE);
	CHECK(s.port > 0);

	char url[256];
	make_url(url, sizeof(url), &s, "/hop/0");

	char *body = NULL;
	size_t len = 0;
	bool ok = http_get(url, &body, &len, 4096, 5);
	CHECK(ok);
	if (ok) {
		CHECK(len == sizeof(payload) - 1 && body && memcmp(body, payload, len) == 0);
		CHECK(strstr(http_last_final_url(), "/hop/") != NULL);
		free(body);
	}
	server_stop(&s);
}

static void test_limit_exceeded(void) {
	server_t s;
	server_start(&s, HTTP_MAX_REDIRECTS + 2, LOC_ABSOLUTE);
	CHECK(s.port > 0);

	char url[256];
	make_url(url, sizeof(url), &s, "/hop/0");

	char *body = (char *)"untouched";
	size_t len = 0;
	CHECK(!http_get(url, &body, &len, 4096, 5));
	CHECK(strcmp(body, "untouched") == 0);
	CHECK(http_last_error() && strcmp(http_last_error(), "http_too_many_redirects") == 0);

	http_stream_t st;
	memset(&st, 0, sizeof(st));
	CHECK(!http_stream_open(&st, url, 5));
	CHECK(st.fd < 0);
	CHECK(http_last_error() && strcmp(http_last_error(), "http_too_many_redirects") == 0);

	server_stop(&s);
}

int main(void) {
	signal(SIGPIPE, SIG_IGN);

	// The podcast chains that failed with the old cap of five.
	test_stream_chain(9, LOC_ABSOLUTE);
	test_get_chain(12);
	test_stream_chain(9, LOC_RELATIVE);
	test_stream_chain(9, LOC_SCHEME_RELATIVE);

	// A genuine loop must still be bounded and give a reason.
	test_limit_exceeded();

	if (failures) {
		fprintf(stderr, "http-redirects: %d failure(s)\n", failures);
		return 1;
	}
	fprintf(stderr, "http-redirects: passed long chains, relative locations and redirect cap\n");
	return 0;
}
