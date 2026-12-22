#include "settings.h"

#include <stdio.h>
#include <stdlib.h>

#include "lvgl/lvgl.h"

#include "src/gui/settings/appearance.h"
#include "src/gui/settings/ccsettings.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/settings/devoptions.h"
#include "src/gui/settings/language.h"
#include "src/gui/settings/plugins.h"
#include "src/gui/board_profile.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/settings/kblayoutpage.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/powersettings.h"
#include "src/gui/shell/quickpanel.h"
#include "src/gui/settings/remap.h"
#include "src/gui/settings/volumesteprow.h"
#include "src/gui/settings/screensaver.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/settings/systempage.h"
#include "src/gui/shell/theme.h"
#include "src/gui/settings/timeset.h"
#include "src/gui/shell/topbar.h"
#include "src/gui/shell/volumereadout.h"
#include "src/system/audio/alsa-controls.h"
#include "src/system/addons/addons.h"
#include "src/system/core/config.h"
#include "src/system/audio/headset.h"
#include "src/system/core/lang.h"
#include "src/system/device/power.h"
#include "src/system/device/screenshot.h"
#include "src/system/device/system.h"

lv_obj_t *settings_screen;

static void clock_clicked_cb(lv_event_t *e) {
	(void)e;
	timeset_show();
}

// In-line remote keys on the headphone cable: play/pause and the two skips.
// Under More, since it is touched when headphones change, not daily.
static lv_obj_t *headset_switch;

static void headset_toggled_cb(lv_event_t *e) {
	(void)e;
	headset_set_controls_enabled(lv_obj_has_state(headset_switch, LV_STATE_CHECKED));
}

// Firmware update lives on the System page; see systempage.c.

// ---------------------------------------------------------------------------
// Screen: the panel brightness, a continuous slider written straight to the
// backlight (power_set_brightness), like the stock player's brightness bar.
// The chosen level is saved and handed to power_init() on the next boot.
// ---------------------------------------------------------------------------

static lv_obj_t *screensettings_screen;
static lv_obj_t *othersettings_screen;
static lv_obj_t *brightness_slider;
static lv_obj_t *brightness_value;
static lv_obj_t *cc_level_pills, *cc_level_pill[3]; // what the control centre's rail(s) are for
static lv_obj_t *cc_level_note;
static lv_obj_t *cc_both_switch;
// The volume read as a voltage (volumereadout.h): the switch, and under it the
// socket the figure is for.
static lv_obj_t *volume_voltage_switch;
static lv_obj_t *volume_voltage_pills;
static lv_obj_t *volume_voltage_phones_pill;
static lv_obj_t *volume_voltage_balanced_pill;
static lv_obj_t *screen_off_value;
static lv_obj_t *screen_off_slider;
static lv_obj_t *doubletap_switch;
static lv_obj_t *screensaver_switch;
static lv_obj_t *screensaver_chevron_row, *screensaver_chevron_switch;
static lv_obj_t *screensaver_visualizer_switch;
static lv_obj_t *screensaver_pills;
static lv_obj_t *screensaver_album_pill;
static lv_obj_t *screensaver_images_pill;
static lv_obj_t *screensaver_auto_pill;
static lv_obj_t *screensaver_style_group; // "Album art", under the pills above
static lv_obj_t *screensaver_fill_pill;
static lv_obj_t *screensaver_framed_pill;
static lv_obj_t *screensaver_viz_card, *screensaver_viz_pills, *screensaver_fullscreen_row;
static lv_obj_t *screensaver_fullscreen_switch, *screensaver_layers_group;
static const char *const viz_styles[] = {
	[SCREENSAVER_VIZ_STYLE_NEON] = "screensaver_viz_neon",
	[SCREENSAVER_VIZ_STYLE_LED] = "screensaver_viz_led",
	[SCREENSAVER_VIZ_STYLE_FILAMENTS] = "screensaver_viz_filaments",
	[SCREENSAVER_VIZ_STYLE_PULSE_LINES] = "screensaver_viz_pulse_lines",
	[SCREENSAVER_VIZ_STYLE_TAPE_DECK] = "screensaver_viz_tape_deck",
};
static lv_obj_t *screensaver_viz_style_pills[sizeof(viz_styles) / sizeof(viz_styles[0])];
static const struct {
	const char *label;
	filaments_layer_t layer;
} viz_layers[] = {
	{"screensaver_viz_sharp", FILAMENTS_SHARP},
	{"screensaver_viz_soft", FILAMENTS_SOFT},
	{"screensaver_viz_sparks", FILAMENTS_SPARKS},
	{"screensaver_viz_tunnel", FILAMENTS_TUNNEL},
};
static lv_obj_t *screensaver_layer_pills[sizeof(viz_layers) / sizeof(viz_layers[0])];
static lv_obj_t *rotate_switch;

static void doubletap_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(doubletap_switch, LV_STATE_CHECKED);
	config_set_int("screen", "double_tap_wake", on ? 1 : 0);
	config_save();
	power_set_double_tap_wake(on);
}

