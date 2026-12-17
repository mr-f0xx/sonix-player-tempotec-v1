#ifndef AMPAPI_H
#define AMPAPI_H

#include <stdbool.h>
#include <stddef.h>

// The Apple Music catalog, reached directly (https://amp-api.music.apple.com)
// with the native account tokens minted by ampnative.c. Search, metadata and
// playback dispatch; the audio is fetched and decrypted natively by ampstream.

typedef struct {
	char id[128];	  // resource id: catalog Adam ID or library id (i.xxx)
	char play_id[64]; // catalog Adam ID used for playback (library entries carry playParams.catalogId)
	char album_id[64]; // the album the track sits in, for the album page
	char title[256];
	char artist[256];
	char album[256];
	char artwork[512]; // a JPEG/PNG URL template; {w}x{h} in the middle
	char preview[512]; // a DRM-free preview m4a; the token-free catalog only, empty elsewhere
	int duration_ms;
} ampapi_song_t;

// The four kinds MusicKit's search takes in types= and the library lists
// under /v1/me/library/. One ampapi_song_t carries every kind: for albums
// and playlists the title is the collection's name, the artist field the
// artistName (curatorName for playlists), and the id the drill-down handle
// the collection endpoints below take.
#define AMPAPI_SONGS "songs"
#define AMPAPI_ALBUMS "albums"
#define AMPAPI_ARTISTS "artists"
#define AMPAPI_PLAYLISTS "playlists"

// The drill-downs one level below a list: a collection's tracks, or an
// artist's albums. `library` picks the account's own (/v1/me/library/...)
// over the catalog (/v1/catalog/{storefront}/...).
typedef enum {
	AMPAPI_COLLECTION_ALBUM = 0,
	AMPAPI_COLLECTION_PLAYLIST,
	AMPAPI_COLLECTION_ARTIST,
} ampapi_collection_t;

// The storefront the catalog defaults to when the user has not set one: the
// player's language mapped onto Apple's storefront codes ("Japanese" ->
// "jp", English -> "us", ...).
const char *ampapi_default_storefront(void);

// Searches the catalog for songs. `token` is the developer (JWT) token,
// `music_user_token` the per-account one, both from ampnative_me(). Results go to
// `out` (at most `max`); the count is returned, -1 on transport failure and
// -2 on an API error body. `error` carries the message either way. A NULL or
// empty `storefront` falls back to ampapi_default_storefront().
int ampapi_search_songs(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *term, ampapi_song_t *out, int max,
						char *error, size_t error_size);

// The tracks of one catalog album, same contract as the search: the album
// page's list. Songs come back in the album's own order.
int ampapi_album_tracks(const char *dev_token, const char *music_user_token,
						const char *storefront, const char *album_id, ampapi_song_t *out,
						int max, char *error, size_t error_size);

// The artwork URL at a concrete size, written into out: the template's {w}
// and {h} are replaced. 300x300 reads well at the player's size.
void ampapi_artwork_url(const char *template, int side, char *out, size_t size);

// The catalog base, overridable for the tests, which serve the answers from
// a local socket. NULL or empty keeps the default.
void ampapi_set_api(const char *base);

// Searches the catalog for one kind. Same contract as ampapi_search_songs;
// `kind` is one of the four AMPAPI_ strings above (anything else is
// ampapi_bad_args before any request is made).
int ampapi_search_kind(const char *dev_token, const char *music_user_token,
					   const char *storefront, const char *kind, const char *term,
					   ampapi_song_t *out, int max, char *error, size_t error_size);

// One page of the signed-in account's library: /v1/me/library/{kind}. Needs
// the media-user-token; the storefront plays no part here.
int ampapi_library_kind(const char *dev_token, const char *music_user_token,
						const char *kind, ampapi_song_t *out, int max, char *error,
						size_t error_size);

// The playback dispatch: one POST to the web playback API with the two
// tokens the session mints. The answer carries the master playlist URL the
// player walks and the key server the FairPlay client posts its SPC to.
// `playlist_url` and `key_server` may be NULL.
int ampapi_playback(const char *dev_token, const char *music_user_token,
					const char *adam_id, char *playlist_url, size_t playlist_size,
					char *key_server, size_t key_server_size, char *error,
					size_t error_size);

// The drill-downs: an album's or playlist's tracks, an artist's albums --
// from the catalog when `library` is false (storefront matters), from the
// account's own library when it is true. `id` is the resource's own id as
// the list above carried it; only letters and digits pass, so the path
// stays a path.
int ampapi_collection(const char *dev_token, const char *music_user_token,
					  const char *storefront, bool library, ampapi_collection_t what,
					  const char *id, ampapi_song_t *out, int max, char *error,
					  size_t error_size);

// One card in a Home / New / Radio shelf. A shelf is one horizontal row on
// the Android Apple Music app's Home, New and Radio tabs; every endpoint below
// returns the live shelves Apple serves for the account/storefront right now.
#define AMPAPI_SHELF_ITEMS 8
typedef struct {
	char id[128];
	char play_id[64];
	char type[32]; // albums, playlists, songs, stations, library-albums...
	char title[192];
	char subtitle[192];
	char artwork[384];
	int duration_ms;
} ampapi_card_t;

typedef struct {
	char title[128]; // localized title from Apple, or an amp_* key for a local section
	char kind[48];
	int count;
	ampapi_card_t items[AMPAPI_SHELF_ITEMS];
} ampapi_shelf_t;

// Home: the account's personalized recommendations (/v1/me/recommendations).
int ampapi_home(const char *dev_token, const char *music_user_token,
				ampapi_shelf_t *out, int max_shelves, int max_items, char *error,
				size_t error_size);
// New: the storefront's live charts (top songs/albums/playlists).
int ampapi_new_releases(const char *dev_token, const char *music_user_token,
						const char *storefront, ampapi_shelf_t *out, int max_shelves,
						int max_items, char *error, size_t error_size);
// Radio: recently played stations plus station shelves from the account's
// recommendations.
int ampapi_radio(const char *dev_token, const char *music_user_token,
				 ampapi_shelf_t *out, int max_shelves, int max_items, char *error,
				 size_t error_size);
// The next tracks of a station (Android POST /v1/me/stations/next-tracks/{id}).
int ampapi_station_tracks(const char *dev_token, const char *music_user_token,
						  const char *station_id, ampapi_song_t *out, int max,
						  char *error, size_t error_size);

// The Apple Music lyrics of one catalog song, as the TTML document the
// catalog serves. `*ttml` is malloc'd and owned by the caller; the return is
// 0 on success, -1 on transport failure and -2 on an API error or a song
// without lyrics. `storefront` NULL or empty asks the account's own storefront
// first (the lyrics endpoint answers there), falling back to the player's
// language.
int ampapi_lyrics(const char *dev_token, const char *music_user_token,
				  const char *storefront, const char *song_id, char **ttml,
				  char *error, size_t error_size);

#endif // AMPAPI_H
