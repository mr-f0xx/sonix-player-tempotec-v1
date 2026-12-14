#include "theme.h"

// For lv_image_t's src/w/h/scale fields: the widget struct is private to LVGL,
// and src/ includes private headers like this one elsewhere (see iconset.c).
#include "lvgl/src/widgets/image/lv_image_private.h"

#include "src/gui/shell/glassbg.h"
#include "src/gui/shell/glasswallpaper.h"
#include "src/system/core/config.h"
#include "src/system/device/bootlogo.h"
#include "src/system/device/bootpic.h"

#include <stdio.h>
#include <ctype.h>
#include <dirent.h>
#include <sys/stat.h>
#include <stdlib.h>
#include <string.h>

lv_style_t theme_style_screen;
lv_style_t theme_style_panel;
lv_style_t theme_style_card;
lv_style_t theme_style_card_pressed;
lv_style_t theme_style_text;
lv_style_t theme_style_text_dim;
lv_style_t theme_style_icon;
lv_style_t theme_style_switch;		   // switch track, off state
lv_style_t theme_style_switch_checked; // switch indicator, on state
lv_style_t theme_style_switch_knob_checked; // switch knob, on state
lv_style_t theme_style_switch_knob;		   // switch knob, every state (glass droplet)
lv_style_t theme_style_switch_track_checked; // switch track, on state (OLED's ring)
lv_style_t theme_style_switch_disabled;      // switch, disabled (OLED only)
lv_style_t theme_style_accent_bg;	   // anything that must follow the accent
lv_style_t theme_style_slider_track;   // a slider's unfilled part

// The scrollbar, every page: Liquid Glass draws it fully transparent so no
// pale strip runs down the edge of the clear pages. The style is shared and
// attached to every object the theme touches (see theme_install_scrollbar),
// so a palette change repaints every scrollbar at once -- and removing the
// property for the flat themes lets the stock scrollbar show through again.
static lv_style_t theme_style_scrollbar;

static void theme_scrollbar_apply_cb(lv_theme_t *th, lv_obj_t *obj) {
	(void)th;
	// Both selectors: the stock theme opacifies the scrollbar again while the
	// page is actively scrolling (LV_STATE_SCROLLED), and a state-specific
	// style outranks a plain one regardless of the order they were added in.
	lv_obj_add_style(obj, &theme_style_scrollbar, LV_PART_SCROLLBAR);
	lv_obj_add_style(obj, &theme_style_scrollbar, LV_PART_SCROLLBAR | LV_STATE_SCROLLED);
}

// Wrap the display's stock theme in one of our own so every object built on
// this display carries the shared scrollbar style. The stock theme stays the
// parent, so LVGL applies all of its styles first and our callback only adds
// the scrollbar part on top; public API only, no private LVGL headers.
static void theme_install_scrollbar(void) {
	lv_display_t *disp = lv_display_get_default();
	if (!disp) {
		return;
	}
	lv_theme_t *stock = lv_display_get_theme(disp);
	if (!stock) {
		return;
	}
	lv_theme_t *wrap = lv_theme_create();
	if (!wrap) {
		return;
	}
	lv_theme_copy(wrap, stock); // fonts, colours, flags the widgets read
	lv_theme_set_parent(wrap, stock);
	lv_theme_set_apply_cb(wrap, theme_scrollbar_apply_cb);
	lv_display_set_theme(disp, wrap);
}

// GNOME Adwaita (libadwaita) colours, dark variant: window #242424, cards
// #303030 (white at 8%% over the window), accent blue #3584e4. Secondary text
// is white at 55%%, flattened against the card colour.
static theme_palette_t palette_dark = {
	.screen_bg = LV_COLOR_MAKE(36, 36, 36),
	.surface = LV_COLOR_MAKE(48, 48, 48),
	.surface_pressed = LV_COLOR_MAKE(64, 64, 64),
	.panel = LV_COLOR_MAKE(30, 30, 30),
	.cover_bg = LV_COLOR_MAKE(30, 30, 30),
	.text_primary = LV_COLOR_MAKE(255, 255, 255),
	.text_secondary = LV_COLOR_MAKE(160, 160, 160),
	.accent = LV_COLOR_MAKE(53, 132, 228),
	.dark = true,
};

// Adwaita light: window #fafafa, cards white, pressed = black at 8%%, text
// black at 80%%. The accent is the same #3584e4 in both variants.
static theme_palette_t palette_light = {
	// The window is pushed further from white than stock Adwaita's #fafafa:
	// on this panel white cards on a #fafafa window are indistinguishable, so
	// the window is a light grey and the pressed state a step deeper.
	.screen_bg = LV_COLOR_MAKE(236, 237, 240),
	.surface = LV_COLOR_MAKE(255, 255, 255),
	.surface_pressed = LV_COLOR_MAKE(221, 223, 228),
	.panel = LV_COLOR_MAKE(255, 255, 255),
	.cover_bg = LV_COLOR_MAKE(224, 226, 230),
	.text_primary = LV_COLOR_MAKE(50, 50, 50),
	.text_secondary = LV_COLOR_MAKE(115, 115, 115),
	.accent = LV_COLOR_MAKE(53, 132, 228),
	.dark = false,
};

// Tokyo Night, matching the approved V1 mockup. There are no extra font or
// bitmap packs: the menu glyphs reuse the existing generated icons.
static theme_palette_t palette_tokyo = {
	.screen_bg = LV_COLOR_MAKE(26, 27, 38),       // #1a1b26
	.surface = LV_COLOR_MAKE(36, 40, 59),         // #24283b
	.surface_pressed = LV_COLOR_MAKE(45, 53, 84), // #2d3554
	.panel = LV_COLOR_MAKE(22, 22, 30),           // #16161e
	.cover_bg = LV_COLOR_MAKE(22, 22, 30),
	.text_primary = LV_COLOR_MAKE(192, 202, 245), // #c0caf5
	.text_secondary = LV_COLOR_MAKE(169, 177, 214), // #a9b1d6
	.accent = LV_COLOR_MAKE(122, 162, 247),       // #7aa2f7
	.dark = true,
};

// Amber on Black follows the same V1 screen layouts as Tokyo Night, with the
// distinct cream, golden-amber and dark-orange roles sampled from the
// reference Now Playing screen.
static theme_palette_t palette_amber = {
	.screen_bg = LV_COLOR_MAKE(10, 9, 7),          // #0a0907
	.surface = LV_COLOR_MAKE(25, 19, 10),          // #19130a
	.surface_pressed = LV_COLOR_MAKE(37, 25, 7),   // #251907
	.panel = LV_COLOR_MAKE(5, 5, 5),              // #050505
	.cover_bg = LV_COLOR_MAKE(5, 5, 5),
	.text_primary = LV_COLOR_MAKE(255, 242, 207),  // #fff2cf
	.text_secondary = LV_COLOR_MAKE(243, 186, 92), // #f3ba5c
	.accent = LV_COLOR_MAKE(255, 173, 46),         // #ffad2e
	.dark = true,
};

// OLED: true black, white type and white as its accent, for panels that switch
// a black pixel off. Nothing is filled grey: the page, the status bar, the
// player's deck, the cards and the idle pills and buttons are all the same
// black, and the layout is carried by the type and the glyphs alone. Every
// grey the theme still draws -- the second line, the quiet controls, a track
// -- is a multiple of eight, which survives the panel's RGB565 exactly: a step
// in between lands on different levels in the green channel and the red/blue
// ones, and a neutral grey comes out faintly green or magenta.
static theme_palette_t palette_oled = {
	.screen_bg = LV_COLOR_MAKE(0, 0, 0),            // #000000
	.surface = LV_COLOR_MAKE(0, 0, 0),              // #000000
	.surface_pressed = LV_COLOR_MAKE(0, 0, 0),      // #000000
	.panel = LV_COLOR_MAKE(0, 0, 0),                // #000000
	.cover_bg = LV_COLOR_MAKE(0, 0, 0),
	.text_primary = LV_COLOR_MAKE(255, 255, 255),   // #ffffff
	.text_secondary = LV_COLOR_MAKE(160, 160, 160), // #a0a0a0
	.accent = LV_COLOR_MAKE(255, 255, 255),         // #ffffff
	.dark = true,
};

// Liquid Glass: a pane of glass the interface is drawn on. The page itself is
// clear -- the supplied wallpaper / blurred artwork on the bottom layer
// (glass.c) is the background -- and the cards are a light frosted film over it
// with a luminous gradient and a bright specular rim, like iOS Liquid Glass.
// `surface` is white because that is what the frost is drawn in; the opacity
// and the gradient, not a flat colour, are what make it glass. Bars and panels
// keep a half-dark ground so their labels stay legible. The accent is the iOS
// system blue, the one hue the frosted controls wear.
static theme_palette_t palette_glass = {
	.screen_bg = LV_COLOR_MAKE(16, 16, 20),         // the ground under the artwork
	.surface = LV_COLOR_MAKE(255, 255, 255),        // card frost, light glass
	.surface_pressed = LV_COLOR_MAKE(255, 255, 255),
	.panel = LV_COLOR_MAKE(24, 24, 30),             // bars and overlays, half dark
	.cover_bg = LV_COLOR_MAKE(24, 24, 30),
	.text_primary = LV_COLOR_MAKE(255, 255, 255),
	.text_secondary = LV_COLOR_MAKE(190, 190, 196),
	.accent = LV_COLOR_MAKE(10, 132, 255),          // #0a84ff
	.dark = true,
};

// Only basenames discovered in Themes are accepted; parsing is transactional.
static char custom_root[512];
static theme_palette_t palette_custom;
static lv_color_t custom_accent;
static char custom_file[256] = "custom.ini";

void theme_set_card_root(const char *root) {
	if (!root || strlen(root) >= sizeof(custom_root)) {
		custom_root[0] = '\0';
	} else {
		snprintf(custom_root, sizeof(custom_root), "%s", root);
	}
}

static char *trim(char *s) {
	while (isspace((unsigned char)*s)) s++;
	char *end = s + strlen(s);
	while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
	return s;
}

static bool hex_color(const char *s, lv_color_t *out) {
	if (strlen(s) != 7 || s[0] != '#') return false;
	unsigned value = 0;
	for (int i = 1; i < 7; i++) {
		char c = s[i];
		unsigned digit = c >= '0' && c <= '9' ? (unsigned)(c - '0') :
			 c >= 'a' && c <= 'f' ? (unsigned)(c - 'a' + 10) :
			 c >= 'A' && c <= 'F' ? (unsigned)(c - 'A' + 10) : 16;
		if (digit == 16) return false;
		value = (value << 4) | digit;
	}
	*out = lv_color_make((value >> 16) & 255, (value >> 8) & 255, value & 255);
	return true;
}

