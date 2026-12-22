/*
 * Headless layout checks for the library search page (search.c) on the
 * TempoTec V1 240x320 panel:
 * - the compact header: the field at 44 px with its line centred, the three
 *   category pills at 44 px wearing their glyph and count instead of labels
 *   a 240-px panel could only ever cut short ("Alb..."), each glyph drawn to
 *   its own artwork so the three read as one size,
 * - the results viewport left below it: at least two whole rows, where the
 *   old 76-px rows under the old header held barely one and a half,
 * - the rows at the library lists' geometry (44 px tall, pitch 49),
 * - the pills switching categories and repainting to the accent,
 * - the play and shuffle buttons in the title row: there only while there is a
 *   list to play, clear of the title and of each other, and each queueing the
 *   list on screen,
 * - which list a search opens on, an artist's name being the exception.
 *
 * SONIX_SEARCH_SNAPSHOTS=<prefix> also writes <prefix>-<tag>.ppm for each
 * state, the way the album grid and charging tests do.
 */

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/library/search.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/coverloader.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/musicsettings.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/library/library.h"
#include "src/system/library/playlists.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"

#define W 240
#define H 320
#define PADDING 6

/*
 * The page's geometry as search.c builds it. These are the numbers the
 * assertions below pin: changing them in search.c has to change them here
 * too, which is the point -- a header that grows back or a row that swells
 * again fails here rather than on the panel.
 */
#define FIELD_H 44
#define HEADER_GAP 8
#define PILLS_H 44
#define ROW_H 44
#define ROW_PITCH 49 // 44 + the library lists' 5-px gap
#define RESULTS_PAD_BOTTOM 12
// The pill glyphs, box for box, as search.c draws them: every glyph's ink
// lands twenty-one pixels tall -- the disc's height -- so the three read as
// one size and none grows past the middle one.
static const int PILL_BOX[3] = {24, 24, 26};
// The ink-centring nudges search.c applies, per glyph.
static const int PILL_OFF[3][2] = {{1, 0}, {0, 0}, {0, 0}};

static uint32_t framebuffer[W * H];

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
	(void)area;
	(void)px_map;
	lv_display_flush_ready(disp);
}

/* ---- fonts --------------------------------------------------------------- */

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32, font_ui_36_bold, font_ui_64_bold, font_ui_72;

static void init_fonts(void) {
	lv_font_t *all[] = {&font_ui_14, &font_ui_16, &font_ui_18, &font_ui_20, &font_ui_20_bold,
						&font_ui_22, &font_ui_22_bold, &font_ui_24, &font_ui_24_bold, &font_ui_26,
						&font_ui_28, &font_ui_32, &font_ui_36_bold, &font_ui_64_bold, &font_ui_72};
	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		*all[i] = lv_font_montserrat_14;
	}
	// The two lines of a row sit a step apart, so the pair is told apart.
	font_ui_18 = lv_font_montserrat_16;
	font_ui_20 = font_ui_22 = font_ui_24 = lv_font_montserrat_16;
}

void fonts_register_change(void (*cb)(void)) { (void)cb; }
int fonts_text_size(void) { return FONTS_TEXT_NORMAL; }

/* ---- shell stubs --------------------------------------------------------- */

void bootlogo_set(int choice, bool dark) { (void)choice; (void)dark; }
bool bootpic_present(void) { return false; }

bool player_sheet_drag_active(void) { return false; }
void player_sheet_attach_drag(lv_obj_t *obj, bool opening) { (void)obj; (void)opening; }
void player_play_file(const char *filepath) { (void)filepath; }
void player_refresh_now_playing(void) {}
lv_obj_t *player_screen = NULL;

bool switcher_back_drag_active(void) { return false; }
void switcher_attach_back_gesture(lv_obj_t *screen) { (void)screen; }
void switcher_mark_fresh_start(lv_obj_t *screen) { (void)screen; }
void switch_screen(lv_obj_t *target) {
	if (target) {
		lv_screen_load(target);
	}
}

