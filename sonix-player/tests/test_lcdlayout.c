/*
 * The bands of the LCD arrangement, on their own.
 *
 * The page is the shell's status bar, a hairline, the sleeve with the three
 * names pitched down its right edge, the two segment clocks, the dot bar, the
 * dotted rule and the foot. Nothing here is LVGL -- lcd_layout_box() takes the
 * cap heights the caller measured and answers with the bands -- so what is
 * checked is the arithmetic: the rhythm the mock drew (equal air between the
 * bands, capped, slack at the foot), the segment deck's proportions, the fit
 * of the clock row, and a panel too small to hold it all still answering with
 * something drawable.
 *
 * The numbers are the V1's: a 240 x 296 page under the shell's 24 px bar, an
 * album line's cap of 11 px and a foot line's cap of 10 px.
 */
#include <stdio.h>
#include <string.h>

#include "src/gui/nowplaying/lcdlayout.h"

static int failures;

#define CHECK(cond)                                                                                                    \
	do {                                                                                                           \
		if (!(cond)) {                                                                                         \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                \
			failures++;                                                                                    \
		}                                                                                                      \
	} while (0)

#define PAGE_W 240
#define PAGE_H 296
#define ALBUM_CAP 11
#define FOOT_CAP 10

static void test_the_bands_hold_the_rhythm(void) {
	lcd_box_t b = lcd_layout_box(PAGE_W, PAGE_H, ALBUM_CAP, FOOT_CAP);

	// One margin holds the sleeve, the clocks, the dots, the rule and NEXT.
	CHECK(b.sleeve_x == LCD_MARGIN);
	CHECK(b.text_x == LCD_MARGIN + LCD_SLEEVE + LCD_GUTTER);
	CHECK(b.next_x == LCD_MARGIN + LCD_NEXT_COL);

	// Every gap between two bands is the same air, and none of it exceeds the
	// mock's 24 px: whatever the panel has left over collects at the foot.
	CHECK(b.clock_y - (b.sleeve_y + b.sleeve_side) == b.sleeve_y - LCD_HAIRLINE_H);
	CHECK(b.dots_y - (b.clock_y + b.clock_h) == b.sleeve_y - LCD_HAIRLINE_H);
	CHECK(b.rule_y - (b.dots_y + LCD_DOT) == b.sleeve_y - LCD_HAIRLINE_H);
	CHECK(b.foot_y - (b.rule_y + 1) == b.sleeve_y - LCD_HAIRLINE_H);
	int gap = b.sleeve_y - LCD_HAIRLINE_H;
	CHECK(gap > 0 && gap <= LCD_GAP);
	CHECK(b.foot_y + FOOT_CAP <= PAGE_H);

	// The first band clears the hairline, and the sleeve is its own square.
	CHECK(b.sleeve_y == 24);
	CHECK(b.sleeve_side == LCD_SLEEVE);

	// The three names are pitched down the sleeve's own box, inset at both
	// ends: the first cap top under its top edge, the last a cap's height
	// over its bottom, the middle one even between.
	CHECK(b.title_y == b.sleeve_y + LCD_NAME_INSET);
	CHECK(b.artist_y - b.title_y == b.album_y - b.artist_y);
	CHECK(b.album_y + ALBUM_CAP <= b.sleeve_y + b.sleeve_side - LCD_NAME_INSET);
}

