/* SD icon sets: a set loads, swaps the pixels behind the built-in glyphs in
 * place, colours its roles from palette.ini, and puts everything back on
 * unload. The folders are written here -- no card, no reader, one solid red
 * PNG standing in for the artwork (any <id>.png would do; the loader only
 * knows ids from icons.h).
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "lvgl/lvgl.h"

#include "src/gui/shell/iconset.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/theme.h"

/* LVGL's configured default font is one of the player's own faces. */
lv_font_t font_ui_14, font_ui_16;

/* The display the refit walks. DIRECT mode into a plain framebuffer, like
 * the panel is driven. */
#define W 240
#define H 320
static uint32_t framebuffer[W * H];

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
	(void)area;
	(void)px_map;
	lv_display_flush_ready(disp);
}

/* A 64x64 solid red PNG. The loader keeps the PNG's resolution for the
 * home-tile ids (icon_music2 is one) and descriptor as-is for the rest, so
 * the swap for icon_music2 comes out at 64x64 and everything else at the
 * built-in size. */
static const unsigned char red_png[] = {
	0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
	0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00, 0x00, 0x40,
	0x08, 0x06, 0x00, 0x00, 0x00, 0xaa, 0x69, 0x71, 0xde, 0x00, 0x00, 0x00,
	0x95, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0xed, 0xd0, 0x41, 0x11, 0x00,
	0x20, 0x0c, 0xc0, 0xb0, 0x81, 0x7f, 0xcf, 0x43, 0x46, 0x1e, 0x34, 0x0a,
	0x7a, 0x3d, 0x3b, 0xb3, 0xf3, 0xb1, 0xab, 0x03, 0xb4, 0x06, 0xe8, 0x00,
	0xad, 0x01, 0x3a, 0x40, 0x6b, 0x80, 0x0e, 0xd0, 0x1a, 0xa0, 0x03, 0xb4,
	0x06, 0xe8, 0x00, 0xad, 0x01, 0x3a, 0x40, 0x6b, 0x80, 0x0e, 0xd0, 0x1a,
	0xa0, 0x03, 0xb4, 0x06, 0xe8, 0x00, 0xad, 0x01, 0x3a, 0x40, 0x6b, 0x80,
	0x0e, 0xd0, 0x1a, 0xa0, 0x03, 0xb4, 0x06, 0xe8, 0x00, 0xad, 0x01, 0x3a,
	0x40, 0x6b, 0x80, 0x0e, 0xd0, 0x1a, 0xa0, 0x03, 0xb4, 0x06, 0xe8, 0x00,
	0xad, 0x01, 0x3a, 0x40, 0x6b, 0x80, 0x0e, 0xd0, 0x1a, 0xa0, 0x03, 0xb4,
	0x06, 0xe8, 0x00, 0xad, 0x01, 0x3a, 0x40, 0x6b, 0x80, 0x0e, 0xd0, 0x1a,
	0xa0, 0x03, 0xb4, 0x06, 0xe8, 0x00, 0xad, 0x01, 0x3a, 0x40, 0x6b, 0x80,
	0x0e, 0xd0, 0x1a, 0xa0, 0x03, 0xb4, 0x06, 0xe8, 0x00, 0xad, 0x01, 0x3a,
	0x40, 0x6b, 0x80, 0x0e, 0xd0, 0x1e, 0x53, 0x35, 0x02, 0x7e, 0xe0, 0xd9,
	0x51, 0x46, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42,
	0x60, 0x82,
};

static void write_file(const char *path, const void *data, size_t size) {
	FILE *f = fopen(path, "wb");
	assert(f);
	assert(fwrite(data, 1, size, f) == size);
	assert(fclose(f) == 0);
}