void geniusui_start(const char *seed_path) { (void)seed_path; }
void playlistpage_add_track(const char *track_path) { (void)track_path; }
void gui_notify_no_card(void) {}
void gui_notify_popup(const char *text) { (void)text; }
bool gui_obj_alive(const lv_obj_t *obj) { return obj != NULL; }
void toast_success(const char *text) { (void)text; }

void coverloader_request(int slot, const char *path, int size) { (void)slot; (void)path; (void)size; }
void coverloader_release(int slot) { (void)slot; }
bool coverloader_take(int slot, cover_image_t *out, bool *finished) {
	(void)slot;
	(void)out;
	if (finished) {
		*finished = true; // this card's files carry no art the test reads
	}
	return false;
}
void cover_free(cover_image_t *img) { (void)img; }

void device_state_queue_changed(void) {}

bool playlist_insert_next(const char *path) { (void)path; return false; }
int playlists_for_each(playlists_name_cb_t cb, void *user) {
	(void)cb;
	(void)user;
	return 0;
}
bool playlists_has_track(const char *name, const char *track_path) {
	(void)name;
	(void)track_path;
	return false;
}
bool playlists_remove_track(const char *name, const char *track_path) {
	(void)name;
	(void)track_path;
	return false;
}

/* ---- fake library --------------------------------------------------------
 * The counts the photo of the real panel showed for "hug": eleven tracks,
 * one album, one artist. The query is not matched -- every open answers
 * with these three lists, which is all the page asks of the index.
 */

struct library_index {
	library_list_t kind;
	library_filter_t filter;
	library_order_t order;
	char value[64];
	int count;
};

#define TRACK_COUNT 11
// What the one album and the one artist come to as tracks.
#define ALBUM_TRACKS 9
#define ARTIST_TRACKS 40

static const char *const TRACK_TITLES[TRACK_COUNT] = {
	"Thug's Mansion", "Thugger Interlude", "Hugged Out",	 "Hugs & Kisses",  "Thugz Mansion",
	"Huggy Bear",	   "Love Hugs",		  "Hug Life",		 "Hug the Mic",	   "Warm Hugs",
	"Group Hug",
};

static const char *const TRACK_ARTISTS[TRACK_COUNT] = {
	"Tha God Fahim", "Boldy James", "Mach-Hommy", "Westside Gunn", "Conway the Machine",
	"Roc Marciano",	 "Knowledge the Pirate", "Your Old Droog", "Armand Hammer", "Freddie Gibbs",
	"Meyhem Lauren",
};

#define ALBUM_COUNT 1
#define ARTIST_COUNT 1

bool library_is_open(void) { return true; }

static bool library_emptied; // a scan that took every track away
static bool library_moved;	 // the handles out there are from before a scan
static int handles;			 // handles open, for the ones a press must not leak

library_index_t *library_index_open(library_list_t kind, library_filter_t filter, const char *value,
									library_order_t order, bool desc) {
	assert(!desc);
	library_index_t *ix = calloc(1, sizeof(*ix));
	handles++;
	ix->kind = kind;
	ix->filter = filter;
	ix->order = order;
	snprintf(ix->value, sizeof(ix->value), "%s", value);
	switch (filter) {
	case LIBRARY_FILTER_SEARCH_ALBUMS:
		assert(kind == LIBRARY_LIST_TRACKS);
		ix->count = ALBUM_TRACKS;
		break;
	case LIBRARY_FILTER_SEARCH_ARTISTS:
		assert(kind == LIBRARY_LIST_TRACKS);
		ix->count = ARTIST_TRACKS;
		break;
	default:
		assert(filter == LIBRARY_FILTER_SEARCH);
		ix->count =
			kind == LIBRARY_LIST_TRACKS ? TRACK_COUNT : (kind == LIBRARY_LIST_ALBUMS ? ALBUM_COUNT : ARTIST_COUNT);
		break;
	}
	if (library_emptied) {
		ix->count = 0;
	}
	return ix;
}

void library_index_close(library_index_t *ix) {
	handles -= ix != NULL;
	free(ix);
}
int library_index_count(const library_index_t *ix) { return ix ? ix->count : 0; }
bool library_index_stale(const library_index_t *ix) { (void)ix; return library_moved; }

