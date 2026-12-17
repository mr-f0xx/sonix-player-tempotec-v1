// Apple Music's TTML lyrics into the player's lyrics_t: timed paragraphs,
// word spans folded into their line, entities decoded, and untimed documents
// kept as plain lines.
#include "src/system/library/lyrics.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond)                                                                 \
	do {                                                                            \
		if (!(cond)) {                                                              \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                  \
			failures++;                                                             \
		}                                                                           \
	} while (0)

int main(void) {
	static const char timed[] =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
		"<tt xmlns=\"http://www.w3.org/ns/ttml\" xmlns:ttm=\"http://www.w3.org/ns/ttml#metadata\" "
		"xmlns:itunes=\"http://music.apple.com/lyrics\">"
		"<body><div>"
		"<p begin=\"00:12.500\" end=\"00:15.000\"><span begin=\"00:12.500\">Hello</span> "
		"<span begin=\"00:13.000\">world &amp; friends</span></p>"
		"<p begin=\"15.25s\">Second&#32;line</p>"
		"<p begin=\"1:02:03.456\">Third</p>"
		"</div></body></tt>";
	lyrics_t l;
	CHECK(lyrics_from_ttml(timed, &l));
	CHECK(l.synced);
	CHECK(l.count == 3);
	if (l.count == 3) {
		CHECK(l.lines[0].ms == 12500);
		CHECK(strcmp(l.lines[0].text, "Hello world & friends") == 0);
		CHECK(l.lines[1].ms == 15250);
		CHECK(strcmp(l.lines[1].text, "Second line") == 0);
		CHECK(l.lines[2].ms == 3723456);
		CHECK(strcmp(l.lines[2].text, "Third") == 0);
	}
	CHECK(lyrics_line_at(&l, 12499) == -1);
	CHECK(lyrics_line_at(&l, 12500) == 0);
	CHECK(lyrics_line_at(&l, 15250) == 1);
	lyrics_free(&l);

	static const char offset_doc[] =
		"<tt><head><metadata><iTunesMetadata><audio lyricOffset=\"1.167\" role=\"spatial\"/>"
		"</iTunesMetadata></metadata></head><body><div>"
		"<p begin=\"10.000\">Shifted</p>"
		"</div></body></tt>";
	CHECK(lyrics_from_ttml(offset_doc, &l));
	CHECK(l.synced);
	CHECK(l.count == 1);
	if (l.count == 1) {
		CHECK(l.lines[0].ms == 11167);
		CHECK(strcmp(l.lines[0].text, "Shifted") == 0);
	}
	lyrics_free(&l);

	static const char untimed[] =
		"<tt><body><div>"
		"<p>First line</p>"
		"<p>Second &lt;line&gt;</p>"
		"</div></body></tt>";
	CHECK(lyrics_from_ttml(untimed, &l));
	CHECK(!l.synced);
	CHECK(l.count == 2);
	if (l.count == 2) {
		CHECK(strcmp(l.lines[0].text, "First line") == 0);
		CHECK(strcmp(l.lines[1].text, "Second <line>") == 0);
	}
	lyrics_free(&l);

	CHECK(!lyrics_from_ttml("", &l));
	CHECK(l.count == 0);
	CHECK(!lyrics_from_ttml("<tt><body></body></tt>", &l));
	CHECK(l.count == 0);

	printf("lyrics ttml: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
	return failures ? 1 : 0;
}