int main(void) {
	lv_init();
	lv_display_t *disp = lv_display_create(W, H);
	lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
	lv_display_set_buffers(disp, framebuffer, NULL, sizeof(framebuffer), LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(disp, flush_cb);

	char root[] = "/tmp/sonix-iconset-XXXXXX";
	assert(mkdtemp(root));
	iconset_set_card_root(root);

	// What iconset_init() publishes to the theme.
	theme_set_icon_sources(iconset_active, iconset_semantic_color);

	assert(!iconset_active());
	assert(strcmp(iconset_active_name(), "") == 0);
	assert(iconset_choices(NULL, 0) == 0);

	const void *music_before = icon_music2.data;
	uint32_t music_before_size = icon_music2.data_size;
	const lv_image_header_t header_before = icon_music2.header;
	const void *play_before = icon_play.data;

	// A set that isn't there changes nothing.
	assert(!iconset_select("missing"));
	assert(!iconset_active());

	char icons_dir[300];
	snprintf(icons_dir, sizeof(icons_dir), "%s/Icons", root);
	assert(mkdir(icons_dir, 0700) == 0);
	char set_dir[320];
	snprintf(set_dir, sizeof(set_dir), "%s/demo", icons_dir);
	assert(mkdir(set_dir, 0700) == 0);

	char path[340];
	snprintf(path, sizeof(path), "%s/music2.png", set_dir);
	write_file(path, red_png, sizeof(red_png));
	snprintf(path, sizeof(path), "%s/palette.ini", set_dir);
	write_file(path, "green = #00ff00\n", 16);

	const char *names[4];
	int choices = iconset_choices(names, 4);
	assert(choices == 1);
	assert(strcmp(names[0], "demo") == 0);

	// Loading swaps the pixels behind icon_music2 in place; icon_play, which
	// the set doesn't ship, keeps its built-in bitmap.
	assert(iconset_select("demo"));
	assert(iconset_active());
	assert(strcmp(iconset_active_name(), "demo") == 0);
	assert(icon_music2.data != music_before);
	assert(icon_music2.data_size == icon_music2.header.w * icon_music2.header.h * 4);
	// The home-tile art keeps the set's resolution, not the 32 px built-in's.
	assert(icon_music2.header.w == 64 && icon_music2.header.h == 64);
	const unsigned char *px = icon_music2.data;
	assert(px[0] == 0 && px[1] == 0 && px[2] == 255 && px[3] == 255); // BGRA red
	assert(icon_play.data == play_before);
	// The built-in bitmap keeps its own geometry; only the swap changed.
	assert(music_before_size == header_before.w * header_before.h * 4);

	// The theme answers in the set's colours now, in its own glyph mode.
	assert(theme_uses_function_glyphs());
	lv_color_t green;
	assert(iconset_semantic_color(THEME_SEMANTIC_GREEN, &green));
	assert(lv_color_eq(green, lv_color_make(0, 255, 0)));
	assert(lv_color_eq(theme_semantic_color(THEME_SEMANTIC_GREEN), lv_color_make(0, 255, 0)));
	// A role the palette doesn't define falls back to the theme's own colour.
	lv_color_t blue;
	assert(!iconset_semantic_color(THEME_SEMANTIC_BLUE, &blue));
	assert(lv_color_eq(theme_semantic_color(THEME_SEMANTIC_BLUE), theme()->accent));

	// A folder with no icons the firmware knows is a failed load, and the
	// loaded set stays loaded.
	char empty_dir[340];
	snprintf(empty_dir, sizeof(empty_dir), "%s/empty", icons_dir);
	assert(mkdir(empty_dir, 0700) == 0);
	assert(!iconset_select("empty"));
	assert(iconset_active());
	assert(strcmp(iconset_active_name(), "demo") == 0);

	// Unloading puts the built-ins back, byte for byte and pixel for pixel.
	assert(iconset_select(""));
	assert(!iconset_active());
	assert(icon_music2.data == music_before);
	assert(icon_music2.data_size == music_before_size);
	assert(icon_music2.header.w == header_before.w && icon_music2.header.h == header_before.h &&
		   icon_music2.header.stride == header_before.stride);
	assert(!theme_uses_function_glyphs());
	assert(lv_color_eq(theme_semantic_color(THEME_SEMANTIC_GREEN), theme()->accent));

	// And a set can be loaded again after that.
	assert(iconset_select("demo"));
	assert(iconset_active());
	assert(icon_music2.data != music_before);
	assert(icon_music2.header.w == 64 && icon_music2.header.h == 64);
	assert(iconset_select(""));
	assert(icon_music2.header.w == header_before.w);

	/* The refit: an image already on screen, built against the built-in
	 * geometry, gets put on the set's geometry when the set loads -- and back
	 * again on unload -- with the size it drew kept. */
	lv_obj_t *screen = lv_screen_active();
	lv_obj_t *img = lv_image_create(screen); // content-sized, like every theme_icon_fit_scale caller
	lv_image_set_src(img, &icon_music2);
	theme_icon_fit_scale(img, &icon_music2, 20); // built-in 32 px source, 20 px drawn
	lv_obj_update_layout(screen);
	assert(lv_obj_get_width(img) == 32 && lv_obj_get_height(img) == 32);
	assert(lv_image_get_scale(img) == LV_SCALE_NONE * 20 / 32);

	assert(iconset_select("demo")); // icon_music2 comes in at the PNG's 64 x 64
	lv_obj_update_layout(screen);
	// The object keeps the box the layout was built around...
	assert(lv_obj_get_width(img) == 32 && lv_obj_get_height(img) == 32);
	// ...the descriptor carries the set's pixels at the set's resolution...
	assert(lv_image_get_src_width(img) == 64 && lv_image_get_src_height(img) == 64);
	// ...and the scale is re-derived so it still draws 20 px.
	assert(lv_image_get_scale(img) == LV_SCALE_NONE * 20 / 64);

	assert(iconset_select("")); // and back
	lv_obj_update_layout(screen);
	assert(lv_obj_get_width(img) == 32 && lv_obj_get_height(img) == 32);
	assert(lv_image_get_src_width(img) == 32 && lv_image_get_src_height(img) == 32);
	assert(lv_image_get_scale(img) == LV_SCALE_NONE * 20 / 32);

	/* A stretch-aligned image re-fits itself from its own box; the refit must
	 * not fight it. */
	lv_obj_t *stretched = lv_image_create(screen);
	lv_obj_set_size(stretched, 48, 48);
	lv_image_set_src(stretched, &icon_music2);
	lv_image_set_inner_align(stretched, LV_IMAGE_ALIGN_STRETCH);
	lv_obj_update_layout(screen);
	int32_t stretch_scale_builtin = lv_image_get_scale(stretched);
	assert(iconset_select("demo"));
	lv_obj_update_layout(screen);
	assert(lv_obj_get_width(stretched) == 48 && lv_obj_get_height(stretched) == 48);
	assert(lv_image_get_scale(stretched) == LV_SCALE_NONE * 48 / 64);
	assert(stretch_scale_builtin == LV_SCALE_NONE * 48 / 32); // stretch derived it from the built-in 32 px source
	assert(iconset_select(""));

	/* Built and swapped before its first layout: no coordinates exist at
	 * refit time, so the content box falls back to the source box (32) --
	 * not the swapped-in 64. */
	lv_obj_t *late = lv_image_create(screen);
	lv_image_set_src(late, &icon_music2);
	theme_icon_fit_scale(late, &icon_music2, 20);
	assert(iconset_select("demo"));
	lv_obj_update_layout(screen);
	assert(lv_obj_get_width(late) == 32 && lv_obj_get_height(late) == 32);
	assert(lv_image_get_scale(late) == LV_SCALE_NONE * 20 / 64);
	assert(iconset_select(""));
	lv_obj_update_layout(screen);
	assert(lv_obj_get_width(late) == 32 && lv_obj_get_height(late) == 32);
	assert(lv_image_get_scale(late) == LV_SCALE_NONE * 20 / 32);

	printf("PASS iconset swap, palette, restore and geometry refit\n");
	return 0;
}