// Enumerate bounded, regular .ini files in stable order for the picker.
int theme_custom_files(char names[][256], int max) {
	char dir[600], path[900];
	if (!custom_root[0] || max <= 0 ||
		snprintf(dir, sizeof(dir), "%s/Themes", custom_root) >= (int)sizeof(dir)) return 0;
	DIR *d = opendir(dir);
	if (!d) return 0;
	int count = 0;
	struct dirent *ent;
	while ((ent = readdir(d))) {
		size_t len = strlen(ent->d_name);
		if (len <= 4 || len >= 256 || strcmp(ent->d_name + len - 4, ".ini") != 0 ||
			snprintf(path, sizeof(path), "%s/%s", dir, ent->d_name) >= (int)sizeof(path)) continue;
		struct stat st;
		if (lstat(path, &st) || !S_ISREG(st.st_mode)) continue;
		int pos = 0;
		while (pos < count && strcmp(names[pos], ent->d_name) < 0) pos++;
		if (pos >= max) continue;
		if (count < max) count++;
		for (int i = count - 1; i > pos; i--) memcpy(names[i], names[i - 1], 256);
		snprintf(names[pos], 256, "%s", ent->d_name);
	}
	closedir(d);
	return count;
}

const char *theme_custom_file(void) { return custom_file; }

void theme_item_label(const char *name, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	out[0] = '\0';
	if (!name) {
		name = "";
	}
	// The shipped palettes go by their theme names, not their file names.
	if (strcmp(name, "catppuccin-mocha") == 0 || strcmp(name, "catppuccin-mocha.ini") == 0) {
		snprintf(out, size, "Catppuccin");
		return;
	}
	// Drop a .ini suffix, then copy with the separators as spaces and the
	// first letter of every word up-cased: gruvbox -> Gruvbox, rose-pine ->
	// Rose Pine, custom.ini -> Custom. Letters already up-cased, digits and
	// anything outside a-z pass through untouched.
	size_t len = strlen(name);
	if (len > 4 && strcmp(name + len - 4, ".ini") == 0) {
		len -= 4;
	}
	bool word_start = true;
	size_t i = 0;
	for (; i < len && i + 1 < size; i++) {
		char c = name[i];
		if (c == '-' || c == '_' || c == ' ') {
			out[i] = ' ';
			word_start = true;
			continue;
		}
		if (word_start && c >= 'a' && c <= 'z') {
			c = (char)(c - 'a' + 'A');
		}
		word_start = false;
		out[i] = c;
	}
	out[i] = '\0';
}

static bool load_custom_file(const char *name, theme_palette_t *result) {
	char path[600];
	if (!custom_root[0] || !name || !*name || strchr(name, '/') || strchr(name, '\\') ||
		strstr(name, "..") || strlen(name) >= 256 ||
		snprintf(path, sizeof(path), "%s/Themes/%s", custom_root, name) >= (int)sizeof(path))
		return false;
	struct stat st;
	if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > 4096) return false;
	FILE *f = fopen(path, "r");
	if (!f) return false;
	static const char *keys[] = {"screen_bg", "surface", "surface_pressed", "panel", "cover_bg",
		"text_primary", "text_secondary", "accent"};
	lv_color_t colors[8];
	unsigned seen = 0;
	bool section = false, valid = true;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		if (!strchr(line, '\n') && !feof(f)) { valid = false; break; }
		char *key = trim(line);
		if (!*key || *key == ';' || *key == '#') continue;
		if (strcmp(key, "[theme]") == 0 && !section) { section = true; continue; }
		char *eq = strchr(key, '=');
		if (!section || !eq) { valid = false; break; }
		*eq++ = '\0';
		key = trim(key);
		int i = 0;
		for (; i < 8 && strcmp(key, keys[i]) != 0; i++);
		if (i == 8 || (seen & (1u << i)) || !hex_color(trim(eq), &colors[i])) { valid = false; break; }
		seen |= 1u << i;
	}
	if (ferror(f)) valid = false;
	fclose(f);
	if (!valid || seen != 0xff) return false;
	*result = (theme_palette_t){.screen_bg = colors[0], .surface = colors[1],
		.surface_pressed = colors[2], .panel = colors[3], .cover_bg = colors[4],
		.text_primary = colors[5], .text_secondary = colors[6], .accent = colors[7], .dark = true};
	return true;
}

static bool load_custom(theme_palette_t *result) { return load_custom_file(custom_file, result); }

// With no fill to darken, OLED still has to show a press: a row or a button
// under a finger flashes this grey, the only grey that is ever a fill. A quiet
// control that would vanish on the black -- an off switch's track, a dialog's
// Cancel, an idle quick-panel circle -- is drawn as a ring instead.
#define OLED_PRESSED_LEVEL 48 // #303030
#define OLED_RING_LEVEL 96    // #606060
#define OLED_RING_WIDTH 2

// Whether white type stops reading on a fill. Every accent the presets had
// before OLED stays below the line -- the lightest of them, Amber's #ffad2e,
// weighs about 183 -- and OLED's white is far above it.
#define ON_ACCENT_DARK_INK_LUMA 200

bool theme_color_is_light(lv_color_t c) {
	return (299u * c.red + 587u * c.green + 114u * c.blue) / 1000u > ON_ACCENT_DARK_INK_LUMA;
}

// The selected preset is kept apart from `active` because dynamic tint points
// `active` at a derived copy rather than at any of the five presets.
static theme_kind_t selected_kind = THEME_KIND_DARK;

static theme_palette_t *selected_palette(void) {
	switch (selected_kind) {
	case THEME_KIND_LIGHT:
		return &palette_light;
	case THEME_KIND_TOKYO_NIGHT:
		return &palette_tokyo;
	case THEME_KIND_AMBER_ON_BLACK:
		return &palette_amber;
	case THEME_KIND_OLED:
		return &palette_oled;
	case THEME_KIND_LIQUID_GLASS:
		return &palette_glass;
	case THEME_KIND_CUSTOM:
		return &palette_custom;
	case THEME_KIND_DARK:
	default:
		return &palette_dark;
	}
}

// The dynamic tint: the neutral colours -- backgrounds, cards, the status bar
// -- borrow the accent's hue, the way Material You colours a system from one
// seed. Off by default, remembered in the config.
static bool dynamic_tint;

// Appearance > Hide borders: the opt-in borderless glass. Every specular rim
// the theme draws -- card and panel outlines, pane/dialog/button borders, the
// switch ring, the A-Z strip, the volume pill -- goes to zero width while the
// frost and gradients stay, so the glass reads as one continuous surface.
// Off by default, remembered in the config; Liquid Glass only.
static bool glass_hide_borders;

// The tinted copy of whichever preset is chosen. Rebuilt on every theme,
// accent or tint change; `active` points here while the tint is on.
static theme_palette_t tinted;

static theme_palette_t *active = &palette_dark;

// The accent presets, Adwaita's named accents plus four more to fill the
// gaps between them -- lime between the yellow and the green, indigo between
// the blue and the purple -- and the two neutrals, brown and slate, at the
// end. Blue (the default) comes first, then warm to cool: red, orange,
// yellow, lime, green, cyan, indigo, purple, pink.
static const lv_color_t ACCENT_COLORS[THEME_ACCENT_COUNT] = {
	LV_COLOR_MAKE(53, 132, 228),  // blue (#3584e4, the default)
	LV_COLOR_MAKE(224, 27, 36),   // red (#e01b24)
	LV_COLOR_MAKE(255, 120, 0),   // orange (#ff7800)
	LV_COLOR_MAKE(229, 165, 10),  // yellow (#e5a50a)
	LV_COLOR_MAKE(153, 197, 0),   // lime (#99c500)
	LV_COLOR_MAKE(46, 194, 126),  // green (#2ec27e)
	LV_COLOR_MAKE(0, 176, 214),   // cyan (#00b0d6)
	LV_COLOR_MAKE(102, 91, 224),  // indigo (#665be0)
	LV_COLOR_MAKE(145, 65, 172),  // purple (#9141ac)
	LV_COLOR_MAKE(213, 97, 153),  // pink (#d56199)
	LV_COLOR_MAKE(168, 101, 48),  // brown (#a86530)
	LV_COLOR_MAKE(139, 142, 148), // slate (#8b8e94)
};
static int accent_index;
static lv_color_t custom_accent_color = LV_COLOR_MAKE(53, 132, 228);

static lv_color_t default_accent(theme_kind_t kind) {
	switch (kind) {
	case THEME_KIND_TOKYO_NIGHT:
		return lv_color_make(122, 162, 247); // Tokyo Night blue
	case THEME_KIND_AMBER_ON_BLACK:
		return lv_color_make(255, 173, 46); // Amber on Black signal
	case THEME_KIND_OLED:
		return lv_color_make(255, 255, 255); // OLED white
	case THEME_KIND_LIQUID_GLASS:
		return lv_color_make(10, 132, 255); // the iOS system blue
	case THEME_KIND_CUSTOM:
		return custom_accent;
	case THEME_KIND_DARK:
	case THEME_KIND_LIGHT:
	default:
		return ACCENT_COLORS[0];
	}
}

// Where the six presets of the old palette sit in this one: a config written
// by an older firmware names an old slot, so the first boot on this build
// moves the choice to the matching new slot and leaves the marker that the
// init reads below, so the remap runs once rather than on every boot.
static const int LEGACY_ACCENT_MAP[6] = {0, 2, 3, 5, 8, 9};

lv_color_t theme_accent_preset(int index) {
	if (index < 0 || index >= THEME_ACCENT_COUNT) {
		index = 0;
	}
	// The added palettes have their own defaults. An explicitly saved
	// non-default accent still carries across themes like Dark and Light.
	return index == 0 ? default_accent(selected_kind) : ACCENT_COLORS[index];
}

int theme_get_accent(void) { return accent_index; }

// Callers asking to be called back after a theme or accent change. The list
// grows on demand and has no fixed limit: a dropped registration shows up only
// as a page that keeps the colours it was built with, which is invisible until
// somebody changes the accent. A failed allocation is logged for the same
// reason.
static theme_refresh_cb_t *refresh_cbs;
static int refresh_cb_count;
static int refresh_cb_capacity;

// How much of the accent's own saturation a neutral borrows. Dark surfaces
// take more before the hue stops reading as a shade and starts reading as a
// colour; the light ones are nearly white, where the same amount would turn
// the page pastel.
#define TINT_STRENGTH_DARK 0.30f
#define TINT_STRENGTH_LIGHT 0.15f

// Gives a neutral the accent's hue while keeping exactly how light it is: the
// brightest channel of the result is the brightest channel of the input. The
// colour is never pulled towards the accent's own brightness, which is what
// would turn a dark background light under a pale accent; the two channels
// below the brightest do come down, so a tinted surface is fractionally darker
// than the plain one, and that is what the two strengths above are set from.
static lv_color_t tint_with(lv_color_t c, lv_color_t accent, float strength) {
	uint8_t amax = accent.red > accent.green ? accent.red : accent.green;
	if (accent.blue > amax) {
		amax = accent.blue;
	}
	uint8_t amin = accent.red < accent.green ? accent.red : accent.green;
	if (accent.blue < amin) {
		amin = accent.blue;
	}
	uint8_t cmax = c.red > c.green ? c.red : c.green;
	if (c.blue > cmax) {
		cmax = c.blue;
	}
	if (amax == amin || cmax == 0) {
		return c; // a grey accent has no hue to lend, and black takes none
	}

	// The accent's shape: 1 on its brightest channel, 0 on its darkest. Applied
	// to the neutral's own brightness it reproduces that hue at the neutral's
	// level, at a fraction of the accent's saturation.
	float span = (float)(amax - amin);
	float sat = span / (float)amax * strength;
	float shape[3] = {
		((float)accent.red - (float)amin) / span,
		((float)accent.green - (float)amin) / span,
		((float)accent.blue - (float)amin) / span,
	};

	uint8_t out[3];
	for (int i = 0; i < 3; i++) {
		out[i] = (uint8_t)((float)cmax * (1.0f - sat * (1.0f - shape[i])) + 0.5f);
	}
	return lv_color_make(out[0], out[1], out[2]);
}

