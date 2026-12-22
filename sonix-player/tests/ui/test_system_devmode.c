/* Settings -> System -> Developer mode toggle on the real V1 LVGL layout.
 *
 * Links the production systempage.c and settings.c against the real LVGL 9.6
 * layout engine and language tables:
 *   - default off: switch unchecked, Settings > Developer options hidden;
 *   - toggling on shows Developer options in Settings and persists to config;
 *   - toggling off hides Developer options, persists to config, and clamps
 *     Settings scroll if the list was scrolled down to the hidden last row;
 *   - five taps on Build number in System > About still unlock Developer
 *     options and keep the System toggle in sync, and turning the toggle off
 *     resets the tap counter cleanly;
 *   - starting with devoptions_unlocked=1 in config opens both the toggle and
 *     the Settings row enabled, and turning the toggle off hides the row;
 *   - all 12 shipped languages and 5 themes (plus large text) live-relabel and
 *     fit the toggle row within the 240x320 V1 card bounds without overlap.
 */
#include <assert.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "lvgl/lvgl.h"

#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/settings/appearance.h"
#include "src/gui/settings/batteryprofilepage.h"
#include "src/gui/settings/ccsettings.h"
#include "src/gui/settings/devoptions.h"
#include "src/gui/settings/fwupdate.h"
#include "src/gui/settings/kblayoutpage.h"
#include "src/gui/settings/language.h"
#include "src/gui/settings/ota_auto.h"
#include "src/gui/settings/plugins.h"
#include "src/gui/settings/powersettings.h"
#include "src/gui/settings/remap.h"
#include "src/gui/settings/screensaver.h"
#include "src/gui/settings/sdhealthpage.h"
#include "src/gui/settings/settings.h"
#include "src/gui/settings/systempage.h"
#include "src/gui/settings/timeset.h"
#include "src/gui/settings/volumesteprow.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/easteregg.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/quickpanel.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/topbar.h"
#include "src/gui/shell/volumereadout.h"
#include "src/system/addons/addons.h"
#include "src/system/audio/alsa-controls.h"
#include "src/system/audio/headset.h"
#include "src/system/audio/usbhostmode.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/device/factoryreset.h"
#include "src/system/device/power.h"
#include "src/system/device/screenshot.h"
#include "src/system/device/sysinfo.h"
#include "src/system/device/system.h"

// -- fonts & shell stubs -----------------------------------------------------

lv_font_t font_ui_14, font_ui_16, font_ui_18, font_ui_20, font_ui_20_bold;
lv_font_t font_ui_22, font_ui_22_bold, font_ui_24, font_ui_24_bold;
lv_font_t font_ui_26, font_ui_28, font_ui_32;

static void init_fonts(void) {
	lv_font_t *all[] = {&font_ui_14, &font_ui_16, &font_ui_18, &font_ui_20, &font_ui_20_bold,
						&font_ui_22, &font_ui_22_bold, &font_ui_24, &font_ui_24_bold, &font_ui_26,
						&font_ui_28, &font_ui_32};
	for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
		*all[i] = lv_font_montserrat_14;
	}
	font_ui_20 = font_ui_22 = font_ui_24 = lv_font_montserrat_16;
	font_ui_26 = font_ui_28 = font_ui_32 = lv_font_montserrat_20;
}

lv_obj_t *appearance_screen;
lv_obj_t *ccsettings_screen;
lv_obj_t *devoptions_screen;
lv_obj_t *language_screen;
lv_obj_t *plugins_screen;
lv_obj_t *kblayoutpage_screen;
lv_obj_t *powersettings_screen;
lv_obj_t *remap_screen;

void fonts_register_change(void (*cb)(void)) { (void)cb; }
int fonts_text_size(void) { return FONTS_TEXT_NORMAL; }
void bootlogo_set(int choice, bool dark) { (void)choice; (void)dark; }
bool bootpic_present(void) { return false; }
bool player_sheet_drag_active(void) { return false; }
bool switcher_back_drag_active(void) { return false; }
void switcher_attach_back_gesture(lv_obj_t *screen) { (void)screen; }
void switcher_mark_fresh_start(lv_obj_t *screen) { (void)screen; }
static lv_obj_t *captured_screen;
void switch_screen_cb(lv_event_t *e) { captured_screen = lv_event_get_user_data(e); }
void gui_notify_popup(const char *text) { (void)text; }
void gui_notify_popup_long(const char *text) { (void)text; }

