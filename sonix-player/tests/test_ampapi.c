#include "src/system/streaming/ampapi.h"

#include "src/system/net/http.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

// The MusicKit client against a local socket that plays amp-api: the search
// in all four kinds, the library's own lists, and every drill-down. What is
// checked is the URL each call builds (the storefront, the kind, the id
// sanitation, the limits), the two tokens riding the headers, and the rows
// each answer fills. The card is nowhere: this module never touches it.

static int failures;
#define CHECK(cond)                                                                 \
	do {                                                                            \
		if (!(cond)) {                                                              \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
			failures++;                                                             \
		}                                                                           \
	} while (0)

// --- the canned answers, one per endpoint shape ----------------------------

static const char *SEARCH_SONGS_JSON =
	"{\"results\": {\"songs\": {\"data\": [{\"id\": \"144001611\", \"type\": \"songs\", \"attributes\": {\"name\": \"Tada Ki"
	"mi ni Hare\", \"artistName\": \"Yorushika\", \"albumName\": \"Hitchcock\", \"durationInMillis\": 198971, \"artwo"
	"rk\": {\"url\": \"https://is1.example/100x100bb.jpg\"}, \"previews\": [{\"url\": \"http://127.0.0.1:PORT/prev/"
	"144001611.m4a\"}]}, \"relationships\": {\"albums\": {\"data\": [{\"id\": \"1648875799\", \"type\": \"albums\"}]}}}]"
	"}}}";

static const char *SEARCH_ALBUMS_JSON =
	"{\"results\": {\"albums\": {\"data\": [{\"id\": \"1648875799\", \"type\": \"albums\", \"attributes\": {\"name\": \"Hitc"
	"hcock\", \"artistName\": \"Yorushika\", \"artwork\": {\"url\": \"https://is1.example/100x100bb.jpg\"}, \"trackCo"
	"unt\": 6}}]}}}";

static const char *SEARCH_ARTISTS_JSON =
	"{\"results\": {\"artists\": {\"data\": [{\"id\": \"264736060\", \"type\": \"artists\", \"attributes\": {\"name\": \"Yor"
	"ushika\", \"genreNames\": [\"J-Pop\", \"Rock\"]}}]}}}";

static const char *SEARCH_PLAYLISTS_JSON =
	"{\"results\": {\"playlists\": {\"data\": [{\"id\": \"pl.f59a\", \"type\": \"playlists\", \"attributes\": {\"name\": \"T"
	"oday's Hits\", \"curatorName\": \"Apple Music Pop\", \"artwork\": {\"url\": \"https://is1.example/100x100bb.jp"
	"g\"}}}]}}}";

// The library's own songs: no previews, and the second row carries no
// artwork either -- the rows the account owns are thinner than the catalog's.
static const char *LIBRARY_SONGS_JSON =
	"{\"data\":["
	"{\"id\":\"l5abc\",\"type\":\"library-songs\",\"attributes\":{"
	"\"name\":\"Owned Song\",\"artistName\":\"Owned Artist\","
	"\"albumName\":\"Owned Album\",\"durationInMillis\":200000,"
	"\"playParams\":{\"id\":\"l5abc\",\"catalogId\":\"555555\",\"kind\":\"song\",\"isLibrary\":true}}},"
	"{\"id\":\"l6def\",\"type\":\"library-songs\",\"attributes\":{"
	"\"name\":\"Thin Song\",\"artistName\":\"X\",\"albumName\":\"Y\"}}]}";

static const char *ALBUM_TRACKS_JSON =
	"{\"data\":["
	"{\"id\":\"555\",\"type\":\"songs\",\"attributes\":{"
	"\"name\":\"Hitchcock\",\"artistName\":\"Yorushika\","
	"\"albumName\":\"Hitchcock\",\"durationInMillis\":210000,"
	"\"previews\":[{\"url\":\"http://127.0.0.1:PORT/prev/555.m4a\"}]}},"
	"{\"id\":\"144001611\",\"type\":\"songs\",\"attributes\":{"
	"\"name\":\"Tada Kimi ni Hare\",\"artistName\":\"Yorushika\","
	"\"albumName\":\"Hitchcock\",\"durationInMillis\":198971,"
	"\"previews\":[{\"url\":\"http://127.0.0.1:PORT/prev/144001611.m4a\"}]}}]}";