// Points `active` at the chosen preset, or at a tinted copy of it.
static void rebuild_active(void) {
	theme_palette_t *base = selected_palette();

	if (!dynamic_tint) {
		active = base;
		return;
	}

	float strength = base->dark ? TINT_STRENGTH_DARK : TINT_STRENGTH_LIGHT;
	tinted = *base;
	tinted.screen_bg = tint_with(base->screen_bg, base->accent, strength);
	tinted.surface = tint_with(base->surface, base->accent, strength);
	tinted.surface_pressed = tint_with(base->surface_pressed, base->accent, strength);
	tinted.panel = tint_with(base->panel, base->accent, strength);
	tinted.cover_bg = tint_with(base->cover_bg, base->accent, strength);
	// Text keeps the plain colours: the monochrome icons are recoloured with
	// text_primary, and they are meant to come through the tint untouched.
	active = &tinted;
}

// Pushes the active palette into the shared styles.
static void apply_palette(void) {
	bool glass = selected_kind == THEME_KIND_LIQUID_GLASS;
	// Hide borders takes every specular rim to zero width; the frost stays.
	const int rim_w = glass_hide_borders ? 0 : 1;

	lv_style_set_bg_color(&theme_style_screen, active->screen_bg);
	// Liquid Glass clears the page so the blurred artwork on the bottom layer
	// shows through; every other theme paints an opaque ground.
	lv_style_set_bg_opa(&theme_style_screen, glass ? LV_OPA_TRANSP : LV_OPA_COVER);

	// The scrollbar goes fully transparent under Liquid Glass: a pale stock
	// strip down the edge of a clear page reads as a seam in the glass. The
	// flat themes take the property back out, so the stock theme's own
	// scrollbar style shows through unchanged.
	if (glass) {
		lv_style_set_bg_opa(&theme_style_scrollbar, LV_OPA_TRANSP);
	} else {
		lv_style_remove_prop(&theme_style_scrollbar, LV_STYLE_BG_OPA);
	}

	lv_style_set_bg_color(&theme_style_panel, active->panel);
	lv_style_set_bg_opa(&theme_style_panel, glass ? THEME_GLASS_PANEL_OPA : LV_OPA_COVER);

	lv_style_set_bg_color(&theme_style_card, active->surface);
	lv_style_set_text_color(&theme_style_card, active->text_primary);
	lv_style_set_bg_opa(&theme_style_card, glass ? THEME_GLASS_CARD_OPA : LV_OPA_COVER);

	// The specular rim: a hairline of light along the edge of every pane. It is
	// an OUTLINE, not a border: a border is part of the box's content space and
	// would shift every label and control inside by a pixel, where an outline
	// is drawn just outside the box and moves nothing. Only Liquid Glass draws
	// it; elsewhere the properties are taken back out so the cards and bars
	// keep the edge-free look they have always had.
	if (glass) {
		// Tinted glass (Dynamic tint) borrows the accent for the frost, the
		// gradient and the rim; clear glass keeps them neutral white.
		lv_style_set_bg_color(&theme_style_card, theme_glass_frost());
		lv_style_set_outline_width(&theme_style_panel, rim_w);
		lv_style_set_outline_pad(&theme_style_panel, 0);
		lv_style_set_outline_color(&theme_style_panel, theme_glass_rim());
		lv_style_set_outline_opa(&theme_style_panel, THEME_GLASS_EDGE_OPA);
		lv_style_set_outline_width(&theme_style_card, rim_w);
		lv_style_set_outline_pad(&theme_style_card, 0);
		lv_style_set_outline_color(&theme_style_card, theme_glass_rim());
		lv_style_set_outline_opa(&theme_style_card, THEME_GLASS_EDGE_OPA);
		lv_style_set_radius(&theme_style_card, 16);
		// A luminous vertical gradient: light catches the top of the pane and
		// fades toward the foot, so the frost reads as curved glass, not paint.
		lv_style_set_bg_grad_color(&theme_style_card, theme_glass_frost_grad());
		lv_style_set_bg_grad_dir(&theme_style_card, LV_GRAD_DIR_VER);
	} else {
		lv_style_remove_prop(&theme_style_panel, LV_STYLE_OUTLINE_WIDTH);
		lv_style_remove_prop(&theme_style_panel, LV_STYLE_OUTLINE_PAD);
		lv_style_remove_prop(&theme_style_panel, LV_STYLE_OUTLINE_COLOR);
		lv_style_remove_prop(&theme_style_panel, LV_STYLE_OUTLINE_OPA);
		lv_style_remove_prop(&theme_style_card, LV_STYLE_OUTLINE_WIDTH);
		lv_style_remove_prop(&theme_style_card, LV_STYLE_OUTLINE_PAD);
		lv_style_remove_prop(&theme_style_card, LV_STYLE_OUTLINE_COLOR);
		lv_style_remove_prop(&theme_style_card, LV_STYLE_OUTLINE_OPA);
		lv_style_remove_prop(&theme_style_card, LV_STYLE_RADIUS);
		lv_style_remove_prop(&theme_style_card, LV_STYLE_BG_GRAD_COLOR);
		lv_style_remove_prop(&theme_style_card, LV_STYLE_BG_GRAD_DIR);
	}

	bool oled = selected_kind == THEME_KIND_OLED;
	lv_color_t pressed = oled ? lv_color_make(OLED_PRESSED_LEVEL, OLED_PRESSED_LEVEL, OLED_PRESSED_LEVEL) : active->surface_pressed;
	lv_style_set_bg_color(&theme_style_card_pressed, pressed);
	lv_style_set_bg_opa(&theme_style_card_pressed, glass ? THEME_GLASS_CARD_PRESSED_OPA : LV_OPA_COVER);
	if (glass) {
		lv_style_set_outline_width(&theme_style_card_pressed, rim_w);
		lv_style_set_outline_pad(&theme_style_card_pressed, 0);
		lv_style_set_outline_color(&theme_style_card_pressed, theme_glass_rim());
		lv_style_set_outline_opa(&theme_style_card_pressed, THEME_GLASS_EDGE_OPA);
		lv_style_set_radius(&theme_style_card_pressed, 16);
	} else {
		lv_style_remove_prop(&theme_style_card_pressed, LV_STYLE_OUTLINE_WIDTH);
		lv_style_remove_prop(&theme_style_card_pressed, LV_STYLE_OUTLINE_PAD);
		lv_style_remove_prop(&theme_style_card_pressed, LV_STYLE_OUTLINE_COLOR);
		lv_style_remove_prop(&theme_style_card_pressed, LV_STYLE_OUTLINE_OPA);
		lv_style_remove_prop(&theme_style_card_pressed, LV_STYLE_RADIUS);
	}

	lv_style_set_text_color(&theme_style_text, active->text_primary);
	lv_style_set_text_color(&theme_style_text_dim, active->text_secondary);

	lv_style_set_image_recolor(&theme_style_icon, active->text_primary);

	lv_style_set_bg_color(&theme_style_switch, active->surface_pressed);
	// An off switch (and the quick panel's idle circles, which wear this style)
	// is a thin frost in Liquid Glass, a solid fill everywhere else.
	lv_style_set_bg_opa(&theme_style_switch, glass ? THEME_GLASS_CARD_OPA : LV_OPA_COVER);
	// The ring only exists on OLED and Liquid Glass. Clear both treatments
	// first so switching between them leaves nothing behind, then draw the one
	// this theme uses. OLED's is a border (part of its solid track); Liquid
	// Glass's is an outline, so it rims the control without moving the knob.
	lv_style_remove_prop(&theme_style_switch, LV_STYLE_BORDER_WIDTH);
	lv_style_remove_prop(&theme_style_switch, LV_STYLE_BORDER_COLOR);
	lv_style_remove_prop(&theme_style_switch, LV_STYLE_BORDER_OPA);
	lv_style_remove_prop(&theme_style_switch, LV_STYLE_OUTLINE_WIDTH);
	lv_style_remove_prop(&theme_style_switch, LV_STYLE_OUTLINE_PAD);
	lv_style_remove_prop(&theme_style_switch, LV_STYLE_OUTLINE_COLOR);
	lv_style_remove_prop(&theme_style_switch, LV_STYLE_OUTLINE_OPA);
	if (oled) {
		lv_style_set_border_width(&theme_style_switch, OLED_RING_WIDTH);
		lv_style_set_border_color(&theme_style_switch, lv_color_make(OLED_RING_LEVEL, OLED_RING_LEVEL, OLED_RING_LEVEL));
		lv_style_set_border_opa(&theme_style_switch, LV_OPA_COVER);
	} else if (glass) {
		lv_style_set_outline_width(&theme_style_switch, rim_w);
		lv_style_set_outline_pad(&theme_style_switch, 0);
		lv_style_set_outline_color(&theme_style_switch, lv_color_white());
		lv_style_set_outline_opa(&theme_style_switch, THEME_GLASS_EDGE_OPA);
	}
	// A switch that is on: the ring takes the accent and closes up with the
	// track. A disabled one: the default theme washes it 50% towards a light
	// grey, so OLED turns the wash off and fades the whole switch instead.
	if (oled) {
		// The track under the indicator goes white too, so the two rounded
		// edges have nothing dark to blend into where they meet.
		lv_style_set_bg_color(&theme_style_switch_track_checked, active->accent);
		lv_style_set_border_color(&theme_style_switch_track_checked, active->accent);
		lv_style_set_recolor_opa(&theme_style_switch_disabled, LV_OPA_TRANSP);
		lv_style_set_opa(&theme_style_switch_disabled, LV_OPA_40);
	} else {
		lv_style_remove_prop(&theme_style_switch_track_checked, LV_STYLE_BG_COLOR);
		lv_style_remove_prop(&theme_style_switch_track_checked, LV_STYLE_BORDER_COLOR);
		lv_style_remove_prop(&theme_style_switch_disabled, LV_STYLE_RECOLOR_OPA);
		lv_style_remove_prop(&theme_style_switch_disabled, LV_STYLE_OPA);
	}
	lv_style_set_bg_color(&theme_style_switch_checked, active->accent);
	// Liquid Glass: the on track is the accent as a tinted pane, not a solid
	// slab -- the same translucency the selected pills wear, so the backdrop
	// shows through and the control reads as glass rather than a bright fill.
	lv_style_set_bg_opa(&theme_style_switch_checked, glass ? THEME_GLASS_ACCENT_OPA : LV_OPA_COVER);
	lv_style_set_bg_color(&theme_style_switch_knob_checked, theme_on_accent());
	// The knob is a bright glass droplet under Liquid Glass: a white circle
	// lifted off the track by a soft shadow, in both states. Other themes keep
	// the stock knob, so clear these props rather than leave a stale shadow.
	if (glass) {
		lv_style_set_bg_color(&theme_style_switch_knob, lv_color_white());
		lv_style_set_bg_opa(&theme_style_switch_knob, LV_OPA_COVER);
		lv_style_set_radius(&theme_style_switch_knob, LV_RADIUS_CIRCLE);
		lv_style_set_shadow_color(&theme_style_switch_knob, lv_color_black());
		lv_style_set_shadow_width(&theme_style_switch_knob, 6);
		lv_style_set_shadow_opa(&theme_style_switch_knob, LV_OPA_50);
		lv_style_set_shadow_offset_y(&theme_style_switch_knob, 2);
	} else {
		lv_style_remove_prop(&theme_style_switch_knob, LV_STYLE_BG_COLOR);
		lv_style_remove_prop(&theme_style_switch_knob, LV_STYLE_BG_OPA);
		lv_style_remove_prop(&theme_style_switch_knob, LV_STYLE_RADIUS);
		lv_style_remove_prop(&theme_style_switch_knob, LV_STYLE_SHADOW_COLOR);
		lv_style_remove_prop(&theme_style_switch_knob, LV_STYLE_SHADOW_WIDTH);
		lv_style_remove_prop(&theme_style_switch_knob, LV_STYLE_SHADOW_OPA);
		lv_style_remove_prop(&theme_style_switch_knob, LV_STYLE_SHADOW_OFFSET_Y);
	}

	lv_style_set_bg_color(&theme_style_accent_bg, active->accent);
	lv_style_set_text_color(&theme_style_accent_bg, theme_on_accent());
	// The filled controls keep a little of the glass behind them showing through.
	lv_style_set_bg_opa(&theme_style_accent_bg, glass ? THEME_GLASS_ACCENT_OPA : LV_OPA_COVER);
	lv_style_set_bg_color(&theme_style_slider_track, active->text_secondary);
}