static void test_the_clock_row_fits_the_margins(void) {
	lcd_box_t b = lcd_layout_box(PAGE_W, PAGE_H, ALBUM_CAP, FOOT_CAP);

	// The band is measured for the longest ordinary pair; the row it makes
	// keeps the air it was asked for between the two clocks.
	int avail = PAGE_W - 2 * LCD_MARGIN;
	int pair = lcd_seg_width(b.clock_h, "1:12") + lcd_seg_width(b.clock_h, "-2:31");
	CHECK(pair <= avail - LCD_CLOCK_GAP_MIN);
	// ...and one step taller would not.
	CHECK(lcd_seg_width(b.clock_h + 1, "1:12") + lcd_seg_width(b.clock_h + 1, "-2:31") > avail - LCD_CLOCK_GAP_MIN);
	CHECK(b.clock_h == lcd_clock_fit(avail, "1:12", "-2:31", LCD_CLOCK_MIN, LCD_CLOCK_MAX, LCD_CLOCK_GAP_MIN));

	// A longer pair is drawn shorter, never squeezed narrower.
	int long_pair = lcd_clock_fit(avail, "10:12:33", "-2:31", LCD_CLOCK_MIN, LCD_CLOCK_MAX, LCD_CLOCK_GAP_MIN);
	CHECK(long_pair < b.clock_h);
	CHECK(long_pair >= LCD_CLOCK_MIN);
}

static void test_the_segments_keep_the_mock_proportions(void) {
	lcd_seg_metrics_t m = lcd_seg_metrics(50);
	CHECK(m.stroke == 5);  // a tenth of the height
	CHECK(m.cell == 25);   // half of it
	CHECK(m.cell_gap == 4);
	CHECK(m.air == 1);
	CHECK(m.colon == m.stroke + 2);
	CHECK(m.minus == 15); // three fifths of a cell

	// A digit is whole cells; the colon and the minus are narrower, and the
	// width of a text is its cells less the one gap between the last pair.
	CHECK(lcd_seg_width(50, "1") == m.cell);
	CHECK(lcd_seg_width(50, ":") == m.colon);
	CHECK(lcd_seg_width(50, "-") == m.minus);
	CHECK(lcd_seg_width(50, "12") == 2 * m.cell + m.cell_gap);
	CHECK(lcd_seg_width(50, "") == 0);
	CHECK(lcd_seg_width(50, NULL) == 0);
}

static void test_the_dot_bar_reaches_both_margins(void) {
	// The first dot starts on the left margin and the last ends on the right
	// one: a fractional pitch, snapped, so the bar is never short of the edge.
	CHECK(lcd_dot_x(PAGE_W, 0) == LCD_MARGIN);
	CHECK(lcd_dot_x(PAGE_W, LCD_DOTS - 1) + LCD_DOT == PAGE_W - LCD_MARGIN);
	// The dots never overtake one another.
	for (int i = 1; i < LCD_DOTS; i++) {
		CHECK(lcd_dot_x(PAGE_W, i) > lcd_dot_x(PAGE_W, i - 1));
	}
}

static void test_a_small_panel_still_answers_drawable(void) {
	lcd_box_t b = lcd_layout_box(120, 100, ALBUM_CAP, FOOT_CAP);

	// Nothing negative, nothing behind the page's first row: the bands keep
	// their order even where they can only overlap.
	CHECK(b.sleeve_x >= 0);
	CHECK(b.sleeve_y >= LCD_HAIRLINE_H);
	CHECK(b.clock_y >= b.sleeve_y);
	CHECK(b.dots_y >= b.clock_y);
	CHECK(b.rule_y >= b.dots_y);
	CHECK(b.foot_y >= b.rule_y);
	CHECK(b.artist_y >= b.title_y);
	CHECK(b.album_y >= b.artist_y);
	CHECK(lcd_clock_fit(1, "1:12", "-2:31", LCD_CLOCK_MIN, LCD_CLOCK_MAX, LCD_CLOCK_GAP_MIN) == LCD_CLOCK_MIN);
}

int main(void) {
	test_the_bands_hold_the_rhythm();
	test_the_clock_row_fits_the_margins();
	test_the_segments_keep_the_mock_proportions();
	test_the_dot_bar_reaches_both_margins();
	test_a_small_panel_still_answers_drawable();
	if (failures) {
		fprintf(stderr, "%d failure(s)\n", failures);
		return 1;
	}
	printf("lcdlayout: ok\n");
	return 0;
}