// "hugo" is the one artist's whole name; "hug" is only a piece of it.
bool library_is_artist(const char *name) { return strcmp(name, "hugo") == 0; }

library_index_t *library_index_clone(const library_index_t *ix) {
	library_index_t *c = calloc(1, sizeof(*c));
	handles++;
	if (ix) {
		*c = *ix;
	}
	return c;
}

int library_index_window(const library_index_t *ix, int offset, int count, library_row_cb cb, void *user) {
	int total = library_index_count(ix);
	int n = 0;
	for (int i = offset; i < total && n < count; i++, n++) {
		const char *name = "";
		const char *path = "";
		const char *artist = "";
		if (ix->kind == LIBRARY_LIST_TRACKS) {
			name = TRACK_TITLES[i];
			artist = TRACK_ARTISTS[i];
			char track_path[64];
			snprintf(track_path, sizeof(track_path), "/music/hug/%02d.flac", i + 1);
			if (!cb(name, track_path, artist, user)) {
				break;
			}
			continue;
		}
		if (ix->kind == LIBRARY_LIST_ALBUMS) {
			name = "Hug Life";
			path = "/music/huglife/01.flac";
			artist = "Tha God Fahim";
		} else {
			name = "Hugo";
		}
		if (!cb(name, path, artist, user)) {
			break;
		}
	}
	return n;
}

void library_album_title(const char *value, char *out, size_t size) {
	snprintf(out, size, "%s", value ? value : "");
}

/* ---- the queue: what a press handed over, and in which mode --------------- */

static bool endless_shuffle;
bool musicsettings_endless_shuffle(void) { return endless_shuffle; }

static playback_mode_t mode = PLAYBACK_MODE_REPEAT_ALL;
void playlist_set_mode(playback_mode_t new_mode) { mode = new_mode; }

static struct {
	int count; // how many queues have been started
	struct library_index ix;
	int start;
	playback_mode_t mode; // as it stood when the queue was dealt
} played;

bool device_state_play_index(library_index_t *ix, int start_index) {
	assert(ix && start_index >= 0 && start_index < ix->count);
	played.count++;
	played.ix = *ix;
	played.start = start_index;
	played.mode = mode;
	library_index_close(ix);
	return true;
}

bool library_track_explicit(const char *path) { (void)path; return false; }
bool library_album_explicit(const char *value) { (void)value; return false; }
bool library_fav_contains(const char *path) { (void)path; return false; }
bool library_fav_toggle(const char *path, const char *name, const char *artist) {
	(void)path;
	(void)name;
	(void)artist;
	return false;
}

/* The rows the album and artist categories open. Recorded so the switch
 * below can be seen to have happened. */
static char opened_list[64];
static char opened_artist[64];

void medialist_open(const char *title, library_list_t kind, library_filter_t filter, const char *filter_value) {
	(void)kind;
	(void)filter;
	(void)filter_value;
	snprintf(opened_list, sizeof(opened_list), "%s", title ? title : "");
}
void medialist_open_artist(const char *name) {
	snprintf(opened_artist, sizeof(opened_artist), "%s", name ? name : "");
}

/* ---- helpers ------------------------------------------------------------- */

static lv_obj_t *find_label(lv_obj_t *obj, const char *text) {
	uint32_t count = lv_obj_get_child_count(obj);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *child = lv_obj_get_child(obj, (int32_t)i);
		if (lv_obj_check_type(child, &lv_label_class) && strcmp(lv_label_get_text(child), text) == 0) {
			return child;
		}
		lv_obj_t *found = find_label(child, text);
		if (found) {
			return found;
		}
	}
	return NULL;
}

static lv_obj_t *find_textarea(lv_obj_t *root) {
	if (lv_obj_check_type(root, &lv_textarea_class)) {
		return root;
	}
	uint32_t count = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *found = find_textarea(lv_obj_get_child(root, (int32_t)i));
		if (found) {
			return found;
		}
	}
	return NULL;
}

static lv_obj_t *find_image_src(lv_obj_t *root, const lv_image_dsc_t *src) {
	if (lv_obj_check_type(root, &lv_image_class) && lv_image_get_src(root) == src) {
		return root;
	}
	uint32_t count = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *found = find_image_src(lv_obj_get_child(root, (int32_t)i), src);
		if (found) {
			return found;
		}
	}
	return NULL;
}

