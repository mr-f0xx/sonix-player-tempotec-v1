// test_searchplay.c -- what the search page's play and shuffle buttons queue.
//
// The page plays the list on screen: the titles found, the tracks of the albums
// found, or everything the artists found are on. The last one is the point of
// it. A track two artists made together is filed under a credit of its own
// ("Drake feat. Rihanna"), or credits the guest in its title and nowhere else,
// and opening either artist finds only what is theirs alone.
//
// Plain C: the real library.c and SQLite, with only the file-type probes
// library.c does not need here stubbed out (as in test_explicit.c).

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/db/sqlite3.h"
#include "src/system/decode/apedec.h"
#include "src/system/decode/mp4.h"
#include "src/system/library/cue.h"
#include "src/system/library/library.h"
#include "src/system/playback/playlist.h"

static int failures;

#define CHECK(cond)                                                                             \
	do {                                                                                        \
		if (!(cond)) {                                                                          \
			failures++;                                                                     \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
		}                                                                                       \
	} while (0)

bool cue_parse(const char *cue_path, cue_sheet_t *out) {
	(void)cue_path;
	(void)out;
	return false;
}

bool cue_is_sheet(const char *path) {
	(void)path;
	return false;
}

bool cue_wav_has_markers(const char *path) {
	(void)path;
	return false;
}

void cue_virtual_path(const char *cue_path, int track_number, char *out, size_t size) {
	(void)cue_path;
	(void)track_number;
	if (size > 0) {
		out[0] = '\0';
	}
}

mp4_codec_t mp4_audio_codec(const mp4_file_t *m) {
	(void)m;
	return MP4_CODEC_NONE;
}

const unsigned char *mp4_audio_config(const mp4_file_t *m, int *len) {
	(void)m;
	if (len) {
		*len = 0;
	}
	return NULL;
}

int mp4_audio_sample_rate(const mp4_file_t *m) {
	(void)m;
	return 0;
}

bool mp4_file_has_video(const char *path) {
	(void)path;
	return false;
}

bool apedec_probe(const char *filepath, int *rate, int *bits) {
	(void)filepath;
	if (rate) {
		*rate = 0;
	}
	if (bits) {
		*bits = 0;
	}
	return false;
}

bool playlist_is_junk_name(const char *name) {
	(void)name;
	return false;
}

/* ---- the card ------------------------------------------------------------ */

// The rows a scan would have written. `split` writes them the way it does with
// "Split artists" on: the credit "Drake feat. Rihanna" is then two names, and
// the track is linked to both.
static void write_rows(const char *db_path, bool split) {
	sqlite3 *db = NULL;
	CHECK(sqlite3_open(db_path, &db) == SQLITE_OK);
	if (!db) {
		return;
	}
	const char *tracks =
		"INSERT INTO MEDIA_TABLE(id,cue_id,path,name,album,album_key,artist,album_artist,disc,dis_id) VALUES"
		// Drake's own record, with a guest on its second track, and its files
		// out of order: the queue has to follow the track numbers.
		"(1,0,'/c/care/3','Headlines','Take Care','k-drake','Drake','Drake',1,3),"
		"(2,0,'/c/care/2','Take Care','Take Care','k-drake','Drake feat. Rihanna','Drake',1,2),"
		"(3,0,'/c/care/1','Over My Dead Body','Take Care','k-drake','Drake','Drake',1,1),"
		// Him as the guest, once in the artist tag and three times in the title.
		"(4,0,'/c/views/1','Life Is Good','High Off Life','k-future','Future & Drake','Future',1,1),"
		"(5,0,'/c/loud/3','What''s My Name? (feat. Drake)','Loud','k-riri','Rihanna','Rihanna',1,3),"
		"(6,0,'/c/anti/4','Work ft. Drake [Radio Edit]','Anti','k-riri','Rihanna','Rihanna',1,4),"
		// Hers alone.
		"(7,0,'/c/loud/1','S&M','Loud','k-riri','Rihanna','Rihanna',1,1),"
		// A title with his name in it that he has nothing to do with.
		"(8,0,'/c/folk/1','Drake Passage','Sea Songs','k-folk','Shanty Crew','Shanty Crew',1,1),"
		// Two records of one name.
		"(9,0,'/c/queen/1','Bohemian Rhapsody','Greatest Hits','k-queen','Queen','Queen',1,1),"
		"(10,0,'/c/queen/2','Another One Bites the Dust','Greatest Hits','k-queen','Queen','Queen',1,2),"
		"(11,0,'/c/abba/1','SOS','Greatest Hits','k-abba','ABBA','ABBA',1,1),"
		"(12,0,'/c/abba/2','Dancing Queen','Greatest Hits','k-abba','ABBA','ABBA',1,2),"
		"(13,0,'/c/beatles/1','Come Together','Abbey Road','k-beatles','The Beatles','The Beatles',1,1),"
		"(14,0,'/c/bjork/1','Jóga','Homogenic','k-bjork','Björk','Björk',1,1),"
		"(15,0,'/c/odd/1','100% Pure','Odd','k-odd','50% Off','50% Off',1,1);"
		"INSERT INTO ALBUM_GROUP_TABLE(album,album_key) SELECT DISTINCT album, album_key FROM MEDIA_TABLE;";
	CHECK(sqlite3_exec(db, tracks, NULL, NULL, NULL) == SQLITE_OK);

	const char *whole = "INSERT INTO ARTIST_TABLE(artist) SELECT DISTINCT artist FROM MEDIA_TABLE;";
	const char *parted =
		"INSERT INTO ARTIST_TABLE(artist) SELECT DISTINCT artist FROM MEDIA_TABLE"
		" WHERE artist NOT IN ('Drake feat. Rihanna','Future & Drake');"
		"INSERT INTO ARTIST_TABLE(artist) VALUES('Future');"
		"INSERT INTO ARTIST_LINK(path,artist) VALUES('/c/care/2','Drake'),('/c/care/2','Rihanna'),"
		"('/c/views/1','Future'),('/c/views/1','Drake');";
	CHECK(sqlite3_exec(db, split ? parted : whole, NULL, NULL, NULL) == SQLITE_OK);
	sqlite3_close(db);
}