// The pills under the switch, and which of them is lit. Hidden with the
// screensaver off: "album or pictures" means nothing when there is no
// screensaver to show either. Likewise the album's Fill and Framed under them,
// which mean nothing unless it is the album being shown.
static void screensaver_refresh(void) {
	if (!screensaver_switch) {
		return;
	}
	bool on = screensaver_get_enabled();
	if (on) {
		lv_obj_add_state(screensaver_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(screensaver_pills, false);
	} else {
		lv_obj_remove_state(screensaver_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(screensaver_pills, true);
	}
	lv_obj_set_hidden(screensaver_chevron_row, !on);
	if (screensaver_get_show_chevron())
		lv_obj_add_state(screensaver_chevron_switch, LV_STATE_CHECKED);
	else
		lv_obj_remove_state(screensaver_chevron_switch, LV_STATE_CHECKED);

	screensaver_source_t source = screensaver_source();
	settingsrow_pill_active(screensaver_album_pill, source == SCREENSAVER_SOURCE_ALBUM);
	settingsrow_pill_active(screensaver_images_pill, source == SCREENSAVER_SOURCE_IMAGES);
	settingsrow_pill_active(screensaver_auto_pill, source == SCREENSAVER_SOURCE_AUTO);

	// How the album is drawn, under its pill: only while the album is what
	// the screensaver shows. A folder picture is made for the screen and is
	// always drawn the one way, and Auto draws neither way.
	bool viz = screensaver_get_visualizer();
	lv_obj_set_hidden(screensaver_style_group, !on || source != SCREENSAVER_SOURCE_ALBUM || viz);
	screensaver_style_t style = screensaver_style();
	settingsrow_pill_active(screensaver_fill_pill, style == SCREENSAVER_STYLE_FILL);
	settingsrow_pill_active(screensaver_framed_pill, style == SCREENSAVER_STYLE_FRAMED);

	if (screensaver_viz_card) {
		bool viz_source = on && (source == SCREENSAVER_SOURCE_ALBUM || source == SCREENSAVER_SOURCE_AUTO);
		lv_obj_set_hidden(screensaver_viz_card, !viz_source);
		lv_obj_set_hidden(screensaver_viz_pills, !viz);
		lv_obj_set_hidden(screensaver_fullscreen_row, !viz_source || !viz);
		if (screensaver_get_visualizer_fullscreen())
			lv_obj_add_state(screensaver_fullscreen_switch, LV_STATE_CHECKED);
		else
			lv_obj_remove_state(screensaver_fullscreen_switch, LV_STATE_CHECKED);
		screensaver_viz_style_t viz_style = screensaver_visualizer_style();
		for (size_t i = 0; i < sizeof(viz_styles) / sizeof(viz_styles[0]); i++) {
			settingsrow_pill_active(screensaver_viz_style_pills[i], i == (size_t)viz_style);
		}
		lv_obj_set_hidden(screensaver_layers_group, !viz || viz_style != SCREENSAVER_VIZ_STYLE_FILAMENTS);
		unsigned layers = screensaver_visualizer_layers();
		for (size_t i = 0; i < sizeof(viz_layers) / sizeof(viz_layers[0]); i++) {
			settingsrow_pill_active(screensaver_layer_pills[i], layers & viz_layers[i].layer);
		}
	}
}

static void screensaver_visualizer_cb(lv_event_t *e) {
    (void)e;
    screensaver_set_visualizer(lv_obj_has_state(screensaver_visualizer_switch, LV_STATE_CHECKED));
    screensaver_refresh();
}

static void screensaver_toggle_cb(lv_event_t *e) {
	(void)e;
	// Just the setting: the screensaver belongs to the next wake, not to the
	// moment the switch is flipped.
	screensaver_set_enabled(lv_obj_has_state(screensaver_switch, LV_STATE_CHECKED));
	screensaver_refresh();
}

static void screensaver_chevron_cb(lv_event_t *e) {
	lv_obj_t *toggle = lv_event_get_target_obj(e);
	screensaver_set_show_chevron(lv_obj_has_state(toggle, LV_STATE_CHECKED));
}

static void screensaver_source_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	screensaver_source_t chosen = (screensaver_source_t)(intptr_t)lv_event_get_user_data(e);

	// Pictures is refused rather than accepted-and-blank: the folder is judged
	// now, while the user is looking at the answer, instead of at a wake hours
	// later with nothing to show and no way to tell why. Auto needs the same
	// folder for the moments nothing plays.
	if ((chosen == SCREENSAVER_SOURCE_IMAGES || chosen == SCREENSAVER_SOURCE_AUTO) && !screensaver_has_images()) {
		confirm_notice("settings_no_pictures_to_show", "screensaver_empty_note");
		screensaver_set_source(SCREENSAVER_SOURCE_ALBUM);
		screensaver_refresh();
		return;
	}

	screensaver_set_source(chosen);
	screensaver_refresh();
}

// Fill or Framed. Nothing to judge first, unlike Pictures: either one draws
// whatever artwork the playing track has.
static void screensaver_style_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	screensaver_set_style((screensaver_style_t)(intptr_t)lv_event_get_user_data(e));
	screensaver_refresh();
}

static void screensaver_viz_style_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	screensaver_set_visualizer_style((screensaver_viz_style_t)(intptr_t)lv_event_get_user_data(e));
	screensaver_refresh();
}

static void screensaver_fullscreen_cb(lv_event_t *e) {
	lv_obj_t *toggle = lv_event_get_target_obj(e);
	screensaver_set_visualizer_fullscreen(lv_obj_has_state(toggle, LV_STATE_CHECKED));
}