// Which picture the next power-on shows (Appearance > Boot screen): the
// stock light/dark pair, Retrospace, Space or Travelling in space, or the
// custom picture from the card. Retrospace is the default, and it is also what
// a device with no marker at all draws, because the stock script's fallback
// file is the one that carries it -- see bootlogo.h.
//
// Custom is answered with Retrospace while the copy is not there. The boot
// script would draw the fallback in its place anyway -- a factory reset of
// /usr/data takes the copy with it, and a card that has been through a
// computer takes the file it was made from -- and a page that showed Custom
// as chosen while the device boots something else would be lying about what
// the next power-on does.
int theme_boot_screen(void) {
	int choice = (int)config_get_int("ui", "boot_screen", BOOTLOGO_RETROSPACE);
	if (choice < BOOTLOGO_STOCK || choice > BOOTLOGO_CUSTOM) {
		choice = BOOTLOGO_RETROSPACE; // a config written by a newer firmware
	}
	if (choice == BOOTLOGO_CUSTOM && !bootpic_present()) {
		choice = BOOTLOGO_RETROSPACE;
	}
	return choice;
}

// Remembers the choice and moves the flash marker now rather than at the next
// theme switch: the setting is only worth anything from the next boot on.
//
// Custom with no copy behind it is refused rather than written, for the reason
// above. The picker makes the copy before it asks for the choice, so this is
// only ever the answer to something else having taken the copy away.
void theme_set_boot_screen(int choice) {
	if (choice < BOOTLOGO_STOCK || choice > BOOTLOGO_CUSTOM) {
		return;
	}
	if (choice == BOOTLOGO_CUSTOM && !bootpic_present()) {
		return;
	}

	config_set_int("ui", "boot_screen", choice);
	config_save();

	bootlogo_set(choice, active->dark);
}

// How bright the splash is while the boot picture is on the panel, as a
// percent of the backlight's range. 60 is the stock picture's own level, so
// that is what a player without this setting keeps. Like the boot picture it
// is read by the boot script, before any config file can be mounted.
int theme_boot_brightness(void) {
	int light = (int)config_get_int("ui", "boot_brightness", BOOTLOGO_LIGHT_DEFAULT);
	if (light < BOOTLOGO_LIGHT_MIN || light > BOOTLOGO_LIGHT_MAX) {
		return BOOTLOGO_LIGHT_DEFAULT;
	}
	return BOOTLOGO_LIGHT_MIN + ((light - BOOTLOGO_LIGHT_MIN) / BOOTLOGO_LIGHT_STEP) * BOOTLOGO_LIGHT_STEP;
}

void theme_set_boot_brightness(int light) {
	if (light < BOOTLOGO_LIGHT_MIN || light > BOOTLOGO_LIGHT_MAX) {
		return;
	}
	light = BOOTLOGO_LIGHT_MIN + ((light - BOOTLOGO_LIGHT_MIN) / BOOTLOGO_LIGHT_STEP) * BOOTLOGO_LIGHT_STEP;
	config_set_int("ui", "boot_brightness", light);
	config_save();

	// Picture and brightness share one marker in the flash, so saving either
	// writes the whole marker again.
	bootlogo_set(theme_boot_screen(), active->dark);
}

// Which file in the Bootlogo folder the custom picture was made from. The name
// and nothing else: the card it came from may not be the one in the slot, and
// the copy on the partition is what boots either way.
const char *theme_boot_screen_custom(void) {
	return config_get("ui", "boot_screen_custom", "");
}

void theme_set_boot_screen_custom(const char *name) {
	config_set("ui", "boot_screen_custom", name ? name : "");
	config_save();
}

// The palette the config describes, and nothing else: kind, accent, dynamic
// tint, resolved into `active`. Shared by theme_init() and the charging
// screen's pre-GUI call (theme_resolve_boot_palette), so the two cannot
// drift apart. Idempotent, and free of every other side effect -- no styles,
// no flash marker -- which is why the boot path may run it before the
// interface exists.
static void select_active(void) {
	const char *saved_file = config_get("ui", "theme_file", "custom.ini");
	char names[24][256];
	int count = theme_custom_files(names, 24);
	for (int i = 0; i < count; i++) {
		// %.255s: names[i] is a 256-byte slot, and the precision keeps the
		// copy provably inside custom_file.
		if (strcmp(names[i], saved_file) == 0) snprintf(custom_file, sizeof(custom_file), "%.255s", names[i]);
	}

	// Read the named theme choice when present; configs from older builds have
	// only `dark_theme`, so they keep their original Dark/Light setting.
	const char *saved_theme = config_get("ui", "theme", NULL);
	if (saved_theme && strcmp(saved_theme, "light") == 0) {
		selected_kind = THEME_KIND_LIGHT;
	} else if (saved_theme && strcmp(saved_theme, "tokyo-night") == 0) {
		selected_kind = THEME_KIND_TOKYO_NIGHT;
	} else if (saved_theme && strcmp(saved_theme, "amber-on-black") == 0) {
		selected_kind = THEME_KIND_AMBER_ON_BLACK;
	} else if (saved_theme && strcmp(saved_theme, "oled") == 0) {
		selected_kind = THEME_KIND_OLED;
	} else if (saved_theme && strcmp(saved_theme, "liquid-glass") == 0) {
		selected_kind = THEME_KIND_LIQUID_GLASS;
	} else if (saved_theme && strcmp(saved_theme, "custom") == 0) {
		selected_kind = load_custom(&palette_custom) ? THEME_KIND_CUSTOM : THEME_KIND_DARK;
		if (selected_kind == THEME_KIND_CUSTOM) custom_accent = palette_custom.accent;
	} else if (saved_theme && strcmp(saved_theme, "dark") == 0) {
		selected_kind = THEME_KIND_DARK;
	} else {
		selected_kind = config_get_bool("ui", "dark_theme", true) ? THEME_KIND_DARK : THEME_KIND_LIGHT;
	}

	// The accent slot is shared across themes; slot zero resolves to each new
	// palette's native accent while the other slots retain their shared colors.
	// Slot -1 means a user-picked custom colour in [ui] accent_custom.
	accent_index = (int)config_get_int("ui", "accent", 0);
	if (accent_index == -1) {
		int rgb = (int)config_get_int("ui", "accent_custom", 0x3584e4);
		custom_accent_color = lv_color_make((uint8_t)((rgb >> 16) & 0xFF),
											(uint8_t)((rgb >> 8) & 0xFF),
											(uint8_t)(rgb & 0xFF));
	} else if (accent_index < 0 || accent_index >= THEME_ACCENT_COUNT) {
		accent_index = 0;
	}
	if (config_get_int("ui", "accent_scheme", 0) == 0) {
		// No marker: the value came from the six-preset palette. Move the
		// choice to its place among the twelve and write the marker, so a
		// boot after this one reads the index as it is.
		if (accent_index >= 0 && accent_index < 6) {
			accent_index = LEGACY_ACCENT_MAP[accent_index];
		}
		config_set_int("ui", "accent", accent_index);
		config_set_int("ui", "accent_scheme", 1);
		config_save();
	}
	if (accent_index == -1) {
		palette_dark.accent = custom_accent_color;
		palette_light.accent = custom_accent_color;
		palette_tokyo.accent = custom_accent_color;
		palette_amber.accent = custom_accent_color;
		palette_oled.accent = custom_accent_color;
		palette_glass.accent = custom_accent_color;
		palette_custom.accent = custom_accent_color;
	} else {
		palette_dark.accent = ACCENT_COLORS[accent_index];
		palette_light.accent = ACCENT_COLORS[accent_index];
		palette_tokyo.accent = accent_index == 0 ? default_accent(THEME_KIND_TOKYO_NIGHT) : ACCENT_COLORS[accent_index];
		palette_amber.accent = accent_index == 0 ? default_accent(THEME_KIND_AMBER_ON_BLACK) : ACCENT_COLORS[accent_index];
		palette_oled.accent = accent_index == 0 ? default_accent(THEME_KIND_OLED) : ACCENT_COLORS[accent_index];
		palette_glass.accent = accent_index == 0 ? default_accent(THEME_KIND_LIQUID_GLASS) : ACCENT_COLORS[accent_index];
		palette_custom.accent = accent_index == 0 ? custom_accent : ACCENT_COLORS[accent_index];
	}

	dynamic_tint = config_get_bool("ui", "dynamic_tint", false);
	glass_hide_borders = config_get_bool("ui", "glass_hide_borders", false);

	rebuild_active();
}

void theme_resolve_boot_palette(void) { select_active(); }