/* ---- what a list plays --------------------------------------------------- */

typedef struct {
	char text[512];
} listing_t;

static bool listing_cb(const char *name, const char *path, const char *artist, void *user) {
	(void)name;
	(void)artist;
	listing_t *l = user;
	size_t used = strlen(l->text);
	// "/c/care/1" reads as "care/1".
	snprintf(l->text + used, sizeof(l->text) - used, "%s%s", used ? " " : "", path ? path + strlen("/c/") : "?");
	return true;
}

// The queue one list of a search comes to, written out in playing order.
static const char *queue_of(library_filter_t filter, library_order_t order, const char *query) {
	static listing_t l;
	l.text[0] = '\0';
	library_index_t *ix = library_index_open(LIBRARY_LIST_TRACKS, filter, query, order, false);
	if (!ix) {
		return "(none)";
	}
	library_index_window(ix, 0, library_index_count(ix), listing_cb, &l);
	library_index_close(ix);
	return l.text;
}

#define CHECK_QUEUE(filter, order, query, expected)                                             \
	do {                                                                                        \
		const char *got_ = queue_of(filter, order, query);                                      \
		if (strcmp(got_, expected) != 0) {                                                      \
			failures++;                                                                     \
			fprintf(stderr, "FAIL %s:%d: \"%s\" queues [%s], not [%s]\n", __FILE__, __LINE__, query, got_, expected); \
		}                                                                                       \
	} while (0)

#define ARTISTS(query, expected) \
	CHECK_QUEUE(LIBRARY_FILTER_SEARCH_ARTISTS, LIBRARY_ORDER_ALBUM, query, expected)
#define ALBUMS(query, expected) CHECK_QUEUE(LIBRARY_FILTER_SEARCH_ALBUMS, LIBRARY_ORDER_ALBUM, query, expected)
#define TITLES(query, expected) CHECK_QUEUE(LIBRARY_FILTER_SEARCH, LIBRARY_ORDER_DEFAULT, query, expected)

// Everything Drake is on, each record in its running order: his own, the guest
// on it, the track he shares with Future, and Rihanna's two that only name him
// in the title. "Drake Passage" is not his, and neither is the rest of "Loud".
#define DRAKE "anti/4 views/1 loud/3 care/1 care/2 care/3"

static void test_artists(bool split) {
	ARTISTS("Drake", DRAKE);
	ARTISTS("drake", DRAKE);
	ARTISTS("rak", DRAKE); // a piece of the name, as the search matches it

	// Her side of the same tracks: her records, and the one she guests on.
	ARTISTS("rihanna", "anti/4 loud/1 loud/3 care/2");
	ARTISTS("future", "views/1");

	// Folded like the search: a keyboard this size gets no accents typed on it.
	ARTISTS("bjork", "bjork/1");
	ARTISTS("BJÖRK", "bjork/1");

	// An artist and not the titles with the name in them: no "Dancing Queen".
	ARTISTS("queen", "queen/1 queen/2");

	// What follows the guests in a title is not one of them.
	ARTISTS("radio", "");
	ARTISTS("nobody", "");
	// LIKE's wildcards are letters like any other.
	ARTISTS("%", "odd/1");
	ARTISTS("_", "");

	// A whole credit typed out. Split, no artist goes by it and nothing is
	// listed, so nothing is played either.
	ARTISTS("future & d", split ? "" : "views/1");
}