static const char *PLAYLIST_TRACKS_JSON =
	"{\"data\":["
	"{\"id\":\"9001\",\"type\":\"song\",\"attributes\":{"
	"\"name\":\"Track One\",\"artistName\":\"A1\",\"albumName\":\"AL1\","
	"\"durationInMillis\":1000,"
	"\"previews\":[{\"url\":\"http://127.0.0.1:PORT/prev/9001.m4a\"}]}}]}";

static const char *ARTIST_ALBUMS_JSON =
	"{\"data\":["
	"{\"id\":\"1447\",\"type\":\"albums\",\"attributes\":{"
	"\"name\":\"Album A\",\"artistName\":\"Yorushika\","
	"\"artwork\":{\"url\":\"https://is1.example/100x100bb.jpg\"}}},{"
	"\"id\":\"1448\",\"type\":\"albums\",\"attributes\":{"
	"\"name\":\"Album B\",\"artistName\":\"Yorushika\"}}]}";

static const char *LIBRARY_ALBUM_TRACKS_JSON =
	"{\"data\":["
	"{\"id\":\"lT1\",\"type\":\"library-songs\",\"attributes\":{"
	"\"name\":\"Owned Track\",\"artistName\":\"Owned Artist\","
	"\"albumName\":\"Owned Album\",\"durationInMillis\":3000}}]}";

static const char *LIBRARY_ARTIST_ALBUMS_JSON =
	"{\"data\":["
	"{\"id\":\"lAlb1\",\"type\":\"library-albums\",\"attributes\":{"
	"\"name\":\"Owned Album\",\"artistName\":\"Owned Artist\"}}]}";

static const char *LYRICS_JSON =
	"{\"data\":[{\"id\":\"144001611\",\"type\":\"lyrics\",\"attributes\":{"
	"\"ttml\":\"<?xml version=\\\"1.0\\\"?><tt><body><div>"
	"<p begin=\\\"12.500s\\\">Hello &amp; goodbye</p>"
	"<p begin=\\\"00:15.250\\\">Second line</p>"
	"</div></body></tt>\"}}]}";

static const char *NO_LYRICS_JSON = "{\"data\":[]}";

static const char *STOREFRONT_JSON =
	"{\"data\":[{\"id\":\"jp\",\"type\":\"storefronts\"}]}";
static const char *RECOMMENDATIONS_JSON =
	"{\"data\":[{\"id\":\"rec1\",\"type\":\"personal-recommendation\",\"attributes\":"
	"{\"kind\":\"music-recommendations\",\"title\":{\"stringForDisplay\":\"Test Shelf\"}},"
	"\"relationships\":{\"contents\":{\"data\":[{\"id\":\"1633175206\",\"type\":\"albums\","
	"\"attributes\":{\"name\":\"Shelf Album\",\"artistName\":\"Shelf Artist\","
	"\"artwork\":{\"url\":\"https://is1.example/{w}x{h}bb.jpg\"},\"playParams\":{\"id\":\"1633175206\",\"kind\":\"album\"}}}]}}},"
	"{\"id\":\"rec2\",\"type\":\"personal-recommendation\",\"attributes\":"
	"{\"kind\":\"music-recommendations\",\"title\":{\"stringForDisplay\":\"Stations\"}},"
	"\"relationships\":{\"contents\":{\"data\":[{\"id\":\"ra.test\",\"type\":\"stations\","
	"\"attributes\":{\"name\":\"Test Station\",\"artwork\":{\"url\":\"https://is1.example/{w}x{h}bb.jpg\"}}}]}}}]}";

static const char *CHARTS_JSON =
	"{\"results\":{\"songs\":[{\"name\":\"Top Songs\",\"data\":[{\"id\":\"900\",\"type\":\"songs\","
	"\"attributes\":{\"name\":\"Chart Song\",\"artistName\":\"Chart Artist\"}}]}],"
	"\"albums\":[{\"name\":\"Top Albums\",\"data\":[{\"id\":\"901\",\"type\":\"albums\","
	"\"attributes\":{\"name\":\"Chart Album\",\"artistName\":\"Chart Artist\"}}]}],"
	"\"playlists\":[{\"name\":\"Top Playlists\",\"data\":[{\"id\":\"pl.chart\",\"type\":\"playlists\","
	"\"attributes\":{\"name\":\"Chart Playlist\",\"curatorName\":\"Apple Music\"}}]}]}}";

