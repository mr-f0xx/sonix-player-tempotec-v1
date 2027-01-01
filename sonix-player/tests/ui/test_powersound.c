// Settings > Power sound selectors and SD picker, on the real V1 LVGL layout.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "lvgl/lvgl.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/settings/powersettings.h"
#include "src/gui/settings/powersoundfilepage.h"
#include "src/gui/shell/popover.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/theme.h"
#include "src/system/audio/powersound.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/device/axpcharge.h"
#include "src/system/device/led.h"
#include "src/system/device/power.h"
#include "src/system/device/system.h"

#define DR_MP3_IMPLEMENTATION
#include "src/system/decode/dr_mp3.h"
#define DR_FLAC_IMPLEMENTATION
#include "src/system/decode/dr_flac.h"

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_22, font_ui_24, font_ui_26, font_ui_28, font_ui_32;
lv_font_t font_ui_20_bold, font_ui_22_bold, font_ui_24_bold;
void fonts_register_change(void (*cb)(void)) { (void)cb; }
int fonts_text_size(void) { return FONTS_TEXT_NORMAL; }
void bootlogo_set(int choice, bool dark) { (void)choice; (void)dark; }
bool bootpic_present(void) { return false; }
bool player_sheet_drag_active(void) { return false; }
bool switcher_back_drag_active(void) { return false; }
void switcher_attach_back_gesture(lv_obj_t *obj) { (void)obj; }
void switcher_mark_fresh_start(lv_obj_t *obj) { (void)obj; }

static bool (*picker_back)(void), (*picker_peek)(void);
void switcher_set_back_guard(lv_obj_t *screen, bool (*handler)(void)) {
	if (screen == powersoundfilepage_screen) picker_back = handler;
}
void switcher_set_back_guard_peek(lv_obj_t *screen, bool (*handler)(void)) {
	if (screen == powersoundfilepage_screen) picker_peek = handler;
}
void switch_screen(lv_obj_t *screen) { lv_screen_load(screen); }

void power_set_charge_limit(int value) { (void)value; }
bool power_charge_limit_supported(void) { return false; }
void power_set_auto_off(bool enabled, uint32_t minutes) { (void)enabled; (void)minutes; }
void power_set_standby_enabled(bool enabled) { (void)enabled; }
bool axpcharge_applies(void) { return false; }
void axpcharge_set(bool voltage, bool current) { (void)voltage; (void)current; }
void led_set_stealth(bool enabled) { (void)enabled; }
void led_set_enabled(bool enabled) { (void)enabled; }
void led_set_idle_off(bool enabled) { (void)enabled; }
void led_set_brightness(int brightness) { (void)brightness; }
void led_set_transition_ms(int ms) { (void)ms; }
void led_set_visualizer(bool enabled) { (void)enabled; }
void led_set_visualizer_style(led_visualizer_style_t style) { (void)style; }
led_visualizer_style_t led_visualizer_style(void) { return LED_VISUALIZER_BASS_PULSE; }
bool led_effects_available(void) { return false; }
void input_set_key_lock(bool enabled) { (void)enabled; }
void input_set_power_hold_menu(bool enabled) { (void)enabled; }

static char card[512], toast[128];
static atomic_int sink_calls;
static atomic_ulong sink_frames;
static atomic_bool sink_fail, sink_shutdown;
const char *storage_sd_root(void) { return card; }
bool audio_power_sound_play(const int16_t *pcm, size_t frames, bool shutdown) {
	assert(pcm && frames > 0 && frames <= (size_t)POWERSOUND_RATE * (POWERSOUND_MAX_SECONDS + 1));
	for (size_t i = 0; i < frames * 2; i++) assert(pcm[i] >= -POWERSOUND_PEAK && pcm[i] <= POWERSOUND_PEAK);
	atomic_fetch_add(&sink_calls, 1);
	atomic_store(&sink_frames, frames);
	atomic_store(&sink_shutdown, shutdown);
	return !atomic_load(&sink_fail);
}
void toast_plain(const char *key) { snprintf(toast, sizeof(toast), "%s", key); }
void toast_error(const char *key) { snprintf(toast, sizeof(toast), "%s", key); }