static void screensaver_layer_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) return;
	unsigned layer = (unsigned)(intptr_t)lv_event_get_user_data(e);
	screensaver_set_visualizer_layers(screensaver_visualizer_layers() ^ layer);
	screensaver_refresh();
}

// Rotate screen: the picture turns 180 degrees and the touch panel with it.
// The skip keys do not: the button remap page is where a user who wants them
// the other way round says so.
static void rotate_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(rotate_switch, LV_STATE_CHECKED);

	display_set_rotated(on);

	config_set_int("screen", "rotate_180", on ? 1 : 0);
	config_save();

	if (on && !display_rotation_supported()) {
		gui_notify_popup("settings_rotation_unavailable");
	}
}

// The lowest level offered. The stock player never writes below 5 of its
// Blanking this panel powers its touch controller down with it, so the only
// way back is the power key. Thirty seconds is the default; "never" is there
// for anyone who would rather not be caught out by it.
//
// The setting is written under [power], where it has always lived: it is read
// by power.c, and moving the key would lose everybody's choice.
static const struct {
	int seconds;
	const char *label;
} SCREEN_OFF[] = {
	{0, "power_never"},		 {15, "power_15_seconds"}, {30, "power_30_seconds"},
	{60, "power_1_minute"},	 {120, "power_2_minutes"}, {300, "power_5_minutes"},
};
#define SCREEN_OFF_COUNT ((int)(sizeof(SCREEN_OFF) / sizeof(SCREEN_OFF[0])))
#define SCREEN_OFF_DEFAULT 30

static int screen_off_index(void) {
	int seconds = (int)config_get_int("power", "screen_off_seconds", SCREEN_OFF_DEFAULT);
	for (int i = 0; i < SCREEN_OFF_COUNT; i++) {
		if (SCREEN_OFF[i].seconds == seconds) {
			return i;
		}
	}
	return 2; // the 30 second default
}

void settings_apply_screen_off(void) {
	int seconds = SCREEN_OFF[screen_off_index()].seconds;
	power_set_screen_off_timeout((uint32_t)seconds * 1000);
	power_set_screen_off_enabled(seconds > 0);
}

static void screen_off_changed_cb(lv_event_t *e) {
	(void)e;
	int index = (int)lv_slider_get_value(screen_off_slider);
	config_set_int("power", "screen_off_seconds", SCREEN_OFF[index].seconds);
	config_save();
	settings_apply_screen_off();
	lv_label_set_text(screen_off_value, tr(SCREEN_OFF[index].label));
}

static void brightness_show_value(long value, long max) {
	lv_label_set_text_fmt(brightness_value, "%d%%", (int)((value * 100 + max / 2) / max));
}

// Live while dragging: the panel follows the finger.
static void brightness_changed_cb(lv_event_t *e) {
	(void)e;
	long value = lv_slider_get_value(brightness_slider);
	power_set_brightness(value);
	brightness_show_value(value, lv_slider_get_max_value(brightness_slider));
}

// Persisted once, when the finger lifts -- not on every pixel of the drag.
static void brightness_released_cb(lv_event_t *e) {
	(void)e;
	config_set_int("screen", "brightness", (int)lv_slider_get_value(brightness_slider));
	config_save();
}

// One row of three pills serves both settings: a single rail picks one of its
// three jobs, two rails pick which pair of those jobs to show. The labels and
// the active pill change with the Both sliders switch, but neither choice is
// lost when the switch flips back.
static void cc_level_refresh(void) {
	static const char *single_tags[3] = {
		"settings_cc_slider_brightness", "settings_cc_slider_volume", "settings_cc_slider_soundfield"
	};
	static const char *pair_tags[3] = {
		"settings_cc_pair_bright_vol", "settings_cc_pair_bright_sf", "settings_cc_pair_vol_sf"
	};
	bool both = quickpanel_both_sliders();
	bool soundfield = addons_enabled("soundfield");
	int active = both ? (int)quickpanel_level_pair() : (int)quickpanel_level_target();
	for (int i = 0; i < 3; i++) {
		if (!cc_level_pill[i]) continue;
		lv_label_set_text(lv_obj_get_child(cc_level_pill[i], 0), tr(both ? pair_tags[i] : single_tags[i]));
		settingsrow_pill_active(cc_level_pill[i], i == active);
		// A module switched off in Plugins has no width to move, so both
		// pairs that contain it are unavailable until it is on again.
		bool sf_choice = both ? i > 0 : i == QP_LEVEL_SOUNDFIELD;
		lv_obj_set_state(cc_level_pill[i], LV_STATE_DISABLED, sf_choice && !soundfield);
	}
	if (cc_level_note) lv_label_set_text(cc_level_note, tr(both ? "settings_cc_pair_note" : "settings_cc_slider_note"));
}

static void cc_level_pick_cb(lv_event_t *e) {
	int choice = (int)(intptr_t)lv_event_get_user_data(e);
	bool both = quickpanel_both_sliders();
	bool soundfield = addons_enabled("soundfield");
	if (!soundfield && (both ? choice > 0 : choice == QP_LEVEL_SOUNDFIELD)) {
		return; // a module switched off in Plugins has no width to move
	}
	if (both) {
		quickpanel_set_level_pair((quickpanel_level_pair_t)choice);
	} else {
		quickpanel_set_level_target((quickpanel_level_target_t)choice);
	}
	cc_level_refresh();
}