void theme_init(void) {
	lv_style_init(&theme_style_screen);
	lv_style_set_bg_opa(&theme_style_screen, LV_OPA_COVER);

	lv_style_init(&theme_style_panel);
	lv_style_set_bg_opa(&theme_style_panel, LV_OPA_COVER);

	lv_style_init(&theme_style_card);
	lv_style_set_bg_opa(&theme_style_card, LV_OPA_COVER);

	lv_style_init(&theme_style_card_pressed);
	lv_style_set_bg_opa(&theme_style_card_pressed, LV_OPA_COVER);
	// The default theme grows a pressed button by a few pixels; on a list of
	// cards that reads as the row jumping out of the list, so pin it flat.
	lv_style_set_transform_width(&theme_style_card_pressed, 0);
	lv_style_set_transform_height(&theme_style_card_pressed, 0);

	lv_style_init(&theme_style_text);
	lv_style_init(&theme_style_text_dim);

	lv_style_init(&theme_style_icon);
	lv_style_set_image_recolor_opa(&theme_style_icon, LV_OPA_COVER);

	lv_style_init(&theme_style_switch);
	lv_style_set_bg_opa(&theme_style_switch, LV_OPA_COVER);
	lv_style_init(&theme_style_switch_checked);
	lv_style_set_bg_opa(&theme_style_switch_checked, LV_OPA_COVER);
	lv_style_init(&theme_style_switch_knob_checked);
	lv_style_set_bg_opa(&theme_style_switch_knob_checked, LV_OPA_COVER);
	lv_style_init(&theme_style_switch_knob);
	lv_style_init(&theme_style_switch_track_checked);
	lv_style_init(&theme_style_switch_disabled);

	lv_style_init(&theme_style_accent_bg);
	lv_style_set_bg_opa(&theme_style_accent_bg, LV_OPA_COVER);
	lv_style_init(&theme_style_slider_track);
	lv_style_set_bg_opa(&theme_style_slider_track, LV_OPA_40);
	lv_style_set_radius(&theme_style_slider_track, LV_RADIUS_CIRCLE);

	lv_style_init(&theme_style_scrollbar);

	theme_resolve_boot_palette();

	// The marker the boot script reads has to agree with the setting too, not
	// only with the theme. The added palettes use the dark variant of that
	// legacy light/dark boot-logo switch.
	//
	// Asked for at startup, this is also what puts right a marker whose
	// picture has gone: a Custom whose copy is no longer on the partition
	// reads back as Retrospace, and the marker follows, so the boot script
	// stops waiting for a file that is not there.
	bootlogo_set(theme_boot_screen(), selected_palette()->dark);

	apply_palette();

	// Every object built from here on carries the shared scrollbar style, so
	// the glass transparency (or the flat themes' stock scrollbar) follows the
	// palette on every page without each page having to opt in.
	theme_install_scrollbar();
}

void theme_apply_slider_knob(lv_obj_t *slider) {
	if (!slider) {
		return;
	}
	bool dark = theme()->dark;
	// The white knob sits at the end of the accent fill. On a light accent
	// (OLED's white) the hairline is not enough to tell the two apart, so the
	// knob gets a solid black ring, which on a black page reads as a gap.
	bool solid = dark && theme_color_is_light(theme()->accent);
	lv_obj_set_style_border_color(slider, dark ? lv_color_black() : lv_color_make(120, 120, 120), LV_PART_KNOB);
	lv_obj_set_style_border_opa(slider, dark && !solid ? LV_OPA_10 : LV_OPA_COVER, LV_PART_KNOB);
	lv_obj_set_style_border_width(slider, dark && !solid ? 1 : 2, LV_PART_KNOB);
}

void theme_apply_switch(lv_obj_t *sw) {
	lv_obj_add_style(sw, &theme_style_switch, LV_PART_MAIN);
	lv_obj_add_style(sw, &theme_style_switch_track_checked, LV_PART_MAIN | LV_STATE_CHECKED);
	lv_obj_add_style(sw, &theme_style_switch_disabled, LV_PART_MAIN | LV_STATE_DISABLED);
	lv_obj_add_style(sw, &theme_style_switch_checked, LV_PART_INDICATOR | LV_STATE_CHECKED);
	lv_obj_add_style(sw, &theme_style_switch_knob, LV_PART_KNOB);
	lv_obj_add_style(sw, &theme_style_switch_knob_checked, LV_PART_KNOB | LV_STATE_CHECKED);
}

void theme_register_refresh(theme_refresh_cb_t cb) {
	if (!cb) {
		return;
	}

	if (refresh_cb_count == refresh_cb_capacity) {
		int wanted = refresh_cb_capacity ? refresh_cb_capacity * 2 : 16;
		theme_refresh_cb_t *grown = realloc(refresh_cbs, (size_t)wanted * sizeof(*grown));
		if (!grown) {
			// A device that cannot find a few dozen bytes has bigger problems,
			// but a registration must never be lost unnoticed.
			fprintf(stderr, "theme: out of memory for refresh callback number %d\n",
					refresh_cb_count + 1);
			return;
		}
		refresh_cbs = grown;
		refresh_cb_capacity = wanted;
	}

	refresh_cbs[refresh_cb_count++] = cb;
}

const theme_palette_t *theme(void) { return active; }

// Dress a button/panel as a clear Liquid Glass pane (the same frost + specular
// rim as the shared card), or take the glass props back off for other themes so
// a surface that was glass never keeps a stray rim/gradient. Pages that paint
// their own opaque fill call this after setting it: under glass the clear frost
// wins; elsewhere the page's fill stays and the glass props are removed.
// Apple-style tinted glass: when the user turns on Dynamic tint while Liquid
// Glass is active, the frost, the gradient and the specular rim borrow the
// chosen accent's hue instead of neutral white. The opacities, the gradient
// direction and the rim geometry are untouched, so the pane stays exactly the
// same glass -- only its colour follows the accent. Off keeps the clear look.
static bool glass_tint_on(void) { return selected_kind == THEME_KIND_LIQUID_GLASS && dynamic_tint; }

lv_color_t theme_glass_frost(void) {
	if (!glass_tint_on()) {
		return lv_color_white();
	}
	return lv_color_mix(active->accent, lv_color_white(), 120);
}

lv_color_t theme_glass_frost_grad(void) {
	if (!glass_tint_on()) {
		return lv_color_make(175, 190, 212);
	}
	return lv_color_mix(active->accent, lv_color_make(175, 190, 212), 160);
}

lv_color_t theme_glass_rim(void) {
	if (!glass_tint_on()) {
		return lv_color_white();
	}
	return lv_color_mix(active->accent, lv_color_white(), 150);
}

// Full-screen pages that live on the top layer (the Date & time overlay) sit
// OVER the live screen, so a transparent glass background would show the page
// behind straight through them. Ground them in the dimmed wallpaper over the
// dark base -- opaque, like the control centre -- so they read as their own
// glass page. Other themes keep the shared opaque screen style.
void theme_glass_page_ground(lv_obj_t *obj) {
	if (!obj) {
		return;
	}
	if (theme_is_liquid_glass()) {
		lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(obj, active->screen_bg, 0);
		// The same wallpaper and dim as the main menu and the control centre
		// (glassbg), so a top-layer page reads as its own opaque glass page.
		lv_obj_set_style_bg_image_src(obj, glassbg_source(), 0);
		lv_obj_set_style_bg_image_recolor(obj, lv_color_black(), 0);
		lv_obj_set_style_bg_image_recolor_opa(obj, glassbg_dim_opa(), 0);
		lv_obj_set_style_bg_image_opa(obj, LV_OPA_COVER, 0);
	} else {
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_IMAGE_SRC, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_IMAGE_OPA, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_IMAGE_RECOLOR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_IMAGE_RECOLOR_OPA, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_COLOR, 0);
	}
}

// Dialogs (confirm, the update card, popovers, Cover Flow's track list) must
// NOT be see-through: a clear 10% card would let the page behind read straight
// through the choices. Under Liquid Glass they get an opaque frosted ground
// (a uniform dark lift of the panel, without a vertical gradient: across tall
// cards a shallow dark ramp on the RGB565 panel crosses 5-bit red/blue and
// 6-bit green steps on different rows and bands into green and magenta
// stripes) while keeping the shared specular rim and radius, so they read as a
// solid glass alert. Other themes keep the shared opaque card untouched.
void theme_glass_dialog(lv_obj_t *obj) {
	if (!obj) {
		return;
	}
	if (theme_is_liquid_glass()) {
		// Clear glass uses an exact multiple of eight so every channel lands on
		// the same RGB565 step; dynamic tint keeps the accent's hue uniformly.
		lv_color_t fill = glass_tint_on()
							  ? lv_color_mix(theme_glass_frost(), active->panel, 16)
							  : lv_color_make(40, 40, 40);
		lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
		lv_obj_set_style_bg_color(obj, fill, 0);
		lv_obj_set_style_bg_grad_color(obj, fill, 0);
		// Override theme_style_card's vertical gradient so it never bleeds in.
		lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_NONE, 0);
		// The specular rim as a border (inside the card), so its rounded corners
		// stay whole -- an outline's corner arcs clip at the card's radius.
		lv_obj_set_style_border_width(obj, glass_hide_borders ? 0 : 1, 0);
		lv_obj_set_style_border_side(obj, LV_BORDER_SIDE_FULL, 0);
		lv_obj_set_style_border_color(obj, theme_glass_rim(), 0);
		lv_obj_set_style_border_opa(obj, THEME_GLASS_EDGE_OPA, 0);
		lv_obj_set_style_outline_width(obj, 0, 0);
	} else {
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_OPA, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_COLOR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_GRAD_COLOR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_GRAD_DIR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_WIDTH, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_SIDE, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_COLOR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_OPA, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_OUTLINE_WIDTH, 0);
	}
}

void theme_glass_action_button(lv_obj_t *btn, bool accent) {
	if (!btn) {
		return;
	}
	if (theme_is_liquid_glass()) {
		// The accent action is a pane of tinted glass; the quiet one a pane of
		// dark glass. Both carry the specular border rim and a soft vertical
		// gradient so they read as glass, not a flat slab of colour.
		lv_color_t fill = accent ? active->accent : active->panel;
		lv_obj_set_style_bg_color(btn, fill, 0);
		lv_obj_set_style_bg_opa(btn, accent ? THEME_GLASS_ACCENT_OPA : THEME_GLASS_PANEL_OPA, 0);
		lv_obj_set_style_bg_grad_color(btn, lv_color_mix(lv_color_black(), fill, 70), 0);
		lv_obj_set_style_bg_grad_dir(btn, LV_GRAD_DIR_VER, 0);
		lv_obj_set_style_border_width(btn, glass_hide_borders ? 0 : 1, 0);
		lv_obj_set_style_border_side(btn, LV_BORDER_SIDE_FULL, 0);
		lv_obj_set_style_border_color(btn, theme_glass_rim(), 0);
		lv_obj_set_style_border_opa(btn, THEME_GLASS_EDGE_OPA, 0);
		lv_obj_set_style_outline_width(btn, 0, 0);
		lv_obj_set_style_outline_width(btn, 0, LV_STATE_PRESSED);
	} else {
		// Take the glass treatment back out so the flat themes look as they
		// always did: a solid accent fill, or the shared neutral style.
		lv_obj_remove_local_style_prop(btn, LV_STYLE_BG_GRAD_COLOR, 0);
		lv_obj_remove_local_style_prop(btn, LV_STYLE_BG_GRAD_DIR, 0);
		lv_obj_remove_local_style_prop(btn, LV_STYLE_BORDER_SIDE, 0);
		lv_obj_remove_local_style_prop(btn, LV_STYLE_BORDER_COLOR, 0);
		lv_obj_remove_local_style_prop(btn, LV_STYLE_BORDER_OPA, 0);
		lv_obj_remove_local_style_prop(btn, LV_STYLE_OUTLINE_WIDTH, 0);
		lv_obj_remove_local_style_prop(btn, LV_STYLE_OUTLINE_WIDTH, LV_STATE_PRESSED);
		if (accent) {
			lv_obj_set_style_bg_color(btn, active->accent, 0);
			lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
			lv_obj_set_style_border_width(btn, 0, 0);
		} else {
			lv_obj_remove_local_style_prop(btn, LV_STYLE_BG_COLOR, 0);
			lv_obj_remove_local_style_prop(btn, LV_STYLE_BG_OPA, 0);
			lv_obj_remove_local_style_prop(btn, LV_STYLE_BORDER_WIDTH, 0);
		}
	}
}

