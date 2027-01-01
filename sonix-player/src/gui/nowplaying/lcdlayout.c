#include "lcdlayout.h"

#include <stddef.h>

// The rows, top to bottom, and the sleeve between the names.
//
// Everything that can go negative is held at something drawable rather than
// left to fall through: a panel smaller than the bands it is asked for is a
// mistake in the board profile, not a reason to hand a widget a negative
// size.
static int clamp_low(int v, int low) { return v < low ? low : v; }

lcd_box_t lcd_layout_box(int screen_w, int screen_h, int album_cap_h, int foot_cap_h) {
	lcd_box_t b;
	b.sleeve_x = LCD_MARGIN;
	b.sleeve_side = LCD_SLEEVE;
	b.text_x = LCD_TEXT_X;
	b.next_x = LCD_MARGIN + LCD_NEXT_COL;

	// The clock band is measured once, for the longest ordinary pair: two
	// four-character clocks at the margins with their air between. A pair of
	// hours-and-minutes clocks draws shorter inside the band at run time
	// (lcd_clock_fit with its own texts); the band itself never moves.
	b.clock_h = lcd_clock_fit(clamp_low(screen_w - 2 * LCD_MARGIN, 1), "1:12", "-2:31", LCD_CLOCK_MIN,
				  LCD_CLOCK_MAX, LCD_CLOCK_GAP_MIN);

	// Five bands -- the sleeve, the clocks, the dot bar, the rule and the
	// foot's line -- with one gap above, between and below them: the mock's
	// rhythm, capped at LCD_GAP so whatever the panel has left over collects
	// at the foot instead of stretching the page apart.
	const int heights[5] = {b.sleeve_side, b.clock_h, LCD_DOT, LCD_HAIRLINE_H, clamp_low(foot_cap_h, 0)};
	int content = 0;
	for (int i = 0; i < 5; i++) {
		content += heights[i];
	}
	int top = LCD_HAIRLINE_H; // the hairline under the shell's bar is the first row
	int gap = (screen_h - top - content) / 6;
	if (gap > LCD_GAP) {
		gap = LCD_GAP;
	}
	if (gap < 0) {
		gap = 0;
	}
	int y = top + gap;
	b.sleeve_y = y;
	y += heights[0] + gap;
	b.clock_y = y;
	y += heights[1] + gap;
	b.dots_y = y;
	y += heights[2] + gap;
	b.rule_y = y;
	y += heights[3] + gap;
	b.foot_y = y;

	// The three names are pitched down the sleeve's own height: the first cap
	// top under its top edge, the last a cap's height over its bottom, the
	// middle one even between.
	b.title_y = b.sleeve_y + LCD_NAME_INSET;
	int pitch = (b.sleeve_side - 2 * LCD_NAME_INSET - clamp_low(album_cap_h, 0)) / 2;
	if (pitch < 1) {
		pitch = 1;
	}
	b.artist_y = b.title_y + pitch;
	b.album_y = b.artist_y + pitch;
	return b;
}

lcd_seg_metrics_t lcd_seg_metrics(int h) {
	lcd_seg_metrics_t m;
	if (h < 1) {
		h = 1;
	}
	// The mock's proportions, in whole pixels: a tenth of the height in
	// stroke, half of it in a cell, air a fiftieth, and a colon one stroke
	// wider than that.
	m.stroke = clamp_low((h + 5) / 10, 2);
	m.cell = clamp_low((h + 1) / 2, 2);
	m.cell_gap = clamp_low((8 * h + 50) / 100, 2);
	m.air = clamp_low((h + 25) / 50, 1);
	m.colon = m.stroke + 2;
	m.minus = (6 * m.cell + 5) / 10;
	return m;
}

int lcd_seg_width(int h, const char *text) {
	if (!text) {
		return 0;
	}
	lcd_seg_metrics_t m = lcd_seg_metrics(h);
	int total = 0;
	for (const char *c = text; *c; c++) {
		if (*c == ':') {
			total += m.colon + m.cell_gap;
		} else if (*c == '-') {
			total += m.minus + m.cell_gap;
		} else {
			total += m.cell + m.cell_gap;
		}
	}
	return total > 0 ? total - m.cell_gap : 0;
}

int lcd_clock_fit(int avail, const char *left, const char *right, int min_h, int max_h, int gap_min) {
	if (min_h < 1) {
		min_h = 1;
	}
	if (max_h < min_h) {
		max_h = min_h;
	}
	if (gap_min < 0) {
		gap_min = 0;
	}
	for (int h = max_h; h >= min_h; h--) {
		if (lcd_seg_width(h, left) + lcd_seg_width(h, right) <= avail - gap_min) {
			return h;
		}
	}
	return min_h;
}

int lcd_dot_x(int screen_w, int i) {
	int span = screen_w - 2 * LCD_MARGIN - LCD_DOT;
	if (span < 0) {
		span = 0;
	}
	// A fractional pitch, snapped: an even pitch left the bar short of the
	// right margin by more than a dot, which read as the bar not reaching.
	int x = LCD_MARGIN + (2 * i * span + LCD_DOTS - 1) / (2 * (LCD_DOTS - 1));
	return clamp_low(x, LCD_MARGIN);
}