static const char *RECENT_STATIONS_JSON =
	"{\"data\":[{\"id\":\"ra.test\",\"type\":\"stations\",\"attributes\":"
	"{\"name\":\"Test Station\",\"artwork\":{\"url\":\"https://is1.example/{w}x{h}bb.jpg\"}}}]}";

static const char *STATION_TRACKS_JSON =
	"{\"data\":[{\"id\":\"777\",\"type\":\"songs\",\"attributes\":"
	"{\"name\":\"Station Song\",\"artistName\":\"Station Artist\",\"playParams\":{\"id\":\"777\",\"kind\":\"song\"}}}]}";

static const char *LIBRARY_SONG_RESOLVED_JSON =
	"{\"data\":{\"id\":\"i.lib1\",\"type\":\"library-songs\",\"attributes\":"
	"{\"name\":\"Owned Song\",\"playParams\":{\"catalogId\":\"555555\",\"id\":\"i.lib1\"}}}}";


static const char *BAD_TEXT = "<html>gateway timeout</html>";

// --- the socket the answers come from --------------------------------------

static int g_port;
static char g_last_path[300];  // the request line
static char g_last_req[2048];  // the whole head, headers included
static int g_hits;             // requests served
static pthread_mutex_t last_lock = PTHREAD_MUTEX_INITIALIZER;

static int listen_port(int *out) {
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		return -1;
	}
	struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) {
		close(fd);
		return -1;
	}
	socklen_t len = sizeof(addr);
	getsockname(fd, (struct sockaddr *)&addr, &len);
	*out = ntohs(addr.sin_port);
	return fd;
}

static void respond(int fd, int status, const char *text) {
	char head[128];
	snprintf(head, sizeof(head),
			 "HTTP/1.0 %d %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\n\r\n",
			 status, status == 200 ? "OK" : "Oops", strlen(text));
	if (write(fd, head, strlen(head)) < 0 || write(fd, text, strlen(text)) < 0) {
	}
}