void theme_glass_pane(lv_obj_t *obj) {
	if (!obj) {
		return;
	}
	if (theme_is_liquid_glass()) {
		lv_obj_set_style_bg_color(obj, theme_glass_frost(), 0);
		lv_obj_set_style_bg_opa(obj, THEME_GLASS_CARD_OPA, 0);
		lv_obj_set_style_bg_grad_color(obj, theme_glass_frost_grad(), 0);
		lv_obj_set_style_bg_grad_dir(obj, LV_GRAD_DIR_VER, 0);
		// The specular rim is a BORDER, drawn inside the pane. An outline sits
		// just outside the box, and LVGL clips its rounded corner arcs at this
		// radius, leaving the tile corners open (the Browse grid showed cut-off
		// rims). A border always closes the full rounded rectangle. It costs a
		// pixel of content space, which the pane's flex layout absorbs.
		lv_obj_set_style_border_width(obj, glass_hide_borders ? 0 : 1, 0);
		lv_obj_set_style_border_side(obj, LV_BORDER_SIDE_FULL, 0);
		lv_obj_set_style_border_color(obj, theme_glass_rim(), 0);
		lv_obj_set_style_border_opa(obj, THEME_GLASS_EDGE_OPA, 0);
		lv_obj_set_style_outline_width(obj, 0, 0);
		// The pressed card style carries an outline of its own; suppress it so
		// the pane keeps a single border rim while pressed.
		lv_obj_set_style_outline_width(obj, 0, LV_STATE_PRESSED);
		lv_obj_set_style_radius(obj, 16, 0);
	} else {
		lv_obj_set_style_border_width(obj, 0, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_SIDE, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_COLOR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BORDER_OPA, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_OUTLINE_WIDTH, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_OUTLINE_WIDTH, LV_STATE_PRESSED);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_OUTLINE_PAD, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_OUTLINE_COLOR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_OUTLINE_OPA, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_GRAD_COLOR, 0);
		lv_obj_remove_local_style_prop(obj, LV_STYLE_BG_GRAD_DIR, 0);
	}
}

// The A–Z jump strip on the track lists (Library and Radio share the look).
// Under Liquid Glass it is a clear glass pill -- the same frost, gradient and
// specular rim as the tiles -- instead of the half-opaque surface wash that
// reads as a solid grey bar over the wallpaper. The flat themes keep that
// wash exactly as it was. The pill radius belongs to the caller and is left
// alone, so the strip keeps its shape in every theme.
void theme_glass_index_bar(lv_obj_t *bar) {
	if (!bar) {
		return;
	}
	if (theme_is_liquid_glass()) {
		lv_obj_set_style_bg_color(bar, theme_glass_frost(), 0);
		lv_obj_set_style_bg_opa(bar, THEME_GLASS_CARD_OPA, 0);
		lv_obj_set_style_bg_grad_color(bar, theme_glass_frost_grad(), 0);
		lv_obj_set_style_bg_grad_dir(bar, LV_GRAD_DIR_VER, 0);
		// The rim is a BORDER, drawn inside the pill: an outline's rounded
		// corner arcs clip at this radius (see theme_glass_pane), and the
		// strip's flex layout absorbs the pixel of content space.
		lv_obj_set_style_border_width(bar, glass_hide_borders ? 0 : 1, 0);
		lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_FULL, 0);
		lv_obj_set_style_border_color(bar, theme_glass_rim(), 0);
		lv_obj_set_style_border_opa(bar, THEME_GLASS_EDGE_OPA, 0);
	} else {
		lv_obj_set_style_bg_color(bar, theme()->surface, 0);
		lv_obj_set_style_bg_opa(bar, LV_OPA_60, 0);
		lv_obj_set_style_border_width(bar, 0, 0);
		lv_obj_remove_local_style_prop(bar, LV_STYLE_BORDER_SIDE, 0);
		lv_obj_remove_local_style_prop(bar, LV_STYLE_BORDER_COLOR, 0);
		lv_obj_remove_local_style_prop(bar, LV_STYLE_BORDER_OPA, 0);
		lv_obj_remove_local_style_prop(bar, LV_STYLE_BG_GRAD_COLOR, 0);
		lv_obj_remove_local_style_prop(bar, LV_STYLE_BG_GRAD_DIR, 0);
	}
}

lv_color_t theme_now_playing_fill(void) {
	// OLED keeps even this one black: a tenth of its white accent would be
	// exactly the grey card it leaves out.
	if (selected_kind == THEME_KIND_OLED) {
		return active->surface;
	}
	// Liquid Glass frosts its surfaces in white, so a tenth of the accent over
	// white would be a pale grey; the strip takes the dark panel ground instead
	// and is drawn semi-transparent by the page that shows it.
	if (selected_kind == THEME_KIND_LIQUID_GLASS) {
		return active->panel;
	}
	return lv_color_mix(active->accent, active->surface, LV_OPA_10);
}

bool theme_is_dark(void) { return active->dark; }

bool theme_is_tokyo_night(void) { return selected_kind == THEME_KIND_TOKYO_NIGHT; }

bool theme_is_amber_on_black(void) { return selected_kind == THEME_KIND_AMBER_ON_BLACK; }

bool theme_is_oled(void) { return selected_kind == THEME_KIND_OLED; }

bool theme_is_liquid_glass(void) { return selected_kind == THEME_KIND_LIQUID_GLASS; }

bool theme_is_monochrome(void) {
	return selected_kind == THEME_KIND_AMBER_ON_BLACK || selected_kind == THEME_KIND_OLED;
}

// Set by an SD icon set (iconset.c); NULL keeps every theme on its own.
static theme_glyph_mode_fn_t icon_glyph_mode;
static theme_semantic_color_fn_t icon_semantic_color;

void theme_set_icon_sources(theme_glyph_mode_fn_t glyphs, theme_semantic_color_fn_t semantic) {
	icon_glyph_mode = glyphs;
	icon_semantic_color = semantic;
}

bool theme_custom_tokyo_layout(void) {
	return config_get_bool("ui", "custom_tokyo_layout", false);
}

void theme_set_custom_tokyo_layout(bool on) {
	config_set_bool("ui", "custom_tokyo_layout", on);
	config_save();
}

bool theme_original_layout(void) {
	return config_get_bool("ui", "original_layout", false);
}

void theme_set_original_layout(bool on) {
	config_set_bool("ui", "original_layout", on);
	config_save();
}

bool theme_uses_function_glyphs(void) {
	if (icon_glyph_mode && icon_glyph_mode()) {
		return true;
	}
	// Custom follows the Appearance switch; the presets carry their own.
	if (selected_kind == THEME_KIND_CUSTOM) {
		return theme_custom_tokyo_layout();
	}
	// Liquid Glass wears the same compact V1 layout as Tokyo Night -- the
	// horizontal icon-and-label cards, the home header and the live mini-player
	// -- with its glyphs drawn as iOS-style app badges (see glassicons.c).
	return selected_kind == THEME_KIND_TOKYO_NIGHT || selected_kind == THEME_KIND_AMBER_ON_BLACK ||
		   selected_kind == THEME_KIND_OLED || selected_kind == THEME_KIND_LIQUID_GLASS;
}

bool theme_uses_compact_layout(void) {
	return !theme_original_layout() && theme_uses_function_glyphs();
}

static theme_icon_art_fn_t icon_art_source;
void theme_set_icon_art_source(theme_icon_art_fn_t art) { icon_art_source = art; }
bool theme_icon_has_art(const lv_image_dsc_t *source) {
	return icon_art_source && icon_art_source(source);
}

// Draw a source at a fixed visible size, whatever resolution it arrives at.
//
// The built-in glyphs are 30-36 px; an SD set replaces the six Tokyo home
// glyphs with 3-4x artwork (see KEEP_RES_IDS in iconset.c), so anything that
// assumes "no scale needed" draws them four times too large. Every icon site
// that does not opt into a size should go through here instead of passing an
// absolute scale picked against the built-in's pixels.
//
// The box is the caller's to set; only the drawing changes size. drawn_px is
// clamped to the source so a small hand-made file is never enlarged.
void theme_icon_fit_scale(lv_obj_t *icon, const lv_image_dsc_t *source, int drawn_px) {
	if (!icon || !source) {
		return;
	}
	int max_side = LV_MAX((int)source->header.w, (int)source->header.h);
	if (max_side <= 0 || drawn_px <= 0) {
		return;
	}
	if (drawn_px > max_side) {
		drawn_px = max_side;
	}
	lv_image_set_inner_align(icon, LV_IMAGE_ALIGN_CENTER);
	lv_image_set_scale(icon, (uint32_t)(LV_SCALE_NONE * drawn_px / max_side));
}

lv_color_t theme_ink_on(lv_color_t fill) { return theme_color_is_light(fill) ? lv_color_black() : lv_color_white(); }

lv_color_t theme_on_accent(void) { return theme_ink_on(active->accent); }

theme_kind_t theme_get_kind(void) { return selected_kind; }

lv_color_t theme_semantic_color(theme_semantic_t role) {
	// An SD icon set's palette wins over every built-in mapping, monochrome
	// and Tokyo alike: it is the artwork on screen, and it brought its colours.
	if (icon_semantic_color) {
		lv_color_t from_set;
		if (icon_semantic_color(role, &from_set)) {
			return from_set;
		}
	}
	// Liquid Glass colours its app badges and status marks with the iOS system
	// palette (dark variant): a distinct hue per role, fixed rather than borrowed
	// from the accent, the way app icons keep their own colours under any tint.
	if (selected_kind == THEME_KIND_LIQUID_GLASS) {
		switch (role) {
		case THEME_SEMANTIC_BLUE:
			return lv_color_make(10, 132, 255);   // #0a84ff
		case THEME_SEMANTIC_CYAN:
			return lv_color_make(100, 210, 255);  // #64d2ff
		case THEME_SEMANTIC_PURPLE:
			return lv_color_make(191, 90, 242);   // #bf5af2
		case THEME_SEMANTIC_GREEN:
			return lv_color_make(48, 209, 88);    // #30d158
		case THEME_SEMANTIC_AMBER:
			return lv_color_make(255, 159, 10);   // #ff9f0a
		case THEME_SEMANTIC_RED:
			return lv_color_make(255, 69, 58);    // #ff453a
		case THEME_SEMANTIC_MUTED:
		default:
			return lv_color_make(142, 142, 147);  // #8e8e93
		}
	}
	if (role == THEME_SEMANTIC_MUTED) {
		// Monochrome and custom palettes use one accent for functional
		// glyphs; reserve their secondary tone for labels and surfaces.
		return (theme_is_monochrome() || selected_kind == THEME_KIND_CUSTOM) ? active->accent : active->text_secondary;
	}
	// Amber on Black and OLED are intentionally monochrome: blue, cyan,
	// purple, green, amber and red roles all resolve to the chosen accent.
	if (selected_kind != THEME_KIND_TOKYO_NIGHT) {
		return active->accent;
	}

	switch (role) {
	case THEME_SEMANTIC_BLUE:
		return active->accent;
	case THEME_SEMANTIC_CYAN:
		return lv_color_make(125, 207, 255); // #7dcfff
	case THEME_SEMANTIC_PURPLE:
		return lv_color_make(187, 154, 247); // #bb9af7
	case THEME_SEMANTIC_GREEN:
		return lv_color_make(158, 206, 106); // #9ece6a
	case THEME_SEMANTIC_AMBER:
		return lv_color_make(224, 175, 104); // #e0af68
	case THEME_SEMANTIC_RED:
		return lv_color_make(247, 118, 142); // #f7768e
	case THEME_SEMANTIC_MUTED:
	default:
		return active->text_secondary;
	}
}