// -- systempage.c dependency stubs -------------------------------------------

lv_obj_t *batteryprofilepage_init(gui_config_t *cfg) {
	(void)cfg;
	return lv_obj_create(NULL);
}
lv_obj_t *sdhealthpage_init(gui_config_t *cfg) {
	(void)cfg;
	return lv_obj_create(NULL);
}
void fwupdate_show(void) {}
bool ota_auto_enabled(void) { return true; }
void ota_auto_set_enabled(bool on) { (void)on; }
void confirm_show(const char *title, const char *message, const char *ok_label,
				  void (*on_ok)(void *user), void *user) {
	(void)title; (void)message; (void)ok_label; (void)on_ok; (void)user;
}
void confirm_notice(const char *title, const char *message) { (void)title; (void)message; }
void easteregg_attach(lv_obj_t *obj) { (void)obj; }
void easteregg_reset(void) {}
void factoryreset_run(void) {}
bool usbhostmode_release(bool restore) { (void)restore; return true; }
const char *sysinfo_device_name(void) { return "TempoTec V1"; }
const char *sysinfo_dac_info(void) { return "Dual CS43131"; }
const char *sysinfo_serial_number(void) { return "V1TEST0001"; }
const char *sysinfo_os_version(void) { return "1.7.0"; }
const char *sysinfo_build_version(void) { return "2026.12.15"; }
const char *sysinfo_base_build_version(void) { return "1.3"; }
bool sysinfo_sd_usage(sysinfo_storage_t *out) {
	if (out) memset(out, 0, sizeof(*out));
	return false;
}
void sysinfo_format_size(uint64_t bytes, char *out, size_t size) {
	(void)bytes;
	if (out && size) out[0] = '\0';
}
bool storage_sd_writable(void) { return true; }
char *read_battery_percent(void) { return "100"; }
bool read_battery_charging(void) { return false; }

// -- settings.c dependency stubs ---------------------------------------------

void timeset_show(void) {}
void language_bind_menu_row(lv_obj_t *row) { (void)row; }
static int kb_style_refresh_calls;
void keyboard_refresh_type(void) {}
void keyboard_refresh_style(void) { kb_style_refresh_calls++; }
void volumesteprow_build(lv_obj_t *parent) { (void)parent; }
bool headset_controls_enabled(void) { return false; }
void headset_set_controls_enabled(bool enabled) { (void)enabled; }
bool screenshot_enabled(void) { return false; }
void screenshot_set_enabled(bool enabled) { (void)enabled; }
bool addons_enabled(const char *id) { (void)id; return false; }
void topbar_refresh_volume(int percent) { (void)percent; }
int get_volume_percent(void) { return 50; }
bool display_rotation_supported(void) { return false; }
void display_set_rotated(bool rotated) { (void)rotated; }

bool quickpanel_both_sliders(void) { return false; }
void quickpanel_set_both_sliders(bool both) { (void)both; }
quickpanel_level_target_t quickpanel_level_target(void) { return QP_LEVEL_BRIGHTNESS; }
void quickpanel_set_level_target(quickpanel_level_target_t target) { (void)target; }
quickpanel_level_pair_t quickpanel_level_pair(void) { return QP_LEVEL_PAIR_BRIGHTNESS_VOLUME; }
void quickpanel_set_level_pair(quickpanel_level_pair_t pair) { (void)pair; }

bool volumereadout_enabled(void) { return false; }
void volumereadout_set_enabled(bool on) { (void)on; }
volumereadout_jack_t volumereadout_jack(void) { return VOLUMEREADOUT_JACK_PHONES; }
void volumereadout_set_jack(volumereadout_jack_t jack) { (void)jack; }

void power_set_double_tap_wake(bool on) { (void)on; }
bool power_double_tap_wake_supported(void) { return false; }
void power_set_screen_off_timeout(uint32_t ms) { (void)ms; }
void power_set_screen_off_enabled(bool enabled) { (void)enabled; }
void power_set_brightness(long value) { (void)value; }
long power_get_brightness(void) { return 50; }
long power_get_min_brightness(void) { return 1; }
long power_get_max_brightness(void) { return 100; }