// Serves whichever endpoint the path asks for; anything else is closed with
// no answer at all, which the transport reads as a failure.
static void *http_serve(void *arg) {
	int lfd = (int)(intptr_t)arg;
	for (;;) {
		int fd = accept(lfd, NULL, NULL);
		if (fd < 0) {
			return NULL;
		}
		char req[2048];
		size_t got = 0;
		bool whole = false;
		while (!whole && got < sizeof(req) - 1) {
			ssize_t r = read(fd, req + got, sizeof(req) - 1 - got);
			if (r <= 0) {
				break;
			}
			got += (size_t)r;
			req[got] = '\0';
			if (strstr(req, "\r\n\r\n")) {
				whole = true;
			}
		}
		pthread_mutex_lock(&last_lock);
		snprintf(g_last_req, sizeof(g_last_req), "%s", req);
		g_hits++;
		pthread_mutex_unlock(&last_lock);
		char *line_end = strstr(req, "\r\n");
		if (line_end) {
			*line_end = '\0';
		}
		pthread_mutex_lock(&last_lock);
		snprintf(g_last_path, sizeof(g_last_path), "%.280s", req);
		int hits = g_hits;
		pthread_mutex_unlock(&last_lock);
		(void)hits;

		const char *body = NULL;
		int status = 200;
		if (strstr(req, "/v1/catalog/us/search?") && strstr(req, "types=songs")) {
			body = SEARCH_SONGS_JSON;
		} else if (strstr(req, "/v1/catalog/us/search?") && strstr(req, "types=albums")) {
			body = SEARCH_ALBUMS_JSON;
		} else if (strstr(req, "/v1/catalog/us/search?") && strstr(req, "types=artists")) {
			body = SEARCH_ARTISTS_JSON;
		} else if (strstr(req, "/v1/catalog/us/search?") && strstr(req, "types=playlists")) {
			body = SEARCH_PLAYLISTS_JSON;
		} else if (strstr(req, "/v1/me/library/songs?")) {
			body = LIBRARY_SONGS_JSON;
		} else if (strstr(req, "/v1/catalog/jp/playlists/") && strstr(req, "/tracks")) {
			body = PLAYLIST_TRACKS_JSON;
		} else if (strstr(req, "/v1/catalog/gt/")) {
			// no answer at all: the socket just closes, which the
			// transport reads as silence
		} else if (strstr(req, "/v1/catalog/ft/")) {
			status = 500;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/nf/")) {
			status = 404;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/bj/")) {
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/") && strstr(req, "/albums/") &&
				   strstr(req, "/tracks")) {
			body = ALBUM_TRACKS_JSON;
		} else if (strstr(req, "/v1/me/recommendations")) {
			body = RECOMMENDATIONS_JSON;
		} else if (strstr(req, "/v1/catalog/jp/charts")) {
			body = CHARTS_JSON;
		} else if (strstr(req, "/v1/me/recent/radio-stations")) {
			body = RECENT_STATIONS_JSON;
		} else if (strstr(req, "/v1/me/stations/next-tracks/ra.test")) {
			body = STATION_TRACKS_JSON;
		} else if (strstr(req, "/v1/me/library/songs/i.lib1") && !strstr(req, "/tracks")) {
			body = LIBRARY_SONG_RESOLVED_JSON;
		} else if (strstr(req, "/v1/me/library/songs/i.lib1/tracks")) {
			body = LIBRARY_ALBUM_TRACKS_JSON;
		} else if (strstr(req, "/v1/me/storefront")) {
			body = STOREFRONT_JSON;
		} else if (strstr(req, "/v1/catalog/us/songs/144001611/lyrics") ||
				   strstr(req, "/v1/catalog/jp/songs/144001611/lyrics")) {
			body = LYRICS_JSON;
		} else if (strstr(req, "/v1/catalog/us/songs/nolyrics/lyrics")) {
			body = NO_LYRICS_JSON;
		} else if (strstr(req, "/v1/catalog/us/songs/fail/lyrics") ||
				   strstr(req, "/v1/catalog/us/songs/fail/syllable-lyrics")) {
			status = 404;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/us/songs/syllableonly/lyrics")) {
			status = 404;
			body = BAD_TEXT;
		} else if (strstr(req, "/v1/catalog/us/songs/syllableonly/syllable-lyrics")) {
			body = LYRICS_JSON;
		} else if (strstr(req, "/v1/catalog/us/artists/264736060/albums")) {
			body = ARTIST_ALBUMS_JSON;
		} else if (strstr(req, "/v1/me/library/albums/lABC/tracks")) {
			body = LIBRARY_ALBUM_TRACKS_JSON;
		} else if (strstr(req, "/v1/me/library/artists/lART/albums")) {
			body = LIBRARY_ARTIST_ALBUMS_JSON;
		}
		if (body) {
			respond(fd, status, body);
		}
		close(fd);
	}
}

static void last_path(char *out, size_t size) {
	pthread_mutex_lock(&last_lock);
	snprintf(out, size, "%s", g_last_path);
	pthread_mutex_unlock(&last_lock);
}

static void last_req(char *out, size_t size) {
	pthread_mutex_lock(&last_lock);
	snprintf(out, size, "%s", g_last_req);
	pthread_mutex_unlock(&last_lock);
}