// The file browser's folders are the one thing in the interface that does not
// wear a shared colour: Tokyo Night gives them its violet -- the hue its Now
// Playing deck already uses -- and nowhere else is it spent. Every other
// palette answers with the colour it has always used here, so outside Tokyo
// Night the page is unchanged.
//
// The names on the rows are not part of this: they read in the ordinary text
// colour, the same one the library lists write theirs in.
lv_color_t theme_browser_folder_color(void) {
	if (selected_kind == THEME_KIND_TOKYO_NIGHT) {
		return theme_semantic_color(THEME_SEMANTIC_PURPLE); // #bb9af7, the palette's violet
	}
	// Unchanged from before: the signal green a folder wears on the other
	// function-glyph palettes (their accent), and the plain text colour
	// everywhere else.
	return theme_uses_function_glyphs() ? theme_semantic_color(THEME_SEMANTIC_GREEN) : active->text_primary;
}

lv_color_t theme_player_chrome_color(theme_player_chrome_t role) {
	if (selected_kind == THEME_KIND_AMBER_ON_BLACK) {
		switch (role) {
		case THEME_PLAYER_CHROME_PRIMARY:
			return lv_color_make(255, 242, 207); // #fff2cf
		case THEME_PLAYER_CHROME_SECONDARY:
			return lv_color_make(243, 186, 92); // #f3ba5c
		case THEME_PLAYER_CHROME_MUTED:
			return lv_color_make(185, 116, 36); // #b97424
		case THEME_PLAYER_CHROME_PLAYBACK:
			return lv_color_make(156, 90, 13); // #9c5a0d
		case THEME_PLAYER_CHROME_PROGRESS_REST:
			return lv_color_make(104, 64, 18); // #684012
		case THEME_PLAYER_CHROME_CHEVRON:
			return lv_color_make(208, 139, 53); // #d08b35
		case THEME_PLAYER_CHROME_SHUFFLE_IDLE:
			return lv_color_make(114, 70, 19); // #724613
		case THEME_PLAYER_CHROME_OVERFLOW:
			return lv_color_make(189, 118, 38); // #bd7626
		}
	}

	// OLED takes the same roles in steps of grey: white for the type that
	// matters, the palette's grey for the second line, and the quiet controls
	// dimmed further. The playback glyph and the progress bar wear the accent,
	// which is white unless another one has been picked.
	if (selected_kind == THEME_KIND_OLED) {
		switch (role) {
		case THEME_PLAYER_CHROME_PRIMARY:
		case THEME_PLAYER_CHROME_CHEVRON:
			return active->text_primary;
		case THEME_PLAYER_CHROME_SECONDARY:
			return active->text_secondary;
		case THEME_PLAYER_CHROME_MUTED:
		case THEME_PLAYER_CHROME_OVERFLOW:
			return lv_color_make(136, 136, 136); // #888888
		case THEME_PLAYER_CHROME_PLAYBACK:
			return active->accent;
		case THEME_PLAYER_CHROME_PROGRESS_REST:
			return lv_color_make(48, 48, 48); // #303030
		case THEME_PLAYER_CHROME_SHUFFLE_IDLE:
			return lv_color_make(96, 96, 96); // #606060
		}
	}

	// Tokyo Night's Now Playing deck is drawn from three of its own hues:
	// the track name, the format line and the playback glyph wear the violet,
	// while the idle shuffle and the overflow button take the comment grey --
	// quiet controls, the way the palette uses #565f89 elsewhere. The artist
	// name, favourite star and skip glyphs ask for the cyan semantic role
	// themselves.
	if (selected_kind == THEME_KIND_TOKYO_NIGHT) {
		switch (role) {
		case THEME_PLAYER_CHROME_PRIMARY:
		case THEME_PLAYER_CHROME_SECONDARY:
		case THEME_PLAYER_CHROME_PLAYBACK:
			return lv_color_make(187, 154, 247); // #bb9af7
		case THEME_PLAYER_CHROME_SHUFFLE_IDLE:
		case THEME_PLAYER_CHROME_OVERFLOW:
			return lv_color_make(86, 95, 137); // #565f89
		default:
			break;
		}
	}

	switch (role) {
	case THEME_PLAYER_CHROME_PRIMARY:
	case THEME_PLAYER_CHROME_CHEVRON:
		return active->text_primary;
	case THEME_PLAYER_CHROME_SECONDARY:
	case THEME_PLAYER_CHROME_MUTED:
	case THEME_PLAYER_CHROME_PROGRESS_REST:
	case THEME_PLAYER_CHROME_SHUFFLE_IDLE:
	case THEME_PLAYER_CHROME_OVERFLOW:
		return active->text_secondary;
	case THEME_PLAYER_CHROME_PLAYBACK:
	default:
		return active->accent;
	}
}

void theme_set_dark(bool dark) { theme_set_kind(dark ? THEME_KIND_DARK : THEME_KIND_LIGHT); }

// Which palette the pages on screen were last walked for. See the note on
// theme_repaint(): the page on screen is walked at the moment of the change;
// the pages behind it are walked on first show.
static unsigned palette_generation = 1;

static struct screen_generation {
	lv_obj_t *screen;
	unsigned generation;
	uint32_t icon_fix; // serial of the last icon-geometry refit, 0 = never
} *screen_gens;
static int screen_gen_count;
static int screen_gen_capacity;

// Finds the entry for `screen`, creating it if missing. Defined just below
// the iconset refit section, which needs it.
static struct screen_generation *screen_entry(lv_obj_t *screen);

// --- SD icon-set geometry refit ------------------------------------------
// A set swaps the pixels behind a descriptor in place; for the descriptors it
// also re-measures (the home-tile ids, see KEEP_RES_IDS in iconset.c), an
// image built before the swap keeps its own copy of the old geometry and
// scale from lv_image_set_src()/set_scale() time -- and goes on drawing its
// pixels as a crop of the new, larger bitmap. On the panel that is a settings
// gear reduced to a white blob until the next boot.
//
// The refit below walks a screen (or one of the three layers), and for every
// image whose source is one of those descriptors re-runs what
// lv_image_set_src() does -- the object picks up the swapped geometry and its
// parent re-lays out if the box was content-sized -- then moves the scale so
// the drawn size stays exactly what it was. The drawing never changes size
// across a swap.
//
// Refit is idempotent, so each root remembers which serial of the swap list
// it was last refit for and only walks once per swap; screens nobody has
// shown yet are caught on their first show (theme_notify_screen_shown).
#define ICONSET_CHANGED_MAX 512
static const lv_image_dsc_t *iconset_changed[ICONSET_CHANGED_MAX];
static int iconset_changed_count;
static uint32_t iconset_fix_serial = 1;
static uint32_t iconset_layer_fix[3]; // top, bottom, sys

static bool iconset_changed_has(const lv_image_dsc_t *dsc) {
	for (int i = 0; i < iconset_changed_count; i++) {
		if (iconset_changed[i] == dsc) {
			return true;
		}
	}
	return false;
}

static void iconset_refit_image(lv_obj_t *obj) {
	lv_image_t *img = (lv_image_t *)obj;
	const void *src = img->src;
	if (!iconset_changed_has(src)) {
		return;
	}
	// What the image looks like right now, before the geometry moves.
	int32_t old_w = img->w, old_h = img->h;
	uint32_t old_sx = img->scale_x, old_sy = img->scale_y;
	int32_t old_box_w = lv_obj_get_width(obj), old_box_h = lv_obj_get_height(obj);
	bool content_w = lv_obj_get_style_width(obj, LV_PART_MAIN) == LV_SIZE_CONTENT;
	bool content_h = lv_obj_get_style_height(obj, LV_PART_MAIN) == LV_SIZE_CONTENT;
	// An image built but never laid out (a page constructed at startup and not
	// shown yet) has no coordinates; its content box was the source box.
	if (content_w && old_box_w <= 0) {
		old_box_w = old_w;
	}
	if (content_h && old_box_h <= 0) {
		old_box_h = old_h;
	}
	lv_image_set_src(obj, src); // img->w/h now match the swapped descriptor
	img = (lv_image_t *)obj;
	// A content-sized axis grows with the swapped bitmap (LV_EVENT_GET_SELF_SIZE
	// answers img->w/h): the swapped-in 4x artwork would push every row and tile
	// the image sits on outward. Pin that axis to the box the layout was built
	// around; the drawing itself is re-fitted below. A fixed or percentage axis
	// is left alone. LV_SIZE_CONTENT is read before set_src cannot race the
	// layout, so it is taken here, from the style, not from the stale coords.
	if (content_w && old_box_w > 0) {
		lv_obj_set_width(obj, old_box_w);
	}
	if (content_h && old_box_h > 0) {
		lv_obj_set_height(obj, old_box_h);
	}
	// The aligns that transform the image (stretch/tile/contain/cover) derive
	// their own scale from the box; lv_image_set_scale_*() refuses to touch
	// them, and they re-fit themselves on the set_src above.
	if (img->align <= _LV_IMAGE_ALIGN_AUTO_TRANSFORM) {
		int32_t new_w = img->w > 0 ? img->w : 1;
		int32_t new_h = img->h > 0 ? img->h : 1;
		int64_t drawn_w = (int64_t)old_w * old_sx / LV_SCALE_NONE;
		int64_t drawn_h = (int64_t)old_h * old_sy / LV_SCALE_NONE;
		int64_t nsx = drawn_w > 0 ? LV_SCALE_NONE * drawn_w / new_w : 1;
		int64_t nsy = drawn_h > 0 ? LV_SCALE_NONE * drawn_h / new_h : 1;
		if (nsx < 1) {
			nsx = 1;
		}
		if (nsy < 1) {
			nsy = 1;
		}
		lv_image_set_scale_x(obj, (uint32_t)nsx);
		lv_image_set_scale_y(obj, (uint32_t)nsy);
	}
}

static void iconset_refit_children(lv_obj_t *obj) {
	int32_t n = lv_obj_get_child_cnt(obj);
	for (int32_t i = 0; i < n; i++) {
		lv_obj_t *child = lv_obj_get_child(obj, i);
		if (!child) {
			continue;
		}
		if (lv_obj_check_type(child, &lv_image_class)) {
			iconset_refit_image(child);
		}
		iconset_refit_children(child);
	}
}

// The slot tracking this root's refit state, for the layers and for every
// screen that has been walked once. NULL when the root is something else.
static uint32_t *iconset_fix_slot(lv_obj_t *root) {
	if (root == lv_layer_top()) {
		return &iconset_layer_fix[0];
	}
	if (root == lv_layer_bottom()) {
		return &iconset_layer_fix[1];
	}
	if (root == lv_layer_sys()) {
		return &iconset_layer_fix[2];
	}
	struct screen_generation *entry = screen_entry(root);
	return entry ? &entry->icon_fix : NULL;
}