static pthread_mutex_t posts_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t posts_cond = PTHREAD_COND_INITIALIZER;
static void (*posted)(void *);
static void *posted_user;
bool gui_post(void (*cb)(void *), void *user) {
	pthread_mutex_lock(&posts_lock);
	assert(!posted);
	posted = cb; posted_user = user;
	pthread_cond_signal(&posts_cond);
	pthread_mutex_unlock(&posts_lock);
	return true;
}
static void drain_post(void) {
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until); until.tv_sec += 3;
	pthread_mutex_lock(&posts_lock);
	while (!posted) assert(pthread_cond_timedwait(&posts_cond, &posts_lock, &until) == 0);
	void (*cb)(void *) = posted; void *user = posted_user; posted = NULL; posted_user = NULL;
	pthread_mutex_unlock(&posts_lock);
	cb(user);
}

static lv_obj_t *find_nth(lv_obj_t *root, const char *text, int *index) {
	if (!root) return NULL;
	if (lv_obj_check_type(root, &lv_label_class) && !strcmp(lv_label_get_text(root), text)) {
		if ((*index)-- == 0) return root;
	}
	for (uint32_t i = 0; i < lv_obj_get_child_count(root); i++) {
		lv_obj_t *found = find_nth(lv_obj_get_child(root, (int32_t)i), text, index);
		if (found) return found;
	}
	return NULL;
}
static lv_obj_t *label(lv_obj_t *root, const char *text, int index) {
	return find_nth(root, text, &index);
}
static lv_obj_t *row(lv_obj_t *root, const char *key, int index) {
	lv_obj_t *found = label(root, tr(key), index); assert(found); return lv_obj_get_parent(found);
}
static lv_obj_t *literal_row(lv_obj_t *root, const char *text) {
	lv_obj_t *found = label(root, text, 0); assert(found); return lv_obj_get_parent(found);
}
static void click(lv_obj_t *obj) { lv_obj_send_event(obj, LV_EVENT_CLICKED, NULL); }
static void toggle(lv_obj_t *obj, bool on) {
	lv_obj_set_state(obj, LV_STATE_CHECKED, on);
	lv_obj_send_event(obj, LV_EVENT_VALUE_CHANGED, NULL);
}
static void choose(lv_obj_t *anchor, const char *key) {
	click(anchor); assert(popover_visible());
	click(row(lv_layer_top(), key, 0)); assert(!popover_visible());
}
static void assert_value(lv_obj_t *obj, const char *key) {
	assert(!strcmp(lv_label_get_text(lv_obj_get_child(obj, 1)), tr(key)));
}
static void assert_geometry(lv_obj_t *r) {
	lv_obj_update_layout(powersettings_screen);
	lv_area_t a, b, bounds;
	lv_obj_get_coords(lv_obj_get_child(r, 0), &a);
	lv_obj_get_coords(lv_obj_get_child(r, 1), &b);
	lv_obj_get_coords(r, &bounds);
	if (!(a.x1 >= bounds.x1 && a.x2 <= b.x1 && b.x2 <= bounds.x2)) {
		fprintf(stderr, "geometry %s: label %d..%d value %d..%d row %d..%d (%s / %s)\n", lang_current(), a.x1, a.x2, b.x1, b.x2, bounds.x1, bounds.x2,
			lv_label_get_text(lv_obj_get_child(r, 0)), lv_label_get_text(lv_obj_get_child(r, 1)));
	}
	assert(a.x1 >= bounds.x1 && a.x2 <= b.x1 && b.x2 <= bounds.x2);
	assert(a.y1 >= bounds.y1 && a.y2 <= bounds.y2 && b.y1 >= bounds.y1 && b.y2 <= bounds.y2);
}

static void path(char *out, size_t size, const char *name) {
	int n = snprintf(out, size, "%s/%s", card, name); assert(n > 0 && (size_t)n < size);
}
static void mkdir_card(const char *name) {
	char p[512]; path(p, sizeof(p), name); assert(mkdir(p, 0700) == 0 || errno == EEXIST);
}
static void put16(FILE *f, unsigned n) { fputc(n & 255, f); fputc((n >> 8) & 255, f); }
static void put32(FILE *f, unsigned n) { put16(f, n & 65535); put16(f, n >> 16); }
static void wav(const char *name, unsigned frames) {
	char p[512]; path(p, sizeof(p), name); FILE *f = fopen(p, "wb"); assert(f);
	unsigned data = frames * 2;
	fwrite("RIFF", 1, 4, f); put32(f, 36 + data); fwrite("WAVEfmt ", 1, 8, f); put32(f, 16);
	put16(f, 1); put16(f, 1); put32(f, 48000); put32(f, 96000); put16(f, 2); put16(f, 16);
	fwrite("data", 1, 4, f); put32(f, data);
	for (unsigned i = 0; i < frames; i++) put16(f, i % 100 < 50 ? 12000 : 53536);
	assert(fclose(f) == 0);
}
static void file(const char *name, const char *text) {
	char p[512]; path(p, sizeof(p), name); FILE *f = fopen(p, "wb"); assert(f); fputs(text, f); assert(fclose(f) == 0);
}
static void flush_cb(lv_display_t *display, const lv_area_t *area, uint8_t *pixels) {
	(void)area; (void)pixels; lv_display_flush_ready(display);
}

