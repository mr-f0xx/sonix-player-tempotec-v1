#ifndef LYRICS_H
#define LYRICS_H

#include <stdbool.h>
#include <stdint.h>

// The words of a track, for the player's lyrics view.
//
// Looked for in this order, the first found wins:
//
//   1. "<file name>.lrc" beside the track, then "<title>.lrc";
//   2. the lyrics the file carries (metadata_read_lyrics());
//   3. "<file name>.txt", then "<title>.txt".
//
// The text may be LRC, with [mm:ss.xx] stamps and an [offset:] tag, in which
// case the lines are timed and sorted by time; otherwise every line is kept as
// it is, untimed. A file on the card may be UTF-8 (with or without a BOM),
// UTF-16 with a BOM, or Latin-1.

typedef struct {
	int32_t ms;		  // when the line is sung, -1 when the lyrics are not timed
	const char *text; // may be empty: a pause between verses
} lyrics_line_t;

typedef struct {
	lyrics_line_t *lines;
	int count;
	bool synced;
	char *arena; // the text every line points into
} lyrics_t;

// Reads the lyrics of `path`. `title` is the track's title, for the files
// named after it; NULL or empty to look only by file name. False, with `out`
// empty, when there are none. Reads the card: not on the interface thread.
bool lyrics_load(const char *path, const char *title, lyrics_t *out);

// Parses LRC (timed or plain) text that came from somewhere else -- LRCLIB's
// answer, for a streaming track that has no file to carry an .lrc beside.
// `text` is copied; the caller keeps theirs. False, with `out` empty, when
// nothing parses.
bool lyrics_from_text(const char *text, lyrics_t *out);

// Parses the TTML lyrics document Apple Music serves for a catalog song:
// <p> elements become lines, timed by their begin attribute when present.
// `ttml` is copied; the caller keeps theirs. False, with `out` empty, when
// nothing parses.
bool lyrics_from_ttml(const char *ttml, lyrics_t *out);

void lyrics_free(lyrics_t *lyrics);

// The line being sung at `ms` into the track: the last one whose time has
// come. -1 before the first line, and for untimed lyrics.
int lyrics_line_at(const lyrics_t *lyrics, int64_t ms);

#endif /* LYRICS_H */