static bool iconset_fix_pending(lv_obj_t *root) {
	if (iconset_changed_count == 0 || !root) {
		return false;
	}
	uint32_t *slot = iconset_fix_slot(root);
	if (!slot) {
		return false; // not a screen this tracks, and not a layer
	}
	return *slot != iconset_fix_serial;
}

static void iconset_refit_root(lv_obj_t *root) {
	if (iconset_changed_count == 0 || !root) {
		return;
	}
	uint32_t *slot = iconset_fix_slot(root);
	if (!slot || *slot == iconset_fix_serial) {
		return;
	}
	iconset_refit_children(root);
	*slot = iconset_fix_serial;
}

// What iconset.c calls once a swap has been committed (and again on unload
// putting the built-ins back), with the descriptors whose geometry moved.
void theme_iconset_geometry_changed(const lv_image_dsc_t *const *dscs, int count) {
	if (!dscs || count <= 0) {
		return;
	}
	for (int i = 0; i < count; i++) {
		const lv_image_dsc_t *dsc = dscs[i];
		if (dsc && !iconset_changed_has(dsc)) {
			if (iconset_changed_count < ICONSET_CHANGED_MAX) {
				iconset_changed[iconset_changed_count++] = dsc;
			}
		}
	}
	iconset_fix_serial++;
	// The page in front of the user catches up now; the ones behind on first
	// show (theme_notify_screen_shown).
	iconset_refit_root(lv_screen_active());
	iconset_refit_root(lv_layer_top());
	iconset_refit_root(lv_layer_sys());
	iconset_refit_root(lv_layer_bottom());
}

// Finds the entry for `screen`, creating it if missing. Creation marks the
// screen as needing no palette walk (it was built against current styles) but
// as needing a refit -- a screen this has never seen may hold images built
// against an old descriptor.
static struct screen_generation *screen_entry(lv_obj_t *screen) {
	for (int i = 0; i < screen_gen_count; i++) {
		if (screen_gens[i].screen == screen) {
			return &screen_gens[i];
		}
	}
	if (screen_gen_count == screen_gen_capacity) {
		int wanted = screen_gen_capacity ? screen_gen_capacity * 2 : 32;
		struct screen_generation *grown = realloc(screen_gens, (size_t)wanted * sizeof(*grown));
		if (!grown) {
			return NULL;
		}
		screen_gens = grown;
		screen_gen_capacity = wanted;
	}
	screen_gens[screen_gen_count].screen = screen;
	screen_gens[screen_gen_count].generation = palette_generation;
	screen_gens[screen_gen_count].icon_fix = 0;
	screen_gen_count++;
	return &screen_gens[screen_gen_count - 1];
}

// True when `screen` still carries an older palette than the one in force, and
// records it as walked for this one. A screen this has never seen is taken as
// current: it was built from the styles as they stand.
//
// An allocation that fails costs a walk per page change rather than a page
// with the wrong colours, which is why the failure is silent here.
static bool screen_is_stale(lv_obj_t *screen) {
	struct screen_generation *entry = screen_entry(screen);
	if (!entry) {
		return true; // an allocation failure walks the page again rather than mispaint it
	}
	if (entry->generation == palette_generation) {
		return false;
	}
	entry->generation = palette_generation;
	return true;
}

// One tree, refreshed against the styles it carries. LV_STYLE_PROP_ANY takes
// the object's own properties and recurses into its children. A pending
// icon-geometry refit rides along: the walk is tree-shaped either way.
static void refresh_tree(lv_obj_t *obj) {
	if (obj) {
		iconset_refit_root(obj);
		lv_obj_refresh_style(obj, LV_PART_ANY, LV_STYLE_PROP_ANY);
	}
}

void theme_notify_screen_shown(lv_obj_t *screen) {
	// A screen that was hidden when the icon set changed catches up here,
	// before its first draw under the new geometry.
	if (screen && (screen_is_stale(screen) || iconset_fix_pending(screen))) {
		refresh_tree(screen);
	}
}

// Repaints after a palette change: the page on screen and the three layers the
// status bar, the player sheet and the popups live on, then the callbacks,
// which catch what cannot be expressed as a shared style -- an icon recoloured
// at runtime, the blurred artwork behind the controls. Those run for every
// page, on screen or not, and cost about as much as one frame in total.
static void refresh_all(void) {
	palette_generation++;

	lv_obj_t *screen = lv_screen_active();
	screen_is_stale(screen);
	refresh_tree(screen);
	refresh_tree(lv_layer_top());
	refresh_tree(lv_layer_sys());
	refresh_tree(lv_layer_bottom());

	for (int i = 0; i < refresh_cb_count; i++) {
		refresh_cbs[i]();
	}
}

// What an SD icon set calls after swapping the glyphs behind the styles: the
// same repaint a palette change gets, so the new pixels land on screen now
// rather than at the next navigation.
void theme_repaint(void) { refresh_all(); }

static const char *theme_config_value(theme_kind_t kind) {
	switch (kind) {
	case THEME_KIND_LIGHT:
		return "light";
	case THEME_KIND_TOKYO_NIGHT:
		return "tokyo-night";
	case THEME_KIND_AMBER_ON_BLACK:
		return "amber-on-black";
	case THEME_KIND_OLED:
		return "oled";
	case THEME_KIND_LIQUID_GLASS:
		return "liquid-glass";
	case THEME_KIND_CUSTOM:
		return "custom";
	case THEME_KIND_DARK:
	default:
		return "dark";
	}
}

bool theme_select_custom_file(const char *name) {
	char names[24][256];
	int count = theme_custom_files(names, 24);
	bool found = false;
	for (int i = 0; i < count; i++) if (name && strcmp(names[i], name) == 0) found = true;
	if (!found) return false;
	theme_palette_t next;
	if (!load_custom_file(name, &next)) return false;
	snprintf(custom_file, sizeof(custom_file), "%s", name);
	config_set("ui", "theme_file", custom_file);
	config_save();
	return theme_reload_custom();
}

bool theme_reload_custom(void) {
	theme_palette_t next;
	if (!load_custom(&next)) return false;
	custom_accent = next.accent;
	palette_custom = next;
	palette_custom.accent = accent_index == -1 ? custom_accent_color
						  : (accent_index == 0 ? custom_accent : ACCENT_COLORS[accent_index]);
	if (selected_kind == THEME_KIND_CUSTOM) {
		rebuild_active();
		apply_palette();
		refresh_all();
	}
	return true;
}

void theme_set_kind(theme_kind_t kind) {
	if (kind < THEME_KIND_DARK || kind > THEME_KIND_CUSTOM) {
		return;
	}
	if (kind == THEME_KIND_CUSTOM && !theme_reload_custom()) {
		return;
	}
	if (selected_kind == kind) {
		return;
	}

	selected_kind = kind;
	if (accent_index == -1) {
		palette_tokyo.accent = custom_accent_color;
		palette_amber.accent = custom_accent_color;
		palette_oled.accent = custom_accent_color;
		palette_glass.accent = custom_accent_color;
		palette_custom.accent = custom_accent_color;
	} else {
		palette_tokyo.accent = accent_index == 0 ? default_accent(THEME_KIND_TOKYO_NIGHT) : ACCENT_COLORS[accent_index];
		palette_amber.accent = accent_index == 0 ? default_accent(THEME_KIND_AMBER_ON_BLACK) : ACCENT_COLORS[accent_index];
		palette_oled.accent = accent_index == 0 ? default_accent(THEME_KIND_OLED) : ACCENT_COLORS[accent_index];
		palette_glass.accent = accent_index == 0 ? default_accent(THEME_KIND_LIQUID_GLASS) : ACCENT_COLORS[accent_index];
		palette_custom.accent = accent_index == 0 ? custom_accent : ACCENT_COLORS[accent_index];
	}
	rebuild_active();
	apply_palette();

	// Keep the new string key and the old boolean in step: older builds still
	// read `dark_theme`, while new builds can distinguish the named palettes.
	config_set("ui", "theme", theme_config_value(kind));
	config_set_bool("ui", "dark_theme", active->dark);
	config_save();

	// The boot script understands only light and dark; the added palettes use
	// the dark image and marker.
	bootlogo_set(theme_boot_screen(), active->dark);
	refresh_all();
}

void theme_toggle(void) { theme_set_kind(active->dark ? THEME_KIND_LIGHT : THEME_KIND_DARK); }

void theme_set_accent(int index) {
	if (index < 0 || index >= THEME_ACCENT_COUNT) {
		index = 0;
	}
	accent_index = index;
	palette_dark.accent = ACCENT_COLORS[index];
	palette_light.accent = ACCENT_COLORS[index];
	palette_tokyo.accent = index == 0 ? default_accent(THEME_KIND_TOKYO_NIGHT) : ACCENT_COLORS[index];
	palette_amber.accent = index == 0 ? default_accent(THEME_KIND_AMBER_ON_BLACK) : ACCENT_COLORS[index];
	palette_oled.accent = index == 0 ? default_accent(THEME_KIND_OLED) : ACCENT_COLORS[index];
	palette_glass.accent = index == 0 ? default_accent(THEME_KIND_LIQUID_GLASS) : ACCENT_COLORS[index];
	palette_custom.accent = index == 0 ? custom_accent : ACCENT_COLORS[index];
	rebuild_active(); // the tint is drawn from the accent, so it moves with it
	apply_palette();

	config_set_int("ui", "accent", index);
	config_save();

	refresh_all();
}

bool theme_has_custom_accent(void) { return accent_index == -1; }

lv_color_t theme_get_custom_accent(void) { return custom_accent_color; }

void theme_set_custom_accent(lv_color_t color) {
	accent_index = -1;
	custom_accent_color = color;
	palette_dark.accent = color;
	palette_light.accent = color;
	palette_tokyo.accent = color;
	palette_amber.accent = color;
	palette_oled.accent = color;
	palette_glass.accent = color;
	palette_custom.accent = color;
	rebuild_active();
	apply_palette();

	int rgb = ((int)color.red << 16) | ((int)color.green << 8) | (int)color.blue;
	config_set_int("ui", "accent", -1);
	config_set_int("ui", "accent_custom", rgb);
	config_save();

	refresh_all();
}

bool theme_dynamic_tint(void) { return dynamic_tint; }

void theme_set_dynamic_tint(bool on) {
	if (dynamic_tint == on) {
		return;
	}
	dynamic_tint = on;
	rebuild_active();
	apply_palette();

	config_set_bool("ui", "dynamic_tint", on);
	config_save();

	refresh_all();
}

bool theme_glass_borders_hidden(void) { return glass_hide_borders; }

void theme_set_glass_borders_hidden(bool on) {
	if (glass_hide_borders == on) {
		return;
	}
	glass_hide_borders = on;
	// The shared rim styles repaint from here; the pages that hand-set their
	// rims (panes, dialogs, the volume pill, the picker) re-apply them from
	// their own refresh callbacks, which refresh_all() runs next.
	apply_palette();

	config_set_bool("ui", "glass_hide_borders", on);
	config_save();

	refresh_all();
}