static void cc_both_toggled_cb(lv_event_t *e) {
	(void)e;
	quickpanel_set_both_sliders(lv_obj_has_state(cc_both_switch, LV_STATE_CHECKED));
	cc_level_refresh();
}

// Volume as voltage: the switch, the two sockets under it, and which of them
// is lit. The pills hide with the switch off, as the screensaver's do: which
// socket means nothing while the reading is the plain number.
static void volume_voltage_refresh(void) {
	if (!volume_voltage_switch) {
		return;
	}
	bool on = volumereadout_enabled();
	lv_obj_set_state(volume_voltage_switch, LV_STATE_CHECKED, on);
	lv_obj_set_hidden(volume_voltage_pills, !on);

	volumereadout_jack_t jack = volumereadout_jack();
	settingsrow_pill_active(volume_voltage_phones_pill, jack == VOLUMEREADOUT_JACK_PHONES);
	settingsrow_pill_active(volume_voltage_balanced_pill, jack == VOLUMEREADOUT_JACK_BALANCED);
}

// Either of the two repaints the status bar at once. It is in view right above
// the page, and it is where the user looks to see what the switch just did.
static void volume_voltage_toggled_cb(lv_event_t *e) {
	(void)e;
	volumereadout_set_enabled(lv_obj_has_state(volume_voltage_switch, LV_STATE_CHECKED));
	volume_voltage_refresh();
	topbar_refresh_volume(get_volume_percent());
}

static void volume_voltage_jack_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	volumereadout_set_jack((volumereadout_jack_t)(intptr_t)lv_event_get_user_data(e));
	volume_voltage_refresh();
	topbar_refresh_volume(get_volume_percent());
}

// The panel's real range is only known after power_init() has run, which is
// after the GUI is built -- so the slider syncs itself every time the page
// comes up.
static void screensettings_loaded_cb(lv_event_t *e) {
	(void)e;
	long max = power_get_max_brightness();
	if (max <= 0) {
		max = 100;
	}
	long floor = power_get_min_brightness();
	lv_slider_set_range(brightness_slider, (int32_t)floor, (int32_t)max);

	long value = power_get_brightness();
	if (value < floor) {
		value = max;
	}
	lv_slider_set_value(brightness_slider, (int32_t)value, LV_ANIM_OFF);
	brightness_show_value(value, max);
}

// The slider's fill re-reads the palette after a theme/accent change.
static void refresh_brightness_slider(void) {
	theme_apply_slider_knob(brightness_slider);
	if (brightness_slider) {
		lv_obj_set_style_bg_color(brightness_slider, theme()->accent, LV_PART_INDICATOR);
		lv_obj_set_style_bg_color(brightness_slider, theme()->text_secondary, LV_PART_MAIN);
	}
}