static void test_albums(void) {
	ALBUMS("take care", "care/1 care/2 care/3");
	ALBUMS("drake", "");

	// Two records of one name: one after the other and not track by track, and
	// the one the album list shows first is the one that starts.
	ALBUMS("greatest hits", "queen/1 queen/2 abba/1 abba/2");
	listing_t listed = {""};
	library_index_t *ix =
		library_index_open(LIBRARY_LIST_ALBUMS, LIBRARY_FILTER_SEARCH, "greatest hits", LIBRARY_ORDER_DEFAULT, false);
	CHECK(library_index_count(ix) == 2);
	library_index_window(ix, 0, 2, listing_cb, &listed); // an album row comes with its first track
	library_index_close(ix);
	CHECK(strcmp(listed.text, "queen/1 abba/1") == 0);
}

// The titles stay what the page always listed, and what tapping one queues.
static void test_titles(void) {
	TITLES("drake", "folk/1 loud/3 anti/4");
	TITLES("queen", "abba/2");
	TITLES("rihanna", "");
}

static void test_artist_names(void) {
	CHECK(library_is_artist("Drake"));
	CHECK(library_is_artist("drake"));
	CHECK(library_is_artist("bjork"));
	CHECK(library_is_artist("beatles")); // filed under B, so found without its article
	CHECK(library_is_artist("the beatles"));
	CHECK(!library_is_artist("drak"));
	CHECK(!library_is_artist("Drake Passage"));
	CHECK(!library_is_artist("Take Care"));
	CHECK(!library_is_artist(""));
	CHECK(!library_is_artist(NULL));
}

// The queue is written to the card as the question it answers, and asked again
// after a reboot.
static void test_saved_queue(const char *db_path) {
	library_index_t *ix =
		library_index_open(LIBRARY_LIST_TRACKS, LIBRARY_FILTER_SEARCH_ARTISTS, "Drake", LIBRARY_ORDER_ALBUM, false);
	library_index_spec_t spec;
	library_index_describe(ix, &spec);
	CHECK(spec.valid);
	CHECK(strcmp(spec.value, "Drake") == 0); // the query, not the pattern it becomes
	library_queue_save_query(&spec, 2, NULL, NULL, 0);
	library_index_close(ix);
	library_close();

	CHECK(library_open(db_path));
	library_index_spec_t back;
	int position = -1;
	CHECK(library_queue_load_query(&back, &position));
	CHECK(position == 2);
	CHECK(back.kind == LIBRARY_LIST_TRACKS && back.filter == LIBRARY_FILTER_SEARCH_ARTISTS);
	CHECK_QUEUE(back.filter, back.order, back.value, DRAKE);

	// And the track it was on is found again by its path.
	ix = library_index_open(back.kind, back.filter, back.value, back.order, back.desc);
	CHECK(library_index_find_path(ix, "/c/loud/3") == 2);
	CHECK(library_index_find_path(ix, "/c/folk/1") == -1);
	library_index_close(ix);

	// Cards already hold these numbers, from before the two were added.
	CHECK(LIBRARY_FILTER_SEARCH == 5 && LIBRARY_FILTER_YEAR == 6);
}

static bool never_cb(const char *name, const char *path, const char *artist, void *user) {
	(void)name;
	(void)path;
	(void)artist;
	(void)user;
	failures++;
	fprintf(stderr, "FAIL: a search was streamed\n");
	return false;
}

static void run(const char *dir, bool split) {
	char db_path[600];
	snprintf(db_path, sizeof(db_path), "%s/%s.db", dir, split ? "split" : "whole");
	CHECK(library_open(db_path)); // creates the schema
	library_close();
	write_rows(db_path, split);
	CHECK(library_open(db_path));

	test_artists(split);
	test_albums();
	test_titles();
	test_artist_names();
	test_saved_queue(db_path);

	// Read through a handle only, like the search itself: streamed, the value
	// would be taken for a name and the list for the whole library.
	CHECK(library_for_each(LIBRARY_LIST_TRACKS, LIBRARY_FILTER_SEARCH_ARTISTS, "Drake", never_cb, NULL) == 0);
	CHECK(library_for_each(LIBRARY_LIST_TRACKS, LIBRARY_FILTER_SEARCH_ALBUMS, "Loud", never_cb, NULL) == 0);
	library_close();

	// No card: nothing found, and nothing to fall over.
	CHECK(library_index_open(LIBRARY_LIST_TRACKS, LIBRARY_FILTER_SEARCH_ARTISTS, "Drake", LIBRARY_ORDER_ALBUM, false) ==
		  NULL);
	CHECK(!library_is_artist("Drake"));
}

int main(void) {
	char dir[] = "/tmp/sonix-searchplay-test-XXXXXX";
	CHECK(mkdtemp(dir) != NULL);
	char config_path[512];
	snprintf(config_path, sizeof(config_path), "%s/device_config.ini", dir);
	config_init(config_path);

	run(dir, false);
	run(dir, true);

	char cmd[600];
	snprintf(cmd, sizeof(cmd), "rm -rf '%s'", dir);
	CHECK(system(cmd) == 0);

	if (failures) {
		fprintf(stderr, "%d check(s) failed\n", failures);
		return 1;
	}
	puts("searchplay: a search plays what it lists, guests included, and is still there after a reboot");
	return 0;
}