static bool is_button(lv_obj_t *obj) { return lv_obj_check_type(obj, &lv_button_class); }

/* The button wearing a glyph. */
static lv_obj_t *button_with(const lv_image_dsc_t *glyph) {
	lv_obj_t *icon = find_image_src(search_screen, glyph);
	assert(icon);
	lv_obj_t *button = lv_obj_get_parent(icon);
	assert(is_button(button));
	return button;
}

static void press(lv_obj_t *button) {
	assert(!lv_obj_is_hidden(button));
	lv_obj_send_event(button, LV_EVENT_CLICKED, NULL);
	lv_obj_update_layout(search_screen);
}

/* Types the query and presses the keyboard's accent key, which is what the
 * page's search callback hangs off. */
static void search_for(const char *query) {
	lv_textarea_set_text(find_textarea(search_screen), query);
	lv_obj_send_event(button_with(&icon_search), LV_EVENT_CLICKED, NULL);
	lv_obj_update_layout(search_screen);
}

/* A press on play or shuffle, and the queue it has to have started: which
 * tracks, in which mode. Then back to the page, whose hits are still there. */
static void press_plays(lv_obj_t *button, library_filter_t filter, library_order_t order, int count,
						playback_mode_t wanted_mode) {
	int before = played.count;
	int held = handles;
	press(button);
	assert(played.count == before + 1);
	assert(played.ix.kind == LIBRARY_LIST_TRACKS);
	assert(played.ix.filter == filter && played.ix.order == order && played.ix.count == count);
	assert(strcmp(played.ix.value, lv_textarea_get_text(find_textarea(search_screen))) == 0);
	assert(played.mode == wanted_mode);
	assert(wanted_mode != PLAYBACK_MODE_NORMAL || played.start == 0);
	assert(handles == held);
	assert(lv_screen_active() == player_screen);
	lv_screen_load(search_screen);
	lv_obj_send_event(search_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(search_screen);
}

/* Which list is on screen: the pill wearing the accent. */
static int list_on_screen(lv_obj_t *pills) {
	int on = -1;
	for (int i = 0; i < 3; i++) {
		if (lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(pills, i), 0), theme()->accent)) {
			assert(on < 0);
			on = i;
		}
	}
	return on;
}

/* The pills row: a direct child of the screen holding exactly three buttons. */
static lv_obj_t *pills_at(lv_obj_t *screen, int32_t y) {
	uint32_t count = lv_obj_get_child_count(screen);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *child = lv_obj_get_child(screen, (int32_t)i);
		if (lv_obj_get_y(child) != y || lv_obj_get_child_count(child) != 3) {
			continue;
		}
		if (is_button(lv_obj_get_child(child, 0)) && is_button(lv_obj_get_child(child, 1)) &&
			is_button(lv_obj_get_child(child, 2))) {
			return child;
		}
	}
	return NULL;
}

/* The results scroller: a direct child at y whose one child is the body the
 * rows are placed on. */
static lv_obj_t *results_at(lv_obj_t *screen, int32_t y) {
	uint32_t count = lv_obj_get_child_count(screen);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *child = lv_obj_get_child(screen, (int32_t)i);
		if (lv_obj_get_y(child) == y && lv_obj_get_child_count(child) == 1) {
			return child;
		}
	}
	return NULL;
}

static lv_obj_t *row_at(lv_obj_t *body, int32_t y) {
	uint32_t count = lv_obj_get_child_count(body);
	for (uint32_t i = 0; i < count; i++) {
		lv_obj_t *child = lv_obj_get_child(body, (int32_t)i);
		if (is_button(child) && lv_obj_get_y(child) == y) {
			return child;
		}
	}
	return NULL;
}