int main(void) {
	int lfd = listen_port(&g_port);
	CHECK(lfd >= 0);
	pthread_t server;
	pthread_create(&server, NULL, http_serve, (void *)(intptr_t)lfd);

	char base[64];
	snprintf(base, sizeof(base), "http://127.0.0.1:%d", g_port);
	ampapi_set_api(base);

	const char *dev = "dev-token-1", *user = "musertok";
	ampapi_song_t items[8];
	char error[192] = "";
	char path[300], req[2048];

	// --- the search, songs: the known shape ------------------------------
	int count = ampapi_search_songs(dev, user, "us", "hitchcock", items, 8, error,
									sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "144001611") == 0);
		CHECK(strcmp(items[0].title, "Tada Kimi ni Hare") == 0);
		CHECK(strcmp(items[0].artist, "Yorushika") == 0);
		CHECK(strcmp(items[0].album, "Hitchcock") == 0);
		CHECK(items[0].duration_ms == 198971);
		CHECK(strstr(items[0].preview, "/prev/144001611.m4a") != NULL);
		CHECK(strcmp(items[0].album_id, "1648875799") == 0);
		CHECK(strcmp(items[0].play_id, "144001611") == 0);
	}

	// --- the search, albums: the pill's other three kinds ----------------
	memset(items, 0, sizeof(items));
	count = ampapi_search_kind(dev, user, "us", AMPAPI_ALBUMS, "hitchcock", items, 8, error,
							   sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "1648875799") == 0);
		CHECK(strcmp(items[0].title, "Hitchcock") == 0);
		CHECK(strcmp(items[0].artist, "Yorushika") == 0);
	}

	// artists: the genres stand in for the artist field the rows read
	memset(items, 0, sizeof(items));
	count = ampapi_search_kind(dev, user, "us", AMPAPI_ARTISTS, "hitchcock", items, 8, error,
							   sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "264736060") == 0);
		CHECK(strcmp(items[0].title, "Yorushika") == 0);
		CHECK(strcmp(items[0].artist, "J-Pop") == 0);
	}

	// playlists: the curator reads as the artist
	memset(items, 0, sizeof(items));
	count = ampapi_search_kind(dev, user, "us", AMPAPI_PLAYLISTS, "hitchcock", items, 8, error,
							   sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "pl.f59a") == 0);
		CHECK(strcmp(items[0].title, "Today's Hits") == 0);
		CHECK(strcmp(items[0].artist, "Apple Music Pop") == 0);
	}

	// A kind the API does not take is refused before any request leaves.
	int hits_before;
	pthread_mutex_lock(&last_lock);
	hits_before = g_hits;
	pthread_mutex_unlock(&last_lock);
	count = ampapi_search_kind(dev, user, "us", "videos", "x", items, 8, error, sizeof(error));
	CHECK(count == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	pthread_mutex_lock(&last_lock);
	CHECK(g_hits == hits_before);
	pthread_mutex_unlock(&last_lock);

	// --- the library: the account's own, thinner rows ---------------------
	memset(items, 0, sizeof(items));
	count = ampapi_library_kind(dev, user, AMPAPI_SONGS, items, 8, error, sizeof(error));
	CHECK(count == 2);
	if (count == 2) {
		CHECK(strcmp(items[0].id, "l5abc") == 0);
		CHECK(strcmp(items[0].title, "Owned Song") == 0);
		CHECK(strcmp(items[0].artist, "Owned Artist") == 0);
		CHECK(strcmp(items[0].album, "Owned Album") == 0);
		CHECK(items[0].duration_ms == 200000);
		// the account's rows carry no preview and, on the second one, no
		// artwork: the fields read empty rather than crashing
		CHECK(items[0].preview[0] == '\0');
		CHECK(items[1].artwork[0] == '\0');
	}

	// A bad library kind is refused the same way.
	CHECK(ampapi_library_kind(dev, user, "radio", items, 8, error, sizeof(error)) == -1);

	// --- the drill-downs: catalog and library -----------------------------
	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, "jp", false, AMPAPI_COLLECTION_PLAYLIST, "pl.f59a",
							  items, 8, error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "9001") == 0);
		CHECK(strstr(items[0].preview, "/prev/9001.m4a") != NULL);
	}
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/playlists/pl.f59a/tracks?limit=8") != NULL);

	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ARTIST, "264736060",
							  items, 8, error, sizeof(error));
	CHECK(count == 2);
	if (count == 2) {
		CHECK(strcmp(items[0].title, "Album A") == 0);
		CHECK(strcmp(items[1].title, "Album B") == 0);
	}

	// The album-tracks entry point of the old shape rides the same core.
	memset(items, 0, sizeof(items));
	count = ampapi_album_tracks(dev, user, "us", "1648875799", items, 8, error, sizeof(error));
	CHECK(count == 2);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/us/albums/1648875799/tracks?limit=8") != NULL);

	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, NULL, true, AMPAPI_COLLECTION_ALBUM, "lABC", items, 8,
							  error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].id, "lT1") == 0);
		CHECK(strcmp(items[0].title, "Owned Track") == 0);
	}

	memset(items, 0, sizeof(items));
	count = ampapi_collection(dev, user, NULL, true, AMPAPI_COLLECTION_ARTIST, "lART", items, 8,
							  error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(items[0].title, "Owned Album") == 0);
	}

	// --- what the requests looked like on the wire -------------------------
	last_req(req, sizeof(req));
	CHECK(strstr(req, "Authorization: Bearer dev-token-1") != NULL);
	CHECK(strstr(req, "Cookie: media-user-token=musertok") != NULL);
	CHECK(strstr(req, "Origin: https://music.apple.com") != NULL);
	last_path(path, sizeof(path));
	// the library's artist drill-down rode the account, no storefront
	CHECK(strstr(path, "/v1/me/library/artists/lART/albums?limit=8") != NULL);

	// --- Apple Music lyrics ------------------------------------------------
	char *ttml = NULL;
	int lr = ampapi_lyrics(dev, user, "us", "144001611", &ttml, error, sizeof(error));
	CHECK(lr == 0);
	CHECK(ttml != NULL);
	if (ttml) {
		CHECK(strstr(ttml, "<tt>") != NULL);
		CHECK(strstr(ttml, "Hello &amp; goodbye") != NULL);
		CHECK(strstr(ttml, "Second line") != NULL);
	}
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/us/songs/144001611/lyrics") != NULL);
	last_req(req, sizeof(req));
	CHECK(strstr(req, "Authorization: Bearer dev-token-1") != NULL);
	CHECK(strstr(req, "Cookie: media-user-token=musertok") != NULL);
	CHECK(strstr(req, "Origin: https://music.apple.com") != NULL);
	free(ttml);
	ttml = NULL;
	CHECK(ampapi_lyrics(dev, user, "us", "nolyrics", &ttml, error, sizeof(error)) == -2);
	CHECK(ttml == NULL);
	CHECK(strcmp(error, "ampapi_no_lyrics") == 0);
	CHECK(ampapi_lyrics(dev, user, "us", "fail", &ttml, error, sizeof(error)) == -2);
	CHECK(strcmp(error, "ampapi_http_404") == 0);
	CHECK(ampapi_lyrics(dev, user, "us", "ab/cd", &ttml, error, sizeof(error)) == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	// No storefront given: the account's own storefront is asked for first.
	CHECK(ampapi_lyrics(dev, user, NULL, "144001611", &ttml, error, sizeof(error)) == 0);
	CHECK(ttml != NULL);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/songs/144001611/lyrics") != NULL);
	free(ttml);
	ttml = NULL;
	// A track whose line-level document is missing falls back to syllables.
	CHECK(ampapi_lyrics(dev, user, "us", "syllableonly", &ttml, error, sizeof(error)) == 0);
	CHECK(ttml != NULL);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/syllable-lyrics") != NULL);
	free(ttml);
	ttml = NULL;


	// the default storefront follows the player's language, whatever the
	// device's language file set: the code the mapping answers with is the
	// one the URL carries
	CHECK(ampapi_collection(dev, user, "", false, AMPAPI_COLLECTION_ALBUM, "1", items, 8,
							error, sizeof(error)) >= 0);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/albums/1/tracks") != NULL);
	// A legacy Store-Front value in the old config is not a catalog code:
	// it must resolve through /v1/me/storefront instead of causing HTTP 400.
	CHECK(ampapi_collection(dev, user, "143462-1,31", false, AMPAPI_COLLECTION_ALBUM, "1",
							items, 8, error, sizeof(error)) >= 0);
	last_path(path, sizeof(path));
	CHECK(strstr(path, "/v1/catalog/jp/albums/1/tracks") != NULL);

	// --- the guards: ids that would bend the path -------------------------
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "ab/cd", items, 8,
							error, sizeof(error)) == -1);
	CHECK(strcmp(error, "ampapi_bad_args") == 0);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "a?b", items, 8,
							error, sizeof(error)) == -1);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "..", items, 8,
							error, sizeof(error)) == -1);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "", items, 8,
							error, sizeof(error)) == -1);
	CHECK(ampapi_collection(dev, user, "us", false, AMPAPI_COLLECTION_ALBUM, "1", NULL, 8,
							error, sizeof(error)) == -1);

	// --- the API's own failures -------------------------------------------
	// a 5xx the transport refuses outright: the failure is -1, not an API
	// error, and the message says the server answered by saying no
	count = ampapi_collection(dev, user, "ft", false, AMPAPI_COLLECTION_ALBUM, "1", items,
							  8, error, sizeof(error));
	CHECK(count == -1);
	CHECK(error[0] != '\0');
	// a 4xx carries its error body through: the status lands in the message
	count = ampapi_collection(dev, user, "nf", false, AMPAPI_COLLECTION_ALBUM, "1", items,
							  8, error, sizeof(error));
	CHECK(count == -2);
	CHECK(strcmp(error, "ampapi_http_404") == 0);
	// a body that is not the JSON it promised reads as a bad body
	count = ampapi_collection(dev, user, "bj", false, AMPAPI_COLLECTION_ALBUM, "1", items,
							  8, error, sizeof(error));
	CHECK(count == -2);
	CHECK(strcmp(error, "ampapi_bad_json") == 0);
	// a path nothing serves closes the socket: the transport's failure
	count = ampapi_collection(dev, user, "gt", false, AMPAPI_COLLECTION_ALBUM, "1",
							  items, 8, error, sizeof(error));
	CHECK(count == -1);

	// bad arguments before anything else
	CHECK(ampapi_search_kind(NULL, user, "us", AMPAPI_SONGS, "x", items, 8, error,
							 sizeof(error)) == -1);
	CHECK(ampapi_search_kind(dev, "", "us", AMPAPI_SONGS, "x", items, 8, error,
							 sizeof(error)) == -1);
	CHECK(ampapi_library_kind(dev, user, AMPAPI_SONGS, items, 0, error, sizeof(error)) == -1);


	// --- library play_id and Android app tabs -----------------------------
	// Library resources carry playParams.catalogId for webPlayback.
	// (tested through the direct stub endpoint below via the fake server)
	// The search/library row above already verifies catalog play_id.

	// Home recommendations -> shelves with album and station cards.
	ampapi_shelf_t shelves[6];
	memset(shelves, 0, sizeof(shelves));
	count = ampapi_home(dev, user, shelves, 6, 8, error, sizeof(error));
	CHECK(count == 2);
	if (count == 2) {
		CHECK(strcmp(shelves[0].title, "Test Shelf") == 0);
		CHECK(strcmp(shelves[0].items[0].type, "albums") == 0);
		CHECK(strcmp(shelves[0].items[0].id, "1633175206") == 0);
		CHECK(strcmp(shelves[1].items[0].type, "stations") == 0);
	}
	// New: live charts.
	memset(shelves, 0, sizeof(shelves));
	count = ampapi_new_releases(dev, user, "143462-1,31", shelves, 6, 8, error,
								sizeof(error));
	CHECK(count == 3);
	if (count == 3) {
		CHECK(strcmp(shelves[0].title, "Top Songs") == 0);
		CHECK(strcmp(shelves[0].items[0].title, "Chart Song") == 0);
		CHECK(strcmp(shelves[1].items[0].type, "albums") == 0);
		CHECK(strcmp(shelves[2].items[0].id, "pl.chart") == 0);
	}
	// Radio: recent stations + station shelves from recommendations.
	memset(shelves, 0, sizeof(shelves));
	count = ampapi_radio(dev, user, shelves, 6, 8, error, sizeof(error));
	CHECK(count >= 2);
	if (count >= 2) {
		CHECK(strcmp(shelves[0].title, "amp_recent_stations") == 0);
		CHECK(strcmp(shelves[0].items[0].id, "ra.test") == 0);
	}
	// Station next tracks (Android POST endpoint).
	ampapi_song_t station_song;
	memset(&station_song, 0, sizeof(station_song));
	count = ampapi_station_tracks(dev, user, "ra.test", &station_song, 1, error, sizeof(error));
	CHECK(count == 1);
	if (count == 1) {
		CHECK(strcmp(station_song.play_id, "777") == 0);
	}
	// Library song lookup resolves a library id to its catalog Adam ID.
	CHECK(ampapi_library_kind(dev, user, AMPAPI_SONGS, items, 8, error, sizeof(error)) >= 0);
	if (items[0].id[0]) {
		CHECK(strcmp(items[0].play_id, "555555") == 0);
	}

	shutdown(lfd, SHUT_RDWR);
	close(lfd);
	printf("ampapi: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