static void build_screen_page(gui_config_t *cfg) {
	screensettings_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(screensettings_screen, cfg, "settings_screen");

	// The brightness card: name up top, the current percent on the right, a
	// full-width slider underneath.
	lv_obj_t *card = lv_obj_create(container);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, bp_pick(84, 140));
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, bp_pick(bp_tile_radius(), 12), 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_hor(card, bp_pick(8, 20), 0);
	lv_obj_set_style_pad_ver(card, bp_pick(8, 14), 0);
	lv_obj_set_scrollable(card, false);

	lv_obj_t *label = lv_label_create(card);
	lv_label_set_text(label, tr("brightness"));
	lv_obj_add_style(label, &theme_style_text, 0);
	lv_obj_set_style_text_font(label, &font_ui_24, 0);
	lv_obj_align(label, LV_ALIGN_TOP_LEFT, 0, 0);

	brightness_value = lv_label_create(card);
	lv_obj_add_style(brightness_value, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(brightness_value, &font_ui_24, 0);
	lv_obj_align(brightness_value, LV_ALIGN_TOP_RIGHT, 0, 0);
	lv_label_set_text(brightness_value, "");

	// The Adwaita slider: thin round trough, accent fill, white knob.
	// Inset the track slightly so the round knob and its border/shadow never
	// overhang the card's horizontal padding at 1% or 100%.
	brightness_slider = lv_slider_create(card);
	lv_obj_set_width(brightness_slider, bp_pick(lv_pct(92), lv_pct(96)));
	lv_obj_set_height(brightness_slider, 10);
	lv_obj_align(brightness_slider, LV_ALIGN_BOTTOM_MID, 0, bp_pick(-9, -14));
	lv_slider_set_range(brightness_slider, 1, 100);

	lv_obj_set_style_radius(brightness_slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
	lv_obj_set_style_bg_color(brightness_slider, theme()->text_secondary, LV_PART_MAIN);
	lv_obj_set_style_bg_opa(brightness_slider, LV_OPA_40, LV_PART_MAIN);

	lv_obj_set_style_radius(brightness_slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(brightness_slider, theme()->accent, LV_PART_INDICATOR);

	lv_obj_set_style_radius(brightness_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
	lv_obj_set_style_bg_color(brightness_slider, lv_color_white(), LV_PART_KNOB);
	theme_apply_slider_knob(brightness_slider);
	lv_obj_set_style_pad_all(brightness_slider, bp_pick(5, 8), LV_PART_KNOB);
	lv_obj_set_style_shadow_width(brightness_slider, 8, LV_PART_KNOB);
	lv_obj_set_style_shadow_opa(brightness_slider, LV_OPA_30, LV_PART_KNOB);
	lv_obj_set_style_shadow_color(brightness_slider, lv_color_black(), LV_PART_KNOB);
	lv_obj_set_style_shadow_offset_y(brightness_slider, 1, LV_PART_KNOB);

	// A slim trough is a hard touch target; let the finger land anywhere in
	// the card's lower half.
	lv_obj_set_ext_click_area(brightness_slider, 24);

	lv_obj_add_event_cb(brightness_slider, brightness_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);
	lv_obj_add_event_cb(brightness_slider, brightness_released_cb, LV_EVENT_RELEASED, NULL);

	// What the slider(s) under the control centre's buttons are for. A single
	// rail picks brightness (where the stock firmware puts it), volume, or
	// Soundfield width; two rails pick any pair of those three. A player that
	// only ever used the old volume switch sees Volume selected here, which
	// is the answer it already gave.
	settingsrow_pills(container, "settings_cc_slider", &cc_level_pills);
	cc_level_pill[QP_LEVEL_BRIGHTNESS] =
		settingsrow_pill(cc_level_pills, "settings_cc_slider_brightness", QP_LEVEL_BRIGHTNESS, cc_level_pick_cb);
	cc_level_pill[QP_LEVEL_VOLUME] =
		settingsrow_pill(cc_level_pills, "settings_cc_slider_volume", QP_LEVEL_VOLUME, cc_level_pick_cb);
	cc_level_pill[QP_LEVEL_SOUNDFIELD] =
		settingsrow_pill(cc_level_pills, "settings_cc_slider_soundfield", QP_LEVEL_SOUNDFIELD, cc_level_pick_cb);
	if (!addons_enabled("soundfield")) {
		lv_obj_set_state(cc_level_pill[QP_LEVEL_SOUNDFIELD], LV_STATE_DISABLED, true);
	}
	cc_level_refresh();
	cc_level_note = lv_label_create(container);
	lv_label_set_long_mode(cc_level_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(cc_level_note, lv_pct(100));
	lv_obj_add_style(cc_level_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(cc_level_note, &font_ui_22, 0);
	lv_label_set_text(cc_level_note, tr("settings_cc_slider_note"));

	settingsrow_toggle(container, "settings_cc_both", &cc_both_switch, cc_both_toggled_cb);
	lv_obj_set_state(cc_both_switch, LV_STATE_CHECKED, quickpanel_both_sliders());
	lv_obj_t *cc_both_note = lv_label_create(container);
	lv_label_set_long_mode(cc_both_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(cc_both_note, lv_pct(100));
	lv_obj_add_style(cc_both_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(cc_both_note, &font_ui_22, 0);
	lv_label_set_text(cc_both_note, tr("settings_cc_both_note"));

	// What the volume is read as, in the status bar and on the volume bar: the
	// 0-100 it has always been, or what the socket puts out at that level
	// (volumereadout.h). The pills are the socket, and they are asked because
	// this board has no way of telling which of the two is in use.
	settingsrow_toggle_pills(container, "settings_volume_voltage", volume_voltage_toggled_cb, &volume_voltage_switch,
							 &volume_voltage_pills);
	volume_voltage_phones_pill = settingsrow_pill(volume_voltage_pills, "settings_volume_voltage_phones",
												  VOLUMEREADOUT_JACK_PHONES, volume_voltage_jack_cb);
	volume_voltage_balanced_pill = settingsrow_pill(volume_voltage_pills, "settings_volume_voltage_balanced",
													VOLUMEREADOUT_JACK_BALANCED, volume_voltage_jack_cb);
	volume_voltage_refresh();
	lv_obj_t *volume_voltage_note = lv_label_create(container);
	lv_label_set_long_mode(volume_voltage_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(volume_voltage_note, lv_pct(100));
	lv_obj_add_style(volume_voltage_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(volume_voltage_note, &font_ui_22, 0);
	lv_label_set_text(volume_voltage_note, tr("settings_volume_voltage_note"));

	// How long the panel waits before it goes dark. Straight under the
	// brightness: both are about the panel, and the one that switches it off is
	// the first thing looked for after the one that sets how bright it is.
	settingsrow_slider(container, "power_screen_off", SCREEN_OFF_COUNT, &screen_off_value, &screen_off_slider,
					   screen_off_changed_cb);
	lv_slider_set_value(screen_off_slider, screen_off_index(), LV_ANIM_OFF);
	lv_label_set_text(screen_off_value, tr(SCREEN_OFF[screen_off_index()].label));

	// Double-tap to wake: the touch controller's gesture mode. With the
	// screen off, two taps light it back up -- the way the stock player's
	// option works, through the same sysfs switch.
	// Not on the R1, whose touch controller sleeps with the panel.
	if (power_double_tap_wake_supported()) {
		settingsrow_toggle(container, "settings_double_tap_to_wake", &doubletap_switch, doubletap_toggle_cb);
		if (config_get_int("screen", "double_tap_wake", 0)) {
			lv_obj_add_state(doubletap_switch, LV_STATE_CHECKED);
		}
	}

	// The screensaver: a picture, the track and the time over everything else
	// the moment the panel lights back up. A swipe up puts it away. The pills
	// say where the picture comes from -- the record being played, the card's
	// own Screensaver folder, or both at once: the visualizer while music
	// plays and a folder picture while it does not.
	lv_obj_t *screensaver_card = settingsrow_toggle_pills(container, "screensaver", screensaver_toggle_cb,
														  &screensaver_switch, &screensaver_pills);
	screensaver_album_pill =
		settingsrow_pill(screensaver_pills, "screensaver_source_album", SCREENSAVER_SOURCE_ALBUM, screensaver_source_cb);
	screensaver_images_pill =
		settingsrow_pill(screensaver_pills, "screensaver_source_images", SCREENSAVER_SOURCE_IMAGES, screensaver_source_cb);
	screensaver_auto_pill =
		settingsrow_pill(screensaver_pills, "screensaver_source_auto", SCREENSAVER_SOURCE_AUTO, screensaver_source_cb);
	// And how the album is drawn: filling the screen, enlarged to do it, or
	// framed with margins at its own resolution. In the same card, since it
	// is a detail of the Album pill above it rather than a setting of its own.
	lv_obj_t *style_pills = NULL;
	screensaver_style_group = settingsrow_pills_group(screensaver_card, "screensaver_album_art", &style_pills);
	screensaver_fill_pill =
		settingsrow_pill(style_pills, "screensaver_style_fill", SCREENSAVER_STYLE_FILL, screensaver_style_cb);
	screensaver_framed_pill =
		settingsrow_pill(style_pills, "screensaver_style_framed", SCREENSAVER_STYLE_FRAMED, screensaver_style_cb);

	screensaver_chevron_row = settingsrow_toggle(container, "screensaver_chevron", &screensaver_chevron_switch,
												   screensaver_chevron_cb);

	// Settings for the Album and Auto sources; plain folder pictures take
	// precedence over the visualizer entirely.
	screensaver_viz_card = settingsrow_toggle_pills(container, "screensaver_visualizer", screensaver_visualizer_cb,
												  &screensaver_visualizer_switch, &screensaver_viz_pills);
	for (size_t i = 0; i < sizeof(viz_styles) / sizeof(viz_styles[0]); i++) {
		screensaver_viz_style_pills[i] = settingsrow_pill(screensaver_viz_pills, viz_styles[i], (int)i,
														screensaver_viz_style_cb);
	}
	lv_obj_t *layer_pills = NULL;
	screensaver_layers_group = settingsrow_pills_group(screensaver_viz_card, "screensaver_viz_layers", &layer_pills);
	for (size_t i = 0; i < sizeof(viz_layers) / sizeof(viz_layers[0]); i++) {
		screensaver_layer_pills[i] = settingsrow_pill(layer_pills, viz_layers[i].label, viz_layers[i].layer,
												  screensaver_layer_cb);
	}
	screensaver_fullscreen_row = settingsrow_toggle(container, "screensaver_viz_fullscreen", &screensaver_fullscreen_switch,
												  screensaver_fullscreen_cb);
	if (screensaver_get_visualizer()) lv_obj_add_state(screensaver_visualizer_switch, LV_STATE_CHECKED);
	screensaver_refresh();

	// Upside down, for holding the player the other way up.
	settingsrow_toggle(container, "settings_rotate_screen", &rotate_switch, rotate_toggle_cb);
	if (config_get_int("screen", "rotate_180", 0)) {
		lv_obj_add_state(rotate_switch, LV_STATE_CHECKED);
	}

	lv_obj_add_event_cb(screensettings_screen, screensettings_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(screensettings_screen);
	theme_register_refresh(refresh_brightness_slider);
	// The pills carry hand-set colours, so a theme change has to repaint them.
	theme_register_refresh(screensaver_refresh);
	theme_register_refresh(volume_voltage_refresh);
}

// The developer options row is kept in a global because it appears and
// disappears: it is always in the list, and shown only while developer mode
// is enabled.
static lv_obj_t *devoptions_row;

void settings_refresh_devoptions(void) {
	if (!devoptions_row) {
		return;
	}
	bool unlocked = systempage_devoptions_unlocked();
	lv_obj_set_hidden(devoptions_row, !unlocked);
	if (!unlocked) {
		// Hiding the last row while the list is scrolled down can leave the
		// viewport past the new bottom when returning from System. Pull it
		// back inside the remaining rows.
		lv_obj_t *container = lv_obj_get_parent(devoptions_row);
		if (container && lv_obj_get_scroll_top(container) > 0) {
			lv_obj_update_layout(container);
			int32_t st = lv_obj_get_scroll_top(container);
			int32_t sb = lv_obj_get_scroll_bottom(container);
			if (sb < 0 && st > 0) {
				lv_obj_scroll_by(container, 0, LV_MIN(st, -sb), LV_ANIM_OFF);
			}
		}
	}
}

// ---------------------------------------------------------------------------
// More: the things that fit nowhere else
//
// The in-line remote keys and the remapping of the three side buttons: both
// touched rarely enough not to earn a row on the main settings page.
// ---------------------------------------------------------------------------

// Keyboard type, QWERTY or T9, as pills (the same shape used for the clock
// position). The setting applies to every keyboard in the player and takes
// effect immediately via keyboard_refresh_type().
static lv_obj_t *kbtype_buttons[2]; // 0 = QWERTY, 1 = T9

static void refresh_kbtype_buttons(void) {
	int active = config_get_int("other", "keyboard_t9", 0) != 0 ? 1 : 0;
	for (int i = 0; i < 2; i++) {
		if (!kbtype_buttons[i]) {
			continue;
		}
		bool on = i == active;
		// Shared pill treatment: dark glass idle / accent active under Liquid
		// Glass, solid elsewhere -- never a white blob.
		settingsrow_pill_active(kbtype_buttons[i], on);
	}
}

static void kbtype_pick_cb(lv_event_t *e) {
	int t9 = (int)(intptr_t)lv_event_get_user_data(e);
	config_set_int("other", "keyboard_t9", t9);
	config_save();
	keyboard_refresh_type();
	refresh_kbtype_buttons();
}

static lv_obj_t *make_kbtype_pill(lv_obj_t *parent, const char *text, int t9) {
	lv_obj_t *btn = lv_btn_create(parent);
	lv_obj_set_size(btn, LV_SIZE_CONTENT, bp_pick(36, 64));
	lv_obj_set_style_pad_hor(btn, bp_pick(12, 22), 0);
	lv_obj_set_style_radius(btn, LV_RADIUS_CIRCLE, 0); // the Adwaita pill
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_add_event_cb(btn, kbtype_pick_cb, LV_EVENT_CLICKED, (void *)(intptr_t)t9);

	lv_obj_t *label = lv_label_create(btn);
	lv_label_set_text(label, text);
	lv_obj_set_style_text_font(label, &font_ui_22, 0);
	lv_obj_center(label);
	return btn;
}

// Flat, square edge-to-edge keyboard tiles instead of rounded floating cards.
static lv_obj_t *kb_flat_switch;

static void kb_flat_toggled_cb(lv_event_t *e) {
	(void)e;
	int flat = lv_obj_has_state(kb_flat_switch, LV_STATE_CHECKED) ? 1 : 0;
	config_set_int("other", "keyboard_flat", flat);
	config_save();
	keyboard_refresh_style();
}

// Screenshots, on the keys shown under the switch.
static lv_obj_t *screenshot_switch;

static void screenshot_toggled_cb(lv_event_t *e) {
	(void)e;
	screenshot_set_enabled(lv_obj_has_state(screenshot_switch, LV_STATE_CHECKED));
}

static void build_other_page(gui_config_t *cfg) {
	othersettings_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(othersettings_screen, cfg, "more");

	settingsrow_toggle(container, "settings_in_line_remote", &headset_switch, headset_toggled_cb);
	if (headset_controls_enabled()) {
		lv_obj_add_state(headset_switch, LV_STATE_CHECKED);
	}

	settingsrow_add(container, "remap_buttons", NULL, switch_screen_cb, remap_screen);
	volumesteprow_build(container);
	settingsrow_add(container, "control_centre", NULL, switch_screen_cb, ccsettings_screen);

	// Which alphabets the keyboard can be laid out in, above the shape of the
	// keys: the letters matter more than whether they come ten to a row or
	// three to a key.
	settingsrow_add(container, "keyboard_layout", NULL, switch_screen_cb, kblayoutpage_screen);

	// Keyboard type: the two pills on a card, like the MSEB radius control.
	lv_obj_t *kb_card = lv_obj_create(container);
	lv_obj_set_width(kb_card, lv_pct(100));
	lv_obj_set_height(kb_card, LV_SIZE_CONTENT);
	lv_obj_add_style(kb_card, &theme_style_card, 0);
	lv_obj_set_style_radius(kb_card, bp_pick(bp_tile_radius(), 12), 0);
	lv_obj_set_style_border_width(kb_card, 0, 0);
	lv_obj_set_style_shadow_width(kb_card, 0, 0);
	lv_obj_set_style_pad_all(kb_card, bp_pick(8, 16), 0);
	lv_obj_set_style_pad_row(kb_card, bp_pick(6, 12), 0);
	lv_obj_set_scrollable(kb_card, false);
	lv_obj_set_flex_flow(kb_card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(kb_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *kb_title = lv_label_create(kb_card);
	lv_label_set_text(kb_title, tr("settings_keyboard_type"));
	lv_obj_add_style(kb_title, &theme_style_text, 0);
	lv_obj_set_style_text_font(kb_title, &font_ui_24, 0);

	lv_obj_t *kb_pills = lv_obj_create(kb_card);
	lv_obj_set_width(kb_pills, lv_pct(100));
	lv_obj_set_height(kb_pills, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(kb_pills, 0, 0);
	lv_obj_set_style_border_width(kb_pills, 0, 0);
	lv_obj_set_style_pad_all(kb_pills, 0, 0);
	lv_obj_set_style_pad_column(kb_pills, 8, 0);
	lv_obj_set_scrollable(kb_pills, false);
	lv_obj_set_flex_flow(kb_pills, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(kb_pills, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	kbtype_buttons[0] = make_kbtype_pill(kb_pills, "QWERTY", 0);
	kbtype_buttons[1] = make_kbtype_pill(kb_pills, "T9", 1);
	refresh_kbtype_buttons();
	theme_register_refresh(refresh_kbtype_buttons);

	settingsrow_toggle(container, "settings_keyboard_flat", &kb_flat_switch, kb_flat_toggled_cb);
	if (config_get_int("other", "keyboard_flat", 0) != 0) {
		lv_obj_add_state(kb_flat_switch, LV_STATE_CHECKED);
	}

	// Screenshots: the option carries the key combination as a fixed subtitle.
	// Without it the switch would enable something without saying how to use it.
	lv_obj_t *shot_card = settingsrow_toggle(container, "devoptions_enable_screenshots", &screenshot_switch, screenshot_toggled_cb);
	lv_obj_t *shot_name = lv_obj_get_child(shot_card, 0);
	lv_obj_t *shot_toggle = lv_obj_get_child(shot_card, 1);

	lv_obj_t *shot_hint = lv_label_create(shot_card);
	lv_label_set_text(shot_hint, tr("devoptions_screenshot_keys"));
	lv_obj_set_width(shot_hint, lv_pct(100));
	lv_obj_set_style_pad_right(shot_hint, lv_obj_get_style_pad_right(shot_name, LV_PART_MAIN), 0);
	lv_obj_add_style(shot_hint, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(shot_hint, &font_ui_18, 0);

	// Name on top, keys at the bottom, in a column the card grows around: the
	// keys take two lines in a long language or with large text, and a row of
	// fixed height would draw them over the name. The row's own height stays
	// the least it is, and the switch keeps to the middle of it.
	int32_t row_height = lv_obj_get_style_height(shot_card, LV_PART_MAIN);
	lv_obj_set_height(shot_card, LV_SIZE_CONTENT);
	lv_obj_set_style_min_height(shot_card, row_height, 0);
	lv_obj_set_flex_flow(shot_card, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(shot_card, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
	lv_obj_set_style_pad_row(shot_card, 2, 0);
	lv_obj_set_ignore_layout(shot_toggle, true);

	if (screenshot_enabled()) {
		lv_obj_add_state(screenshot_switch, LV_STATE_CHECKED);
	}

	switcher_attach_back_gesture(othersettings_screen);
}

void settings_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(settings_screen, cfg, "settings");
	// The root list stays edge-free under Liquid Glass; the submenus it opens
	// box their rows so every option tile on a page matches its neighbours.
	settingsrow_set_flat_page(settings_screen);

	build_screen_page(cfg);
	build_other_page(cfg);

	lv_obj_t *appearance_row = settingsrow_add(container, "appearance", NULL, switch_screen_cb, appearance_screen);
	settingsrow_add_icon(appearance_row, &icon_ebook_theme, THEME_SEMANTIC_PURPLE);
	settingsrow_add_caption(appearance_row, "settings_appearance_detail");
	lv_obj_t *screen_row = settingsrow_add(container, "settings_screen", NULL, switch_screen_cb, screensettings_screen);
	settingsrow_add_icon(screen_row, &icon_monitor, THEME_SEMANTIC_CYAN);
	settingsrow_add_caption(screen_row, "settings_screen_detail");
	lv_obj_t *clock_row = settingsrow_add(container, "date_and_time", NULL, clock_clicked_cb, NULL);
	settingsrow_add_icon(clock_row, &icon_sort_date_new, THEME_SEMANTIC_BLUE);
	settingsrow_add_caption(clock_row, "settings_date_time_detail");
	lv_obj_t *power_row = settingsrow_add(container, "power", NULL, switch_screen_cb, powersettings_screen);
	settingsrow_add_icon(power_row, &icon_power_off, THEME_SEMANTIC_RED);
	settingsrow_add_caption(power_row, "settings_power_detail");
	lv_obj_t *language_row = settingsrow_add(container, "language", NULL, switch_screen_cb, language_screen);
	settingsrow_add_icon(language_row, &icon_sort_az, THEME_SEMANTIC_AMBER);
	settingsrow_add_caption(language_row, "settings_language_detail");
	language_bind_menu_row(language_row);

	// The optional modules, switched in Plugins. Above More: what the player
	// carries is a bigger decision than how the rest of it is arranged. Each
	// section has its own glyph -- a plug for modules, a tile grid for More --
	// rather than the vertical ellipsis they used to share. Both are white
	// outlines, so every theme tints them with its own semantic colour.
	lv_obj_t *plugins_row = settingsrow_add(container, "plugins", NULL, switch_screen_cb, plugins_screen);
	settingsrow_add_icon(plugins_row, &icon_settings_plugins, THEME_SEMANTIC_PURPLE);
	settingsrow_add_caption(plugins_row, "settings_plugins_detail");
	lv_obj_t *more_row = settingsrow_add(container, "more", NULL, switch_screen_cb, othersettings_screen);
	settingsrow_add_icon(more_row, &icon_settings_more, THEME_SEMANTIC_GREEN);
	settingsrow_add_caption(more_row, "settings_more_detail");
	lv_obj_t *system_row = settingsrow_add(container, "system", NULL, switch_screen_cb, systempage_screen);
	settingsrow_add_icon(system_row, &icon_music_settings, THEME_SEMANTIC_MUTED);
	settingsrow_add_caption(system_row, "settings_system_detail");
	// Hidden while developer mode is off (toggled in System, or unlocked by
	// tapping the build number in System > About five times). Built
	// regardless, so toggling is a visibility change rather than a rebuild of
	// the page.
	devoptions_row = settingsrow_add(container, "developer_options", NULL, switch_screen_cb, devoptions_screen);
	settingsrow_add_icon(devoptions_row, &icon_terminal, THEME_SEMANTIC_AMBER);
	settings_refresh_devoptions();
}