static void dump_snapshot(lv_obj_t *screen, const char *tag) {
	const char *prefix = getenv("SONIX_SEARCH_SNAPSHOTS");
	if (!prefix || !prefix[0]) {
		return;
	}
	lv_obj_update_layout(screen);
	lv_draw_buf_t *shot = lv_snapshot_take(screen, LV_COLOR_FORMAT_RGB888);
	assert(shot);
	char path[512];
	snprintf(path, sizeof(path), "%s-%s.ppm", prefix, tag);
	FILE *file = fopen(path, "wb");
	assert(file);
	fprintf(file, "P6\n%u %u\n255\n", shot->header.w, shot->header.h);
	for (uint32_t y = 0; y < shot->header.h; y++) {
		const uint8_t *row = shot->data + y * shot->header.stride;
		for (uint32_t x = 0; x < shot->header.w; x++) {
			uint8_t rgb[] = {row[x * 3 + 2], row[x * 3 + 1], row[x * 3]};
			assert(fwrite(rgb, sizeof(rgb), 1, file) == 1);
		}
	}
	assert(fclose(file) == 0);
	lv_draw_buf_destroy(shot);
}

/* ---- the page ------------------------------------------------------------ */

int main(int argc, char **argv) {
	char dir[] = "/tmp/sonix-search-ui-XXXXXX";
	assert(mkdtemp(dir));
	char path[256];
	snprintf(path, sizeof(path), "%s/device_config.ini", dir);
	config_init(path); // no file yet: everything is a default, which is the point
	if (argc > 1) {
		lang_init(argv[1]);
	}

	init_fonts();
	theme_init();

	lv_init();
	lv_display_t *disp = lv_display_create(W, H);
	lv_display_set_color_format(disp, LV_COLOR_FORMAT_XRGB8888);
	lv_display_set_buffers(disp, framebuffer, NULL, sizeof(framebuffer), LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(disp, flush_cb);
	lv_tick_inc(10);

	gui_config_t cfg = {
		.screen_width = W,
		.screen_height = H,
		.padding = PADDING,
		.top_bar_height = 24,
		.sd_root_path = dir,
	};

	player_screen = lv_obj_create(NULL);
	search_init(&cfg);
	lv_screen_load(search_screen);
	// Sent again by hand so the page's load path runs whether or not the
	// first load of the session carries the event.
	lv_obj_send_event(search_screen, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_update_layout(search_screen);

	int top = settingsrow_content_top(&cfg);

	// The field: where it starts, how much of the panel it gives back, and
	// the line centred inside it -- the label hangs from the top padding, so
	// the padding is what centres it, and an even pad left the old bar
	// empty below the text.
	lv_obj_t *field = find_textarea(search_screen);
	assert(field);
	assert(lv_obj_get_y(field) == top);
	assert(lv_obj_get_height(field) == FIELD_H);
	lv_obj_t *field_label = NULL;
	for (uint32_t i = 0; i < lv_obj_get_child_count(field); i++) {
		lv_obj_t *child = lv_obj_get_child(field, (int32_t)i);
		if (lv_obj_check_type(child, &lv_label_class)) {
			field_label = child;
			break;
		}
	}
	assert(field_label);
	lv_area_t field_area, label_area;
	lv_obj_get_coords(field, &field_area);
	lv_obj_get_coords(field_label, &label_area);
	int32_t gap_top = label_area.y1 - field_area.y1;
	int32_t gap_bottom = field_area.y2 - label_area.y2;
	fprintf(stderr, "field line: %d px above, %d px below (field %d px)\n", (int)gap_top, (int)gap_bottom,
			(int)FIELD_H);
	assert(gap_top == gap_bottom || gap_top == gap_bottom + 1 || gap_top + 1 == gap_bottom);

	// Nothing found yet, so nothing to play.
	lv_obj_t *play = button_with(&icon_circle_play);
	lv_obj_t *shuffle = button_with(&icon_shuffle);
	assert(lv_obj_is_hidden(play) && lv_obj_is_hidden(shuffle));

	search_for("hug");

	// The header, now with results under it: pills at their glyph-and-count
	// height, and a results viewport that runs to the bottom of the panel
	// (the keyboard is away, so nothing clamps it).
	int32_t pills_y = top + FIELD_H + HEADER_GAP;
	lv_obj_t *pills = pills_at(search_screen, pills_y);
	assert(pills);
	assert(!lv_obj_is_hidden(pills));
	for (int i = 0; i < 3; i++) {
		assert(lv_obj_get_height(lv_obj_get_child(pills, i)) == PILLS_H);
	}

	static const lv_image_dsc_t *const glyph[3] = {&icon_music2, &icon_album, &icon_artist};
	static const char *const hits[3] = {"11", "1", "1"};
	for (int i = 0; i < 3; i++) {
		lv_obj_t *pill = lv_obj_get_child(pills, i);
		lv_obj_t *icon = lv_obj_get_child(pill, 0);
		lv_obj_t *count = lv_obj_get_child(pill, 1);
		assert(lv_obj_check_type(icon, &lv_image_class));
		assert(lv_image_get_src(icon) == glyph[i]);
		// Each glyph at its own box, sized so all three inks land the
		// disc's height: one common box drew them as three sizes.
		assert(lv_obj_get_width(icon) == PILL_BOX[i]);
		assert(lv_obj_get_height(icon) == PILL_BOX[i]);
		// And each image carrying its ink-centring nudge.
		assert(lv_image_get_offset_x(icon) == PILL_OFF[i][0]);
		assert(lv_image_get_offset_y(icon) == PILL_OFF[i][1]);
		assert(lv_obj_check_type(count, &lv_label_class));
		assert(strcmp(lv_label_get_text(count), hits[i]) == 0);
	}
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(pills, 0), 0), theme()->accent));

	int32_t results_y = pills_y + PILLS_H + HEADER_GAP;
	lv_obj_t *results = results_at(search_screen, results_y);
	assert(results);
	assert(!lv_obj_is_hidden(results));
	int32_t results_h = lv_obj_get_height(results);
	assert(results_y + results_h == H);
	// Two whole rows inside the viewport, twelve pixels of bottom padding
	// aside: the old header and the old 84-px pitch managed one and a
	// sliver in the same 110 px.
	assert(results_h - RESULTS_PAD_BOTTOM >= 2 * ROW_PITCH);

	// The rows, at the library lists' geometry.
	lv_obj_t *body = lv_obj_get_child(results, 0);
	lv_obj_t *row0 = row_at(body, 0);
	lv_obj_t *row1 = row_at(body, ROW_PITCH);
	assert(row0 && row1);
	assert(lv_obj_get_height(row0) == ROW_H);
	assert(find_label(row0, TRACK_TITLES[0]));
	assert(find_label(row1, TRACK_TITLES[1]));

	// The two buttons, on the title's row: shuffle in the corner, play beside
	// it, and the title stopping short of both.
	assert(!lv_obj_is_hidden(play) && !lv_obj_is_hidden(shuffle));
	lv_obj_t *title = settingsrow_page_title(search_screen);
	lv_area_t title_area, play_area, shuffle_area;
	lv_obj_get_coords(title, &title_area);
	lv_obj_get_coords(play, &play_area);
	lv_obj_get_coords(shuffle, &shuffle_area);
	assert(shuffle_area.x2 == W - PADDING - 1);
	assert(title_area.x2 < play_area.x1 && play_area.x2 < shuffle_area.x1);
	assert(play_area.y1 == shuffle_area.y1 && play_area.y1 >= cfg.top_bar_height);
	assert(play_area.y2 < field_area.y1 && shuffle_area.y2 < field_area.y1);

	dump_snapshot(search_screen, "tracks");

	// The third pill: the artists list takes the screen, the tracks pill
	// gives the accent back, and the row the category opened is on show.
	lv_obj_t *artists_pill = lv_obj_get_child(pills, 2);
	lv_obj_send_event(artists_pill, LV_EVENT_CLICKED, NULL);
	lv_obj_update_layout(search_screen);
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(pills, 2), 0), theme()->accent));
	assert(lv_color_eq(lv_obj_get_style_bg_color(lv_obj_get_child(pills, 0), 0), theme()->surface_pressed));
	assert(find_label(search_screen, "Hugo"));
	dump_snapshot(search_screen, "artists");

	printf("PASS search page layout (field %d, pills %d, rows %d/%d, viewport %d)\n", FIELD_H, PILLS_H, ROW_H,
		   ROW_PITCH, results_h);

	// What the buttons play is the list on screen. Here, everything the artist
	// is on, asked of the library as tracks.
	press_plays(shuffle, LIBRARY_FILTER_SEARCH_ARTISTS, LIBRARY_ORDER_ALBUM, ARTIST_TRACKS, PLAYBACK_MODE_SHUFFLE);
	assert(list_on_screen(pills) == 2); // and back on the same list
	press_plays(play, LIBRARY_FILTER_SEARCH_ARTISTS, LIBRARY_ORDER_ALBUM, ARTIST_TRACKS, PLAYBACK_MODE_NORMAL);

	press(lv_obj_get_child(pills, 1));
	press_plays(play, LIBRARY_FILTER_SEARCH_ALBUMS, LIBRARY_ORDER_ALBUM, ALBUM_TRACKS, PLAYBACK_MODE_NORMAL);

	// The titles in the order they are listed, and the shuffle that comes
	// round again when that is the one chosen in the settings.
	press(lv_obj_get_child(pills, 0));
	press_plays(play, LIBRARY_FILTER_SEARCH, LIBRARY_ORDER_DEFAULT, TRACK_COUNT, PLAYBACK_MODE_NORMAL);
	endless_shuffle = true;
	press_plays(shuffle, LIBRARY_FILTER_SEARCH, LIBRARY_ORDER_DEFAULT, TRACK_COUNT, PLAYBACK_MODE_SHUFFLE_REPEAT);
	endless_shuffle = false;

	// A shuffle does not always open on the same track.
	bool varied = false;
	int first = played.start;
	for (int i = 0; i < 50 && !varied; i++) {
		press_plays(shuffle, LIBRARY_FILTER_SEARCH, LIBRARY_ORDER_DEFAULT, TRACK_COUNT, PLAYBACK_MODE_SHUFFLE);
		varied = played.start != first;
	}
	assert(varied);

	// Titles found before a scan: their handle is no good, so the library is
	// asked again rather than handed it.
	library_moved = true;
	press_plays(shuffle, LIBRARY_FILTER_SEARCH, LIBRARY_ORDER_DEFAULT, TRACK_COUNT, PLAYBACK_MODE_SHUFFLE);
	library_moved = false;
	printf("PASS play and shuffle queue the list on screen\n");

	// Which list a search opens on: the one last looked at, except that an
	// artist's whole name opens on the artists, and the search after that is
	// back where it was.
	assert(list_on_screen(pills) == 0);
	search_for("hugo");
	assert(list_on_screen(pills) == 2);
	search_for("hug");
	assert(list_on_screen(pills) == 0);
	press(lv_obj_get_child(pills, 1));
	search_for("hugo");
	assert(list_on_screen(pills) == 2);
	search_for("hug");
	assert(list_on_screen(pills) == 1);
	printf("PASS an artist's name opens on the artists, for that search only\n");

	// The tracks gone from the card between the search and the press: nothing
	// starts, the mode is left alone, and the page says there is nothing.
	library_emptied = true;
	mode = PLAYBACK_MODE_REPEAT_ALL;
	int before = played.count;
	press(shuffle);
	assert(played.count == before && mode == PLAYBACK_MODE_REPEAT_ALL);
	assert(lv_screen_active() == search_screen);
	assert(!lv_obj_is_hidden(find_label(search_screen, tr("no_results"))));
	assert(lv_obj_is_hidden(play) && lv_obj_is_hidden(shuffle));
	library_emptied = false;

	// And they go with the results they were for: a query being changed has no
	// list behind it yet, and neither has one wiped with the x.
	search_for("hug");
	assert(!lv_obj_is_hidden(play) && !lv_obj_is_hidden(shuffle));
	lv_textarea_set_text(field, "hugs");
	assert(lv_obj_is_hidden(play) && lv_obj_is_hidden(shuffle));
	search_for("hug");
	press(button_with(&icon_clear));
	assert(lv_obj_is_hidden(play) && lv_obj_is_hidden(shuffle));
	assert(handles == 0);
	printf("PASS no list, no buttons\n");
	return 0;
}