bool screensaver_get_enabled(void) { return false; }
void screensaver_set_enabled(bool on) { (void)on; }
bool screensaver_get_show_chevron(void) { return false; }
void screensaver_set_show_chevron(bool on) { (void)on; }
screensaver_source_t screensaver_source(void) { return SCREENSAVER_SOURCE_ALBUM; }
void screensaver_set_source(screensaver_source_t source) { (void)source; }
bool screensaver_has_images(void) { return false; }
screensaver_style_t screensaver_style(void) { return SCREENSAVER_STYLE_FILL; }
void screensaver_set_style(screensaver_style_t style) { (void)style; }
bool screensaver_get_visualizer(void) { return false; }
void screensaver_set_visualizer(bool on) { (void)on; }
screensaver_viz_style_t screensaver_visualizer_style(void) { return SCREENSAVER_VIZ_STYLE_NEON; }
void screensaver_set_visualizer_style(screensaver_viz_style_t style) { (void)style; }
bool screensaver_get_visualizer_fullscreen(void) { return false; }
void screensaver_set_visualizer_fullscreen(bool on) { (void)on; }
unsigned screensaver_visualizer_layers(void) { return 0; }
void screensaver_set_visualizer_layers(unsigned layers) { (void)layers; }

// -- helpers -----------------------------------------------------------------

static lv_obj_t *find_label_with_text(lv_obj_t *root, const char *text) {
	if (!root || !text) return NULL;
	if (lv_obj_check_type(root, &lv_label_class) && strcmp(lv_label_get_text(root), text) == 0) {
		return root;
	}
	uint32_t n = lv_obj_get_child_count(root);
	for (uint32_t i = 0; i < n; i++) {
		lv_obj_t *found = find_label_with_text(lv_obj_get_child(root, (int32_t)i), text);
		if (found) return found;
	}
	return NULL;
}

static lv_obj_t *find_row_by_label(lv_obj_t *screen, const char *key) {
	lv_obj_t *label = find_label_with_text(screen, tr(key));
	assert(label != NULL);
	return lv_obj_get_parent(label);
}

static void toggle_switch(lv_obj_t *sw, bool on) {
	if (on) {
		lv_obj_add_state(sw, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(sw, LV_STATE_CHECKED);
	}
	lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, NULL);
}

static void check_toggle_geometry(lv_obj_t *screen, lv_obj_t *card, lv_obj_t *label, lv_obj_t *sw) {
	lv_obj_update_layout(screen);
	lv_area_t ca, la, sa;
	lv_obj_get_coords(card, &ca);
	lv_obj_get_coords(label, &la);
	lv_obj_get_coords(sw, &sa);

	assert(la.x1 >= ca.x1);
	assert(la.y1 >= ca.y1 && la.y2 <= ca.y2);
	assert(sa.x1 >= ca.x1 && sa.x2 <= ca.x2);
	assert(sa.y1 >= ca.y1 && sa.y2 <= ca.y2);
	// Label text area reserves right padding for the switch, so its ink stays
	// clear of the switch widget.
	int32_t pad_right = lv_obj_get_style_pad_right(label, LV_PART_MAIN);
	assert(la.x2 - pad_right <= sa.x1);
}

static void check_all_languages_and_themes(const char *lang_dir, lv_obj_t *card, lv_obj_t *label, lv_obj_t *sw) {
	DIR *d = opendir(lang_dir);
	assert(d != NULL);
	struct dirent *ent;
	int languages = 0;
	while ((ent = readdir(d)) != NULL) {
		size_t len = strlen(ent->d_name);
		if (len < 5 || strcmp(ent->d_name + len - 4, ".ini") != 0) continue;
		char language[128];
		snprintf(language, sizeof(language), "%.*s", (int)(len - 4), ent->d_name);
		assert(lang_set(language));

		const char *translated = tr("system_developer_mode");
		assert(translated != NULL && translated[0] != '\0');
		assert(strcmp(translated, "system_developer_mode") != 0);
		assert(strcmp(lv_label_get_text(label), translated) == 0);

		for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
			theme_set_kind((theme_kind_t)kind);
			check_toggle_geometry(systempage_screen, card, label, sw);
		}
		languages++;
	}
	closedir(d);
	assert(languages == 12);

	// Also verify larger text size in English across all themes.
	assert(lang_set("English"));
	font_ui_24 = lv_font_montserrat_20;
	lv_label_set_text(label, tr("system_developer_mode"));
	for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
		theme_set_kind((theme_kind_t)kind);
		check_toggle_geometry(systempage_screen, card, label, sw);
	}
}

