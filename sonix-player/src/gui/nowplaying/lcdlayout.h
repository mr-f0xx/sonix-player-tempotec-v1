#ifndef LCDLAYOUT_H
#define LCDLAYOUT_H

#include <stdbool.h>

// The geometry of the LCD arrangement, on its own.
//
// The mono/LCD concept re-composed for the V1's 240x320 portrait panel: the
// shell's status bar, the sleeve at the left margin with the track's three
// names pitched down its right edge, two 7-segment clocks drawn flush to the
// two margins, a bar of progress dots, a dotted rule, and a foot carrying the
// next track and the format line. Nothing in here knows about LVGL, fonts or
// widgets -- the caller passes in the cap heights it has measured, which is
// what lets the arrangement be worked out before anything has been laid out
// (the artwork is asked for at the size this gives, see reload_cover) and
// what lets the arithmetic be tested without a display.
//
// Everything sits on one set of margins and one rhythm; the approved grid is
// docs/previews/now-playing-portrait-grid.png.

// Left margin: the sleeve, both clocks, the dot bar, the rule and NEXT.
#define LCD_MARGIN 8
// The sleeve's side. The names do not give way to it, and it does not give
// way to them: the sleeve is 88 px and the three names are pitched down its
// own height beside it.
#define LCD_SLEEVE 88
// Sleeve -> names.
#define LCD_GUTTER 10
// Where the three names begin: one gutter right of the sleeve.
#define LCD_TEXT_X (LCD_MARGIN + LCD_SLEEVE + LCD_GUTTER)

// The three names are inset into the sleeve's own box at both ends: the first
// cap top LCD_NAME_INSET under the sleeve's top edge and the last one
// LCD_NAME_INSET above its bottom, the middle pitched evenly between.
#define LCD_NAME_INSET 4

// The bar of progress dots, flush between the margins.
#define LCD_DOTS 24
#define LCD_DOT 7

// The clock row: solved down from this, and never below the floor.
#define LCD_CLOCK_MAX 52
#define LCD_CLOCK_MIN 24
// The air the two clocks keep between them when the row is measured.
#define LCD_CLOCK_GAP_MIN 12

// The air between the page's bands, and the most any gap may take: the mock's
// rhythm is 24 px between every band, with whatever the panel has left over
// collecting at the foot.
#define LCD_GAP 24

// The hairline under the shell's status bar, the page's first row.
#define LCD_HAIRLINE_H 1

// NEXT stands in a fixed column, so every next-track name starts on the same
// x however long it is.
#define LCD_NEXT_COL 46

typedef struct {
	int sleeve_x, sleeve_y, sleeve_side;
	int text_x;   // the three names' left edge
	int title_y;  // cap tops, as the caller's own cap measure sees them
	int artist_y;
	int album_y;
	int clock_y;  // the band the two clocks are centred in
	int clock_h;  // the band's height -- a clock may draw shorter inside it
	int dots_y;   // the dot bar's top
	int rule_y;   // the dotted rule
	int foot_y;   // the cap top of the foot's line
	int next_x;   // where the next-track name begins, after NEXT's column
} lcd_box_t;

// The whole page, in the player's own coordinates. `album_cap_h` and
// `foot_cap_h` are the cap heights of the faces the caller will draw the
// album line and the foot in -- the names are pitched from the first and the
// foot's row is measured from the second.
lcd_box_t lcd_layout_box(int screen_w, int screen_h, int album_cap_h, int foot_cap_h);

// The seven-segment deck. One height of clock draws every digit from the same
// seven cells: the stroke `stroke`, a cell `cell` wide, `cell_gap` between
// cells, `air` between a cell's segments, a colon `colon` wide and a minus
// `minus` wide.
typedef struct {
	int stroke, cell, cell_gap, air, colon, minus;
} lcd_seg_metrics_t;

lcd_seg_metrics_t lcd_seg_metrics(int h);

// How wide `text` draws at clock height `h`: whole cells for the digits, the
// colon and the minus narrower. Only digits, ':' and '-' are expected; the
// clocks are drawn segments, not type, and anything else draws as a cell.
int lcd_seg_width(int h, const char *text);

// The tallest clock in [min_h, max_h] whose two texts keep `gap_min` px
// between them across `avail`: the row is never squeezed narrower by a longer
// pair, it is drawn shorter.
int lcd_clock_fit(int avail, const char *left, const char *right, int min_h, int max_h, int gap_min);

// The x of dot `i` of the bar, on a panel `screen_w` wide: the dots spread
// flush between the margins on a fractional pitch, snapped, so the first
// starts on the left margin and the last ends on the right one.
int lcd_dot_x(int screen_w, int i);

#endif /* LCDLAYOUT_H */