int main(int argc, char **argv) {
	assert(argc == 2);
	char dir[] = "/tmp/sonix-powersound-ui-XXXXXX"; assert(mkdtemp(dir)); snprintf(card, sizeof(card), "%s", dir);
	char cfg[512]; path(cfg, sizeof(cfg), "config.ini"); config_init(cfg);
	mkdir_card("Sounds"); mkdir_card("Sounds/Power"); mkdir_card("Sounds/Power/nested");
	wav("Sounds/Power/on.wav", 4800); wav("Sounds/Power/off.wav", 48000 * 4); wav("Sounds/Power/power_on.wav", 4800);
	wav("Sounds/Power/long.wav", 48000 * 4 + 1);
	file("Sounds/Power/invalid.wav", "not audio"); file("Sounds/Power/ignore.txt", "not audio");
	char link_path[512], target[512]; path(link_path, sizeof(link_path), "Sounds/Power/link.wav"); path(target, sizeof(target), "Sounds/Power/on.wav"); assert(symlink(target, link_path) == 0);

	lv_init();
	font_ui_14 = font_ui_18 = lv_font_montserrat_14;
	font_ui_16 = lv_font_montserrat_16;
	font_ui_20 = font_ui_22 = font_ui_24 = lv_font_montserrat_16;
	font_ui_20_bold = font_ui_22_bold = font_ui_24_bold = font_ui_20;
	font_ui_26 = font_ui_28 = font_ui_32 = lv_font_montserrat_20;
	lv_display_t *display = lv_display_create(240, 320);
	static uint8_t framebuffer[240 * 320 * 4];
	lv_display_set_buffers(display, framebuffer, NULL, sizeof(framebuffer), LV_DISPLAY_RENDER_MODE_DIRECT);
	lv_display_set_flush_cb(display, flush_cb);
	lang_init(argv[1]); assert(!strcmp(lang_current(), "English")); theme_init(); popover_init();
	gui_config_t gui = {.screen_width = 240, .screen_height = 320, .padding = 6, .top_bar_height = 24};
	powersettings_screen = lv_obj_create(NULL); powersoundfilepage_screen = lv_obj_create(NULL);
	powersettings_init(&gui); powersoundfilepage_init(&gui); lv_screen_load(powersettings_screen);

	lv_obj_t *master = row(powersettings_screen, "power_sounds", 0);
	lv_obj_t *on = row(powersettings_screen, "power_sound_on", 0), *off = row(powersettings_screen, "power_sound_off", 0);
	lv_obj_t *browse_on = row(powersettings_screen, "power_sound_browse", 0), *browse_off = row(powersettings_screen, "power_sound_browse", 1);
	lv_obj_t *preview_on = row(powersettings_screen, "power_sound_preview_on", 0), *preview_off = row(powersettings_screen, "power_sound_preview_off", 0);
	assert(!lv_obj_has_state(lv_obj_get_child(master, 1), LV_STATE_CHECKED));
	assert_value(on, "power_sound_chime1"); assert_value(off, "power_sound_chime2");
	assert(lv_obj_is_hidden(browse_on) && lv_obj_is_hidden(browse_off));
	assert(!lv_obj_is_hidden(preview_on) && !lv_obj_is_hidden(preview_off));
	assert_geometry(on); assert_geometry(off);
	toggle(lv_obj_get_child(master, 1), true); assert(powersound_enabled());

	click(on); assert(popover_visible());
	for (const char *const *key = (const char *const[]){"power_sound_none", "power_sound_chime1", "power_sound_chime2", "power_sound_chime3", "power_sound_custom", NULL}; *key; key++) assert(label(lv_layer_top(), tr(*key), 0));
	assert(lv_obj_get_child_count(row(lv_layer_top(), "power_sound_chime1", 0)) == 2);
	click(row(lv_layer_top(), "power_sound_chime3", 0));
	assert(powersound_choice(POWERSOUND_ON) == POWERSOUND_CHIME3 && powersound_choice(POWERSOUND_OFF) == POWERSOUND_CHIME2);
	assert_value(on, "power_sound_chime3");
	choose(off, "power_sound_none"); assert(lv_obj_is_hidden(preview_off));
	assert(powersound_choice(POWERSOUND_OFF) == POWERSOUND_NONE && powersound_choice(POWERSOUND_ON) == POWERSOUND_CHIME3);
	choose(off, "power_sound_custom"); assert(!lv_obj_is_hidden(browse_off) && !lv_obj_is_hidden(preview_off) && lv_obj_is_hidden(browse_on));

	click(browse_off); assert(lv_screen_active() == powersoundfilepage_screen);
	assert(label(powersoundfilepage_screen, "Sounds/Power", 0));
	assert(label(powersoundfilepage_screen, "on.wav", 0) && label(powersoundfilepage_screen, "off.wav", 0));
	assert(label(powersoundfilepage_screen, "invalid.wav", 0) && label(powersoundfilepage_screen, "nested", 0));
	assert(!label(powersoundfilepage_screen, "ignore.txt", 0) && !label(powersoundfilepage_screen, "link.wav", 0));
	click(literal_row(powersoundfilepage_screen, "invalid.wav")); assert(!strcmp(toast, "power_sound_invalid"));
	click(literal_row(powersoundfilepage_screen, "long.wav")); assert(!strcmp(toast, "power_sound_invalid"));
	assert(lv_screen_active() == powersoundfilepage_screen);
	click(literal_row(powersoundfilepage_screen, "nested")); assert(label(powersoundfilepage_screen, "Sounds/Power/nested", 0));
	assert(picker_peek && picker_peek() && picker_back && picker_back()); assert(label(powersoundfilepage_screen, "Sounds/Power", 0));
	click(literal_row(powersoundfilepage_screen, "off.wav")); assert(lv_screen_active() == powersettings_screen);
	char saved[POWERSOUND_PATH_SIZE]; assert(powersound_custom_path(POWERSOUND_OFF, saved, sizeof(saved)) && !strcmp(saved, "Sounds/Power/off.wav"));
	assert(!strcmp(lv_label_get_text(lv_obj_get_child(browse_off, 1)), "off.wav"));

	toast[0] = '\0'; click(preview_off); drain_post();
	assert(atomic_load(&sink_calls) == 1 && !atomic_load(&sink_shutdown) && !toast[0]);
	assert(atomic_load(&sink_frames) == POWERSOUND_LEAD_FRAMES + 48000 * 4 + 4800);
	atomic_store(&sink_fail, true); click(preview_on); drain_post();
	assert(atomic_load(&sink_calls) == 2 && !strcmp(toast, "power_sound_busy")); atomic_store(&sink_fail, false);

	choose(on, "power_sound_custom"); assert(!lv_obj_is_hidden(browse_on)); click(browse_on);
	click(row(powersoundfilepage_screen, "power_sound_use_default", 0)); assert(lv_screen_active() == powersettings_screen);
	assert(powersound_custom_path(POWERSOUND_ON, saved, sizeof(saved)) && !saved[0]);
	assert(powersound_custom_path(POWERSOUND_OFF, saved, sizeof(saved)) && !strcmp(saved, "Sounds/Power/off.wav"));
	assert_value(browse_on, "power_sound_default");
	assert(config_init(cfg)); assert(powersound_enabled());
	assert(powersound_choice(POWERSOUND_ON) == POWERSOUND_CUSTOM && powersound_choice(POWERSOUND_OFF) == POWERSOUND_CUSTOM);
	assert(powersound_custom_path(POWERSOUND_OFF, saved, sizeof(saved)) && !strcmp(saved, "Sounds/Power/off.wav"));
	lv_obj_send_event(powersettings_screen, LV_EVENT_SCREEN_LOADED, NULL); assert_value(browse_on, "power_sound_default");

	for (const char *const *lang = (const char *const[]){"Deutsch", "Español", "Français", "Italiano", "Japanese", "Korean", "Nederlands", "Polski", "Português BR", "Russian", "Ukrainian", "Vietnamese", "English", NULL}; *lang; lang++) {
		assert(lang_set(*lang)); lv_obj_send_event(powersettings_screen, LV_EVENT_SCREEN_LOADED, NULL);
		assert_value(on, "power_sound_custom"); assert_value(off, "power_sound_custom"); assert_geometry(on); assert_geometry(off);
	}
	puts("PASS power sound UI: independent selectors, picker, previews and 13 languages");
	return 0;
}
