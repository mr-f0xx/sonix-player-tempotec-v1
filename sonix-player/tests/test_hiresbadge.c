#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include "src/gui/nowplaying/hiresbadge.h"

int main(void) {
	assert(!hiresbadge_qualifies(false, false, 24, 192000, false));
	assert(!hiresbadge_qualifies(true, true, 24, 192000, false));
	assert(!hiresbadge_qualifies(true, false, 16, 44100, false));
	assert(!hiresbadge_qualifies(true, false, 16, 48000, false));
	assert(!hiresbadge_qualifies(true, false, 24, 0, false));
	assert(!hiresbadge_qualifies(true, false, 0, 96000, false));
	assert(hiresbadge_qualifies(true, false, 24, 44100, false));
	assert(hiresbadge_qualifies(true, false, 16, 96000, false));
	assert(hiresbadge_qualifies(true, false, 0, 0, true));
	assert(hiresbadge_style_from_int(HIRESBADGE_TWO_LINE) == HIRESBADGE_TWO_LINE);
	assert(hiresbadge_style_from_int(HIRESBADGE_ONE_LINE) == HIRESBADGE_ONE_LINE);
	assert(hiresbadge_style_from_int(HIRESBADGE_INITIALS) == HIRESBADGE_INITIALS);
	assert(hiresbadge_style_from_int(HIRESBADGE_LOGO) == HIRESBADGE_LOGO);
	assert(hiresbadge_style_from_int(-1) == HIRESBADGE_TWO_LINE);
	assert(hiresbadge_style_from_int(HIRESBADGE_STYLE_COUNT) == HIRESBADGE_TWO_LINE);
	assert(hiresbadge_style_from_int(INT_MIN) == HIRESBADGE_TWO_LINE);
	assert(hiresbadge_style_from_int(INT_MAX) == HIRESBADGE_TWO_LINE);
	assert(strcmp(hiresbadge_text(HIRESBADGE_TWO_LINE), "HI-\nRES") == 0);
	assert(strcmp(hiresbadge_text(HIRESBADGE_ONE_LINE), "HI-RES") == 0);
	assert(strcmp(hiresbadge_text(HIRESBADGE_INITIALS), "HR") == 0);
	assert(hiresbadge_text(HIRESBADGE_LOGO) == NULL);
	// The lossless tier says LOSSLESS in every text design, including over
	// the logo's, which carries the Hi-Res Audio mark and cannot say it.
	assert(strcmp(hiresbadge_tier_text(HIRESBADGE_TWO_LINE, HIRESBADGE_TIER_LOSSLESS), "LOSS-\nLESS") == 0);
	assert(strcmp(hiresbadge_tier_text(HIRESBADGE_ONE_LINE, HIRESBADGE_TIER_LOSSLESS), "LOSSLESS") == 0);
	assert(strcmp(hiresbadge_tier_text(HIRESBADGE_INITIALS, HIRESBADGE_TIER_LOSSLESS), "LL") == 0);
	assert(strcmp(hiresbadge_tier_text(HIRESBADGE_LOGO, HIRESBADGE_TIER_LOSSLESS), "LOSSLESS") == 0);
	assert(hiresbadge_tier_text(HIRESBADGE_LOGO, HIRESBADGE_TIER_HIRES) == NULL);
	assert(hiresbadge_tier_text(HIRESBADGE_ONE_LINE, HIRESBADGE_TIER_HIRES) != NULL);
	// The lossless rung: any named lossless stream, never a lossy one and
	// never one whose format is still unknown.
	assert(!hiresbadge_lossless(false, false, 16, 44100));
	assert(!hiresbadge_lossless(true, true, 16, 44100));
	assert(!hiresbadge_lossless(true, false, 0, 44100));
	assert(!hiresbadge_lossless(true, false, 16, 0));
	assert(hiresbadge_lossless(true, false, 16, 44100));
	assert(hiresbadge_lossless(true, false, 24, 48000));
	assert(!hiresbadge_back_right(true, false, true, false, false));
	assert(hiresbadge_back_right(true, true, true, false, false));
	assert(!hiresbadge_back_right(false, true, true, false, false));
	assert(!hiresbadge_back_right(true, true, false, false, true));
	assert(!hiresbadge_back_right(true, true, false, true, false));
	assert(hiresbadge_back_right(true, true, false, true, true));
	assert(!hiresbadge_back_right(true, false, false, true, true));
	puts("hi-res badge quality and design checks passed");
	return 0;
}