int main(int argc, char **argv) {
	assert(argc == 2 || argc == 3);
	const char *lang_dir = argv[1];
	bool start_unlocked = argc == 3 && strcmp(argv[2], "saved") == 0;

	char dir[] = "/tmp/sonix-system-devmode-XXXXXX";
	assert(mkdtemp(dir) != NULL);
	char cfg_path[256];
	snprintf(cfg_path, sizeof(cfg_path), "%s/device_config.ini", dir);

	if (start_unlocked) {
		FILE *f = fopen(cfg_path, "w");
		assert(f != NULL);
		fprintf(f, "[ui]\nlanguage = English\n\n[system]\ndevoptions_unlocked = 1\n");
		fclose(f);
	}

	config_init(cfg_path);
	if (!start_unlocked) {
		config_set("ui", "language", "English");
	}
	lang_init(lang_dir);
	init_fonts();
	lv_init();
	lv_display_create(bp_screen_w(), bp_screen_h());
	theme_init();

	gui_config_t cfg = {bp_screen_w(), bp_screen_h(), bp_padding(), bp_status_bar_h(), dir};

	appearance_screen = lv_obj_create(NULL);
	ccsettings_screen = lv_obj_create(NULL);
	devoptions_screen = lv_obj_create(NULL);
	language_screen = lv_obj_create(NULL);
	plugins_screen = lv_obj_create(NULL);
	kblayoutpage_screen = lv_obj_create(NULL);
	powersettings_screen = lv_obj_create(NULL);
	remap_screen = lv_obj_create(NULL);
	settings_screen = lv_obj_create(NULL);
	systempage_screen = lv_obj_create(NULL);
	sysinfo_screen = lv_obj_create(NULL);

	// Match gui.c init order: settings_init() before systempage_init().
	settings_init(&cfg);
	systempage_init(&cfg);

	lv_obj_t *devoptions_row = find_row_by_label(settings_screen, "developer_options");
	lv_obj_t *settings_container = lv_obj_get_parent(devoptions_row);
	lv_obj_t *devmode_card = find_row_by_label(systempage_screen, "system_developer_mode");
	lv_obj_t *devmode_label = lv_obj_get_child(devmode_card, 0);
	lv_obj_t *devmode_switch = lv_obj_get_child(devmode_card, 1);
	assert(lv_obj_check_type(devmode_switch, &lv_switch_class));

	// Position in System: below Update notifications and above Factory reset.
	lv_obj_t *notices_card = find_row_by_label(systempage_screen, "system_update_auto_notices");
	lv_obj_t *reset_row = find_row_by_label(systempage_screen, "system_factory_reset");
	lv_screen_load(systempage_screen);
	lv_obj_update_layout(systempage_screen);
	lv_area_t notices_a, devmode_a, reset_a;
	lv_obj_get_coords(notices_card, &notices_a);
	lv_obj_get_coords(devmode_card, &devmode_a);
	lv_obj_get_coords(reset_row, &reset_a);
	assert(devmode_a.y1 >= notices_a.y2);
	assert(reset_a.y1 >= devmode_a.y2);

	if (start_unlocked) {
		assert(systempage_devoptions_unlocked());
		assert(lv_obj_has_state(devmode_switch, LV_STATE_CHECKED));
		assert(!lv_obj_is_hidden(devoptions_row));

		// Turning the toggle off hides Developer options and persists 0.
		toggle_switch(devmode_switch, false);
		assert(!systempage_devoptions_unlocked());
		assert(!lv_obj_has_state(devmode_switch, LV_STATE_CHECKED));
		assert(lv_obj_is_hidden(devoptions_row));

		config_init(cfg_path);
		assert(config_get_int("system", "devoptions_unlocked", 1) == 0);
		printf("PASS system developer mode (saved=1): starts enabled, toggle off hides row and persists\n");
	} else {
		// Default off: switch unchecked and Developer options hidden in Settings.
		assert(!systempage_devoptions_unlocked());
		assert(!lv_obj_has_state(devmode_switch, LV_STATE_CHECKED));
		assert(lv_obj_is_hidden(devoptions_row));

		// Toggle ON: shows Developer options in Settings and persists 1.
		toggle_switch(devmode_switch, true);
		assert(systempage_devoptions_unlocked());
		assert(lv_obj_has_state(devmode_switch, LV_STATE_CHECKED));
		assert(!lv_obj_is_hidden(devoptions_row));
		config_init(cfg_path);
		assert(config_get_int("system", "devoptions_unlocked", 0) == 1);

		// Scroll Settings to the very bottom with Developer options visible,
		// then turn Developer mode off from System: Settings must not remain
		// scrolled past the new bottom.
		lv_screen_load(settings_screen);
		lv_obj_update_layout(settings_screen);
		lv_obj_scroll_to_y(settings_container, 10000, LV_ANIM_OFF);
		lv_obj_update_layout(settings_screen);
		assert(lv_obj_get_scroll_top(settings_container) > 0);

		lv_screen_load(systempage_screen);
		toggle_switch(devmode_switch, false);
		assert(!systempage_devoptions_unlocked());
		assert(lv_obj_is_hidden(devoptions_row));
		config_init(cfg_path);
		assert(config_get_int("system", "devoptions_unlocked", 1) == 0);

		lv_screen_load(settings_screen);
		lv_obj_update_layout(settings_screen);
		assert(lv_obj_get_scroll_bottom(settings_container) >= 0);

		// Five taps on Build number in System > About still unlock Developer
		// options and keep the System toggle synced.
		lv_obj_t *build_row = find_row_by_label(sysinfo_screen, "system_build_number");
		lv_screen_load(sysinfo_screen);
		for (int i = 0; i < 4; i++) {
			lv_obj_send_event(build_row, LV_EVENT_CLICKED, NULL);
			assert(!systempage_devoptions_unlocked());
			assert(lv_obj_is_hidden(devoptions_row));
			assert(!lv_obj_has_state(devmode_switch, LV_STATE_CHECKED));
		}
		lv_obj_send_event(build_row, LV_EVENT_CLICKED, NULL);
		assert(systempage_devoptions_unlocked());
		assert(!lv_obj_is_hidden(devoptions_row));
		assert(lv_obj_has_state(devmode_switch, LV_STATE_CHECKED));

		// Turning the toggle off hides it again and resets build-tap progress.
		lv_screen_load(systempage_screen);
		toggle_switch(devmode_switch, false);
		assert(!systempage_devoptions_unlocked());
		assert(lv_obj_is_hidden(devoptions_row));

		lv_screen_load(sysinfo_screen);
		for (int i = 0; i < 4; i++) {
			lv_obj_send_event(build_row, LV_EVENT_CLICKED, NULL);
			assert(!systempage_devoptions_unlocked());
		}
		lv_obj_send_event(build_row, LV_EVENT_CLICKED, NULL);
		assert(systempage_devoptions_unlocked());
		assert(!lv_obj_is_hidden(devoptions_row));
		assert(lv_obj_has_state(devmode_switch, LV_STATE_CHECKED));

		// Verify live translations and layout across all 12 languages, 5 themes and large text.
		lv_screen_load(systempage_screen);
		check_all_languages_and_themes(lang_dir, devmode_card, devmode_label, devmode_switch);

		// Verify Settings -> More -> Flat square keys toggle persistence & 12-language fit.
		lv_obj_t *more_row = find_row_by_label(settings_screen, "more");
		captured_screen = NULL;
		lv_obj_send_event(more_row, LV_EVENT_CLICKED, NULL);
		assert(captured_screen != NULL);
		lv_obj_t *other_screen = captured_screen;
		lv_screen_load(other_screen);
		lv_obj_t *flat_card = find_row_by_label(other_screen, "settings_keyboard_flat");
		lv_obj_t *flat_label = lv_obj_get_child(flat_card, 0);
		lv_obj_t *flat_sw = lv_obj_get_child(flat_card, 1);
		assert(!lv_obj_has_state(flat_sw, LV_STATE_CHECKED));
		int before_calls = kb_style_refresh_calls;
		toggle_switch(flat_sw, true);
		assert(kb_style_refresh_calls == before_calls + 1);
		config_init(cfg_path);
		assert(config_get_int("other", "keyboard_flat", 0) == 1);
		toggle_switch(flat_sw, false);
		assert(kb_style_refresh_calls == before_calls + 2);
		config_init(cfg_path);
		assert(config_get_int("other", "keyboard_flat", 1) == 0);
		for (int kind = 0; kind < THEME_KIND_COUNT; kind++) {
			theme_set_kind((theme_kind_t)kind);
			check_toggle_geometry(other_screen, flat_card, flat_label, flat_sw);
		}

		printf("PASS system developer mode: toggle on/off, Settings visibility, scroll clamp, 5-tap sync, 12 languages, 5 themes\n");
	}

	unlink(cfg_path);
	rmdir(dir);
	lv_deinit();
	return 0;
}
