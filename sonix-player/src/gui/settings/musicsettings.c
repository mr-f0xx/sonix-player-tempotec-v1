#include "musicsettings.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/board_profile.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/fonts/fonts.h"
#include "src/gui/library/libraryscan.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/audio/eqsettings.h"
#include "src/gui/audio/msebsettings.h"
#include "src/gui/audio/peqpage.h"
#include "src/gui/nowplaying/coverflow.h"
#include "src/gui/settings/artistexceptions.h"
#include "src/gui/settings/lastfmsettings.h"
#include "src/gui/settings/tilelayout.h"
#include "src/gui/settings/listenbrainzsettings.h"
#include "src/gui/library/medialist.h"
#include "src/gui/library/music.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/system/audio/alsa-controls.h"
#include "src/gui/shell/topbar.h"
#include "src/system/device/sysinfo.h"
#include "src/system/playback/sleeptimer.h"
#include "src/system/addons/addons.h"
#include "src/system/audio/audio.h"
#include "src/system/bluetooth/bluetooth.h"
#include "src/system/audio/eq.h"
#include "src/system/audio/spatial.h"
#include "src/system/playback/device_state.h"
#include "src/system/decode/decode.h"
#include "src/system/audio/replaygain.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/library/library.h"
#include "src/system/library/playlists.h"
#include "src/system/library/metadata.h"

lv_obj_t *musicsettings_screen;

// ---------------------------------------------------------------------------
// Filters: the CS43198's four digital filters, the same set the stock player
// exposes (ALSA "Digital Filter" 0..3, decompile FUN_004803e0).
// ---------------------------------------------------------------------------

static lv_obj_t *dacfilter_screen;
static lv_obj_t *filter_checks[4];

static const char *const FILTER_NAMES[4] = {
	"musicsettings_fast_roll_off_low_latency",
	"musicsettings_fast_roll_off_phase_compensated",
	"musicsettings_slow_roll_off_low_latency",
	"musicsettings_slow_roll_off_phase_compensated",
};

static void refresh_filter_checks(void) {
	int active = (int)config_get_int("audio", "dac_filter", 0);
	for (int i = 0; i < 4; i++) {
		if (filter_checks[i]) {
			lv_label_set_text(filter_checks[i], i == active ? "\xE2\x9C\x93" : "");
			lv_obj_set_style_text_color(filter_checks[i], theme()->accent, 0);
		}
	}
}

static void filter_row_cb(lv_event_t *e) {
	int filter = (int)(intptr_t)lv_event_get_user_data(e);

	config_set_int("audio", "dac_filter", filter);
	config_save();
	set_dac_filter(filter);
	refresh_filter_checks();
}

static void build_filter_page(gui_config_t *cfg) {
	dacfilter_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(dacfilter_screen, cfg, "musicsettings_filters");

	for (int i = 0; i < 4; i++) {
		settingsrow_add(container, FILTER_NAMES[i], &filter_checks[i], filter_row_cb, (void *)(intptr_t)i);
		lv_obj_set_style_text_font(filter_checks[i], &font_ui_26, 0);
	}

	// An explanatory note: DAC filters mean nothing to most listeners.
	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr(alsa_board_is_cs43131() ? "musicsettings_filter_note_cs43131" : "musicsettings_filter_note"));

	refresh_filter_checks();
	switcher_attach_back_gesture(dacfilter_screen);
}

// ---------------------------------------------------------------------------
// DRE: the DAC's Dynamic Range Enhancement, the ALSA "DRE_EN" switch the
// stock player writes (decompile FUN_00482120), applied at boot and on the
// toggle.
// ---------------------------------------------------------------------------

static lv_obj_t *dre_switch;

// Gapless: local music only. A stream (radio, Qobuz while downloading) has no
// "next track" ready to hand, and the emulator has a PCM of its own. The
// switch tells the audio engine how to behave at track boundaries; anything
// that does not go through them is unaffected.
static lv_obj_t *gapless_switch;

// The A-B loop row in the now-playing menu. The loop itself has no global
// on/off -- it is armed by marking its two points -- so this switch only
// decides whether the menu row that reaches it is there at all: off hides it
// for a listener who never marks points.
static lv_obj_t *ab_loop_switch;

static void ab_loop_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(ab_loop_switch, LV_STATE_CHECKED);
	config_set_bool("player", "ab_loop", on);
	config_save();
}

bool musicsettings_gapless_enabled(void) { return audio_get_gapless(); }

void musicsettings_set_gapless_enabled(bool enabled) {
	config_set_int("audio", "gapless", enabled ? 1 : 0);
	config_save();
	audio_set_gapless(enabled);
	if (gapless_switch) {
		if (enabled) {
			lv_obj_add_state(gapless_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(gapless_switch, LV_STATE_CHECKED);
		}
	}
}

static void gapless_toggle_cb(lv_event_t *e) {
	(void)e;
	musicsettings_set_gapless_enabled(lv_obj_has_state(gapless_switch, LV_STATE_CHECKED));
}

static void dre_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(dre_switch, LV_STATE_CHECKED);
	config_set_int("audio", "dac_dre", on ? 1 : 0);
	config_save();
	set_dac_dre(on ? 1 : 0);
}

// NOS: the DAC's non-oversampling mode, ALSA "NOS_EN" like the stock player
// (decompile FUN_004820e0).
static lv_obj_t *nos_switch;

static void nos_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(nos_switch, LV_STATE_CHECKED);
	config_set_int("audio", "dac_nos", on ? 1 : 0);
	config_save();
	set_dac_nos(on ? 1 : 0);
}

// High gain: the 6 dB gain step, done as the stock player does it -- a shift
// of the whole volume scale on the DAC's attenuation register.
static lv_obj_t *gain_switch;
static lv_obj_t *album_chain_switch;

// The status bar may be showing the volume as a voltage (volumereadout.h), and
// that figure moves with the gain and with the DSD compensation while the
// index stays where it is. The bar would find out for itself within a quarter
// of a second; told here, it changes with the switch.
static void volume_reading_moved(void) { topbar_refresh_volume(get_volume_percent()); }

static void gain_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(gain_switch, LV_STATE_CHECKED);
	config_set_int("audio", "high_gain", on ? 1 : 0);
	config_save();
	set_high_gain(on ? 1 : 0);
	volume_reading_moved();
}

// ---------------------------------------------------------------------------
// MSEB: the stock player's MageSound tuning (see eq.c for the engine and the
// mapping); ten character sliders around flat.
// ---------------------------------------------------------------------------

static lv_obj_t *mseb_screen;
static lv_obj_t *mseb_enable_switch;
static lv_obj_t *mseb_sliders[MSEB_BANDS];
static lv_obj_t *mseb_values[MSEB_BANDS];

// Negative and positive ends, in the same order as mseb_band_name. The
// vocal and instrument treble controls affect sibilance/brightness.
static const char *const mseb_ends[MSEB_BANDS][2] = {
	{"mseb_cool_bright", "mseb_warm_dark"},
	{"mseb_light", "mseb_deep"},
	{"mseb_fast", "mseb_thumpy"},
	{"mseb_crisp", "mseb_thick"},
	{"mseb_recessed", "mseb_forward"},
	{"mseb_detoxed", "mseb_intoxicating"},
	{"mseb_soft", "mseb_crisp"},
	{"mseb_soft", "mseb_crisp"},
	{"mseb_soft", "mseb_crisp"},
	{"mseb_soft", "mseb_crisp"},
};

static lv_obj_t *mseb_reset_btn;
static lv_obj_t *eq_reset_btn;

// A reset that would reset nothing is not offered: the button greys out with
// the page's own switch.
static void reset_button_enabled(lv_obj_t *btn, bool enabled) {
	if (!btn) {
		return;
	}
	if (enabled) {
		lv_obj_remove_state(btn, LV_STATE_DISABLED);
		lv_obj_set_clickable(btn, true);
		lv_obj_set_style_opa(btn, LV_OPA_COVER, 0);
	} else {
		lv_obj_add_state(btn, LV_STATE_DISABLED);
		lv_obj_set_clickable(btn, false);
		lv_obj_set_style_opa(btn, LV_OPA_40, 0);
	}
}

static void mseb_apply_sliders_enabled(bool enabled) {
	for (int i = 0; i < MSEB_BANDS; i++) {
		if (!mseb_sliders[i]) {
			continue;
		}
		if (enabled) {
			lv_obj_remove_state(mseb_sliders[i], LV_STATE_DISABLED);
		} else {
			lv_obj_add_state(mseb_sliders[i], LV_STATE_DISABLED);
		}
	}
}

static void mseb_enable_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(mseb_enable_switch, LV_STATE_CHECKED);
	mseb_set_enabled(on);
	mseb_apply_sliders_enabled(on);
	reset_button_enabled(mseb_reset_btn, on);
}

static void mseb_slider_cb(lv_event_t *e) {
	int band = (int)(intptr_t)lv_event_get_user_data(e);
	if (band < 0 || band >= MSEB_BANDS || !mseb_sliders[band]) {
		return;
	}
	int value = (int)lv_slider_get_value(mseb_sliders[band]);
	mseb_set_value(band, value);
	lv_label_set_text_fmt(mseb_values[band], "%+d", value);
}

// LVGL counts short clicks even after a slider drag, and its click streak is
// shared across objects. Require two stationary taps on the same knob too.
static lv_point_t mseb_press_point;
static bool mseb_tap_moved;
static int mseb_last_tap_band = -1;
static bool mseb_double_tap_valid;

static void mseb_tap_cb(lv_event_t *e) {
	int band = (int)(intptr_t)lv_event_get_user_data(e);
	lv_event_code_t code = lv_event_get_code(e);
	lv_indev_t *indev = lv_indev_active();
	if (!indev || band < 0 || band >= MSEB_BANDS || !mseb_sliders[band] ||
		lv_obj_has_state(mseb_sliders[band], LV_STATE_DISABLED)) {
		return;
	}
	if (code == LV_EVENT_PRESSED) {
		lv_indev_get_point(indev, &mseb_press_point);
		mseb_tap_moved = false;
	} else if (code == LV_EVENT_PRESSING || code == LV_EVENT_RELEASED) {
		lv_point_t point;
		lv_indev_get_point(indev, &point);
		int dx = point.x - mseb_press_point.x, dy = point.y - mseb_press_point.y;
		if (dx * dx + dy * dy > 64) {
			mseb_tap_moved = true;
			mseb_last_tap_band = -1;
		}
	} else if (code == LV_EVENT_PRESS_LOST) {
		mseb_last_tap_band = -1;
	} else if (code == LV_EVENT_SHORT_CLICKED) {
		mseb_double_tap_valid = !mseb_tap_moved && mseb_last_tap_band == band;
		mseb_last_tap_band = mseb_tap_moved ? -1 : band;
	} else if (code == LV_EVENT_DOUBLE_CLICKED && mseb_double_tap_valid) {
		lv_slider_set_value(mseb_sliders[band], 0, LV_ANIM_OFF);
		mseb_set_value(band, 0);
		lv_label_set_text_fmt(mseb_values[band], "%+d", 0);
		mseb_save();
		mseb_last_tap_band = -1;
	}
}

static void mseb_released_cb(lv_event_t *e) {
	(void)e;
	mseb_save(); // one config write when the finger lifts, not per pixel
}

static void refresh_mseb_sliders(void) {
	for (int i = 0; i < MSEB_BANDS; i++) {
		theme_apply_slider_knob(mseb_sliders[i]);
		if (mseb_sliders[i]) {
			lv_obj_set_style_bg_color(mseb_sliders[i], theme()->accent, LV_PART_INDICATOR);
			lv_obj_set_style_bg_color(mseb_sliders[i], theme()->text_secondary, LV_PART_MAIN);
		}
	}
}

// ---------------------------------------------------------------------------
// Fade: the volume ramp at each end of a track (see audio.c).
// ---------------------------------------------------------------------------

static lv_obj_t *fade_screen;
static lv_obj_t *fade_switch;
static lv_obj_t *fade_card, *fade_value, *fade_slider;
static lv_obj_t *fade_mode_card, *fade_mode_pills;
static lv_obj_t *fade_mode_crossfade_pill, *fade_mode_sequential_pill;
static lv_obj_t *fade_seq_note, *fade_xfade_note;

// One second per step, one to ten.
#define FADE_MIN_SECONDS 1
#define FADE_MAX_SECONDS 10
#define FADE_STEPS (FADE_MAX_SECONDS - FADE_MIN_SECONDS + 1)

bool musicsettings_crossfade_mode(void) {
	return (int)config_get_int("audio", "fade_mode", (int)AUDIO_FADE_CROSSFADE) == (int)AUDIO_FADE_CROSSFADE;
}

static int fade_seconds_setting(void) {
	int v = (int)config_get_int("audio", "fade_seconds", 3);
	if (v < FADE_MIN_SECONDS) {
		v = FADE_MIN_SECONDS;
	}
	if (v > FADE_MAX_SECONDS) {
		v = FADE_MAX_SECONDS;
	}
	return v;
}

static void fade_apply_setting(void) {
	bool xfade = musicsettings_crossfade_mode();
	audio_set_fade_mode(xfade ? AUDIO_FADE_CROSSFADE : AUDIO_FADE_OUT_IN);
	audio_set_fade(config_get_bool("audio", "fade", false), fade_seconds_setting());
	device_state_sync_crossfade();
}

static void fade_refresh_labels(void) {
	if (!fade_switch) {
		return;
	}
	lv_label_set_text_fmt(fade_value, "%d s", fade_seconds_setting());
	bool on = config_get_bool("audio", "fade", false);
	bool xfade = musicsettings_crossfade_mode();
	if (on) {
		lv_obj_add_state(fade_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(fade_switch, LV_STATE_CHECKED);
	}
	settingsrow_toggle_slider_expanded(fade_card, on);
	if (fade_mode_card) {
		lv_obj_set_hidden(fade_mode_card, !on);
	}
	if (fade_mode_crossfade_pill) {
		settingsrow_pill_active(fade_mode_crossfade_pill, xfade);
	}
	if (fade_mode_sequential_pill) {
		settingsrow_pill_active(fade_mode_sequential_pill, !xfade);
	}
	if (fade_xfade_note) {
		lv_obj_set_hidden(fade_xfade_note, !xfade);
	}
	if (fade_seq_note) {
		lv_obj_set_hidden(fade_seq_note, xfade);
	}
}

void musicsettings_set_crossfade_mode(bool crossfade) {
	config_set_int("audio", "fade_mode", crossfade ? (int)AUDIO_FADE_CROSSFADE : (int)AUDIO_FADE_OUT_IN);
	config_save();
	fade_apply_setting();
	fade_refresh_labels();
}

static void refresh_active_chevrons(void);

static void fade_toggle_cb(lv_event_t *e) {
	(void)e;
	config_set_bool("audio", "fade", lv_obj_has_state(fade_switch, LV_STATE_CHECKED));
	config_save();
	fade_apply_setting();
	fade_refresh_labels();
	refresh_active_chevrons();
}

static void fade_mode_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	int mode = (int)(intptr_t)lv_event_get_user_data(e);
	musicsettings_set_crossfade_mode(mode == (int)AUDIO_FADE_CROSSFADE);
}

static void fade_slider_cb(lv_event_t *e) {
	(void)e;
	int seconds = FADE_MIN_SECONDS + (int)lv_slider_get_value(fade_slider);
	config_set_int("audio", "fade_seconds", seconds);
	config_save();
	fade_apply_setting();
	lv_label_set_text_fmt(fade_value, "%d s", seconds);
}

static void build_fade_page(gui_config_t *cfg) {
	fade_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(fade_screen, cfg, "musicsettings_fade_crossfade");
	settingsrow_title_corner_slots(settingsrow_page_title(fade_screen), cfg, 0);

	fade_card = settingsrow_toggle_slider(container, "fade", FADE_STEPS, &fade_switch, &fade_value,
										  &fade_slider, fade_toggle_cb, fade_slider_cb);
	lv_slider_set_value(fade_slider, fade_seconds_setting() - FADE_MIN_SECONDS, LV_ANIM_OFF);

	fade_mode_card = settingsrow_pills(container, "fade_mode", &fade_mode_pills);
	fade_mode_crossfade_pill = settingsrow_pill(fade_mode_pills, "crossfade", AUDIO_FADE_CROSSFADE, fade_mode_pick_cb);
	fade_mode_sequential_pill = settingsrow_pill(fade_mode_pills, "fade_sequential", AUDIO_FADE_OUT_IN, fade_mode_pick_cb);

	fade_xfade_note = lv_label_create(container);
	lv_label_set_long_mode(fade_xfade_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(fade_xfade_note, lv_pct(100));
	lv_obj_add_style(fade_xfade_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(fade_xfade_note, &font_ui_22, 0);
	lv_label_set_text(fade_xfade_note, tr("musicsettings_crossfade_note"));

	fade_seq_note = lv_label_create(container);
	lv_label_set_long_mode(fade_seq_note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(fade_seq_note, lv_pct(100));
	lv_obj_add_style(fade_seq_note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(fade_seq_note, &font_ui_22, 0);
	lv_label_set_text(fade_seq_note, tr("musicsettings_fade_note"));

	fade_refresh_labels();
	switcher_attach_back_gesture(fade_screen);
}

// ---------------------------------------------------------------------------
// Soundfield: the stock player's Sound Field module (labelled "Campo sonoro"
// in its Italian strings), a stereo width control. The engine lives in eq.c;
// this is its page.
// ---------------------------------------------------------------------------

static lv_obj_t *soundfield_screen;
static lv_obj_t *soundfield_switch;
static lv_obj_t *soundfield_card, *soundfield_value, *soundfield_slider;

// Spatial Audio: its own page, a switch and amount like Soundfield, plus the
// preset pills that choose the reflection pattern.
static lv_obj_t *spatial_screen;
static lv_obj_t *spatial_switch;
static lv_obj_t *spatial_card, *spatial_value, *spatial_slider;
static lv_obj_t *spatial_preset_pill[SPATIAL_PRESET_COUNT];

// 0.00 to 2.00 in steps of 0.05: exactly the range the original's own plugin
// declares for its "width" parameter.
#define SOUNDFIELD_STEPS ((SOUNDFIELD_WIDTH_MAX - SOUNDFIELD_WIDTH_MIN) / SOUNDFIELD_WIDTH_STEP + 1)

static void soundfield_set_value_label(int hundredths) {
	// Printed by hand rather than with %.2f: the whole module is integer
	// arithmetic and there is no reason to drag a float formatter in for two
	// decimal places.
	lv_label_set_text_fmt(soundfield_value, "%d.%02d", hundredths / 100, hundredths % 100);
}

static void soundfield_refresh(void) {
	bool on = soundfield_get_enabled();
	soundfield_set_value_label(soundfield_get_width());
	if (on) {
		lv_obj_add_state(soundfield_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(soundfield_switch, LV_STATE_CHECKED);
	}
	settingsrow_toggle_slider_expanded(soundfield_card, on);
}

static void soundfield_toggle_cb(lv_event_t *e) {
	(void)e;
	soundfield_set_enabled(lv_obj_has_state(soundfield_switch, LV_STATE_CHECKED));
	soundfield_refresh();
}

static void soundfield_slider_cb(lv_event_t *e) {
	(void)e;
	int hundredths = SOUNDFIELD_WIDTH_MIN + (int)lv_slider_get_value(soundfield_slider) * SOUNDFIELD_WIDTH_STEP;
	soundfield_set_width(hundredths);
	soundfield_set_value_label(soundfield_get_width());
}

static void soundfield_loaded_cb(lv_event_t *e) {
	(void)e;
	soundfield_refresh();
}

static void build_soundfield_page(gui_config_t *cfg) {
	soundfield_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(soundfield_screen, cfg, "musicsettings_soundfield");

	soundfield_card = settingsrow_toggle_slider(container, "musicsettings_soundfield", SOUNDFIELD_STEPS, &soundfield_switch,
											   &soundfield_value, &soundfield_slider, soundfield_toggle_cb,
											   soundfield_slider_cb);
	lv_slider_set_value(soundfield_slider,
						(soundfield_get_width() - SOUNDFIELD_WIDTH_MIN) / SOUNDFIELD_WIDTH_STEP, LV_ANIM_OFF);

	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr("musicsettings_soundstage_note"));

	soundfield_refresh();
	// The control centre has a button for it: read again whenever the page comes up.
	lv_obj_add_event_cb(soundfield_screen, soundfield_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(soundfield_screen);
}

// ---------------------------------------------------------------------------
// Spatial Audio -- the engine is in spatial.c, this is its page.
//

#define SPATIAL_STEPS ((SPATIAL_AMOUNT_MAX - SPATIAL_AMOUNT_MIN) / SPATIAL_AMOUNT_STEP + 1)

static void spatial_refresh(void) {
	bool on = spatial_get_enabled();
	lv_label_set_text_fmt(spatial_value, "%d%%", spatial_get_amount());
	if (on) {
		lv_obj_add_state(spatial_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(spatial_switch, LV_STATE_CHECKED);
	}
	settingsrow_toggle_slider_expanded(spatial_card, on);
	for (int i = 0; i < SPATIAL_PRESET_COUNT; i++) {
		settingsrow_pill_active(spatial_preset_pill[i], i == spatial_get_preset());
	}
}

static void spatial_toggle_cb(lv_event_t *e) {
	(void)e;
	spatial_set_enabled(lv_obj_has_state(spatial_switch, LV_STATE_CHECKED));
	spatial_refresh();
}

static void spatial_slider_cb(lv_event_t *e) {
	(void)e;
	int amount = SPATIAL_AMOUNT_MIN + (int)lv_slider_get_value(spatial_slider) * SPATIAL_AMOUNT_STEP;
	spatial_set_amount(amount);
	lv_label_set_text_fmt(spatial_value, "%d%%", spatial_get_amount());
}

static void spatial_preset_cb(lv_event_t *e) {
	int value = (int)(intptr_t)lv_event_get_user_data(e);
	spatial_set_preset(value);
	spatial_refresh();
}

static void spatial_loaded_cb(lv_event_t *e) {
	(void)e;
	spatial_refresh();
}

static void build_spatial_page(gui_config_t *cfg) {
	static const char *const labels[SPATIAL_PRESET_COUNT] = {
		"spatial_preset_natural", "spatial_preset_wide", "spatial_preset_live",
		"spatial_preset_headphones",
	};

	spatial_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(spatial_screen, cfg, "musicsettings_spatial");

	spatial_card = settingsrow_toggle_slider(container, "musicsettings_spatial", SPATIAL_STEPS,
											 &spatial_switch, &spatial_value, &spatial_slider,
											 spatial_toggle_cb, spatial_slider_cb);
	lv_slider_set_value(spatial_slider,
						(spatial_get_amount() - SPATIAL_AMOUNT_MIN) / SPATIAL_AMOUNT_STEP, LV_ANIM_OFF);

	lv_obj_t *preset_parent;
	lv_obj_t *pills = settingsrow_pills(container, "musicsettings_spatial_preset", &preset_parent);
	(void)pills;
	for (int i = 0; i < SPATIAL_PRESET_COUNT; i++) {
		spatial_preset_pill[i] =
			settingsrow_pill_text(preset_parent, tr(labels[i]), i, spatial_preset_cb);
	}

	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr("musicsettings_spatial_note"));

	spatial_refresh();
	lv_obj_add_event_cb(spatial_screen, spatial_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(spatial_screen);
}

// ---------------------------------------------------------------------------
// Crossfeed -- the engine is in eq.c, this is its page.
//
// Three numbers and a switch. The switch and the amount share the expanding
// card (like soundfield), the other two sit in two cards below: turning
// crossfeed on without touching anything else already gives a sensible tuning,
// and the detail is further down for whoever wants it.
// ---------------------------------------------------------------------------

static lv_obj_t *corner_button(lv_obj_t *screen, gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph,
							   lv_event_cb_t cb, void *user);

static lv_obj_t *crossfeed_screen;
static lv_obj_t *crossfeed_switch;
static lv_obj_t *crossfeed_card, *crossfeed_value, *crossfeed_slider;
static lv_obj_t *crossfeed_cut_value, *crossfeed_cut_slider;
static lv_obj_t *crossfeed_delay_value, *crossfeed_delay_slider;
static lv_obj_t *crossfeed_detail_card, *crossfeed_delay_card;

#define CROSSFEED_LEVEL_STEPS ((CROSSFEED_LEVEL_MAX - CROSSFEED_LEVEL_MIN) / CROSSFEED_LEVEL_STEP + 1)
#define CROSSFEED_CUTOFF_STEPS ((CROSSFEED_CUTOFF_MAX - CROSSFEED_CUTOFF_MIN) / CROSSFEED_CUTOFF_STEP + 1)
#define CROSSFEED_DELAY_STEPS ((CROSSFEED_DELAY_MAX - CROSSFEED_DELAY_MIN) / CROSSFEED_DELAY_STEP + 1)

static void crossfeed_refresh(void) {
	bool on = crossfeed_get_enabled();
	lv_label_set_text_fmt(crossfeed_value, "%d%%", crossfeed_get_level());
	lv_label_set_text_fmt(crossfeed_cut_value, "%d Hz", crossfeed_get_cutoff());
	lv_label_set_text_fmt(crossfeed_delay_value, "%d \xC2\xB5s", crossfeed_get_delay());
	if (on) {
		lv_obj_add_state(crossfeed_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(crossfeed_switch, LV_STATE_CHECKED);
	}
	settingsrow_toggle_slider_expanded(crossfeed_card, on);

	// The two detail cards disappear while crossfeed is off: they are numbers
	// that affect nothing, and leaving them there to be dragged is worse than
	// hiding them.
	if (on) {
		lv_obj_set_hidden(crossfeed_detail_card, false);
		lv_obj_set_hidden(crossfeed_delay_card, false);
	} else {
		lv_obj_set_hidden(crossfeed_detail_card, true);
		lv_obj_set_hidden(crossfeed_delay_card, true);
	}
}

static void crossfeed_toggle_cb(lv_event_t *e) {
	(void)e;
	crossfeed_set_enabled(lv_obj_has_state(crossfeed_switch, LV_STATE_CHECKED));
	crossfeed_refresh();
}

static void crossfeed_level_cb(lv_event_t *e) {
	(void)e;
	crossfeed_set_level(CROSSFEED_LEVEL_MIN + (int)lv_slider_get_value(crossfeed_slider) * CROSSFEED_LEVEL_STEP);
	lv_label_set_text_fmt(crossfeed_value, "%d%%", crossfeed_get_level());
}

static void crossfeed_cutoff_cb(lv_event_t *e) {
	(void)e;
	crossfeed_set_cutoff(CROSSFEED_CUTOFF_MIN + (int)lv_slider_get_value(crossfeed_cut_slider) * CROSSFEED_CUTOFF_STEP);
	lv_label_set_text_fmt(crossfeed_cut_value, "%d Hz", crossfeed_get_cutoff());
}

static void crossfeed_delay_cb(lv_event_t *e) {
	(void)e;
	crossfeed_set_delay(CROSSFEED_DELAY_MIN + (int)lv_slider_get_value(crossfeed_delay_slider) * CROSSFEED_DELAY_STEP);
	lv_label_set_text_fmt(crossfeed_delay_value, "%d \xC2\xB5s", crossfeed_get_delay());
}

static void crossfeed_reset_cb(lv_event_t *e) {
	(void)e;
	crossfeed_set_level(CROSSFEED_LEVEL_DEFAULT);
	crossfeed_set_cutoff(CROSSFEED_CUTOFF_DEFAULT);
	crossfeed_set_delay(CROSSFEED_DELAY_DEFAULT);
	lv_slider_set_value(crossfeed_slider, (CROSSFEED_LEVEL_DEFAULT - CROSSFEED_LEVEL_MIN) / CROSSFEED_LEVEL_STEP,
						LV_ANIM_ON);
	lv_slider_set_value(crossfeed_cut_slider, (CROSSFEED_CUTOFF_DEFAULT - CROSSFEED_CUTOFF_MIN) / CROSSFEED_CUTOFF_STEP,
						LV_ANIM_ON);
	lv_slider_set_value(crossfeed_delay_slider, (CROSSFEED_DELAY_DEFAULT - CROSSFEED_DELAY_MIN) / CROSSFEED_DELAY_STEP,
						LV_ANIM_ON);
	crossfeed_refresh();
}

static void crossfeed_loaded_cb(lv_event_t *e) {
	(void)e;
	crossfeed_refresh();
}

static void build_crossfeed_page(gui_config_t *cfg) {
	crossfeed_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(crossfeed_screen, cfg, "musicsettings_crossfeed");

	settingsrow_title_corner_slots(settingsrow_page_title(crossfeed_screen), cfg, 1);
	corner_button(crossfeed_screen, cfg, 0, &icon_reset, crossfeed_reset_cb, NULL);

	crossfeed_card =
		settingsrow_toggle_slider(container, "musicsettings_amount", CROSSFEED_LEVEL_STEPS, &crossfeed_switch,
								  &crossfeed_value, &crossfeed_slider, crossfeed_toggle_cb, crossfeed_level_cb);
	lv_slider_set_value(crossfeed_slider, (crossfeed_get_level() - CROSSFEED_LEVEL_MIN) / CROSSFEED_LEVEL_STEP,
						LV_ANIM_OFF);

	crossfeed_detail_card = settingsrow_slider(container, "musicsettings_cutoff_frequency", CROSSFEED_CUTOFF_STEPS,
											   &crossfeed_cut_value, &crossfeed_cut_slider, crossfeed_cutoff_cb);
	lv_slider_set_value(crossfeed_cut_slider, (crossfeed_get_cutoff() - CROSSFEED_CUTOFF_MIN) / CROSSFEED_CUTOFF_STEP,
						LV_ANIM_OFF);

	crossfeed_delay_card = settingsrow_slider(container, "musicsettings_delay", CROSSFEED_DELAY_STEPS, &crossfeed_delay_value,
											  &crossfeed_delay_slider, crossfeed_delay_cb);
	lv_slider_set_value(crossfeed_delay_slider, (crossfeed_get_delay() - CROSSFEED_DELAY_MIN) / CROSSFEED_DELAY_STEP,
						LV_ANIM_OFF);

	crossfeed_refresh();
	lv_obj_add_event_cb(crossfeed_screen, crossfeed_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(crossfeed_screen);
}

// ---------------------------------------------------------------------------
// Channel balance
//
// The stock player's own module and its own numbers -- its parameter panel is
// declared in the binary as a slider from -20 to +20 dB in half-decibel steps
// with an Enable checkbox beside it, which is exactly this page. See eq.h for
// why it only ever attenuates.
// ---------------------------------------------------------------------------

static lv_obj_t *balance_screen;
static lv_obj_t *balance_switch;
static lv_obj_t *balance_card, *balance_value, *balance_slider;

#define BALANCE_STEPS ((BALANCE_MAX - BALANCE_MIN) / BALANCE_STEP + 1)

static void balance_set_value_label(int tenths) {
	// Printed by hand for the same reason the soundfield's is: the module is
	// integers all the way down and there is no float formatter to drag in.
	int magnitude = tenths < 0 ? -tenths : tenths;
	const char *side = tenths == 0 ? tr("centre") : (tenths < 0 ? tr("left") : tr("right"));
	if (tenths == 0) {
		lv_label_set_text(balance_value, side);
	} else {
		lv_label_set_text_fmt(balance_value, "%s %d.%d dB", side, magnitude / 10, magnitude % 10);
	}
}

static void balance_refresh(void) {
	bool on = balance_get_enabled();
	balance_set_value_label(balance_get_value());
	if (on) {
		lv_obj_add_state(balance_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(balance_switch, LV_STATE_CHECKED);
	}
	settingsrow_toggle_slider_expanded(balance_card, on);
}

static void balance_toggle_cb(lv_event_t *e) {
	(void)e;
	balance_set_enabled(lv_obj_has_state(balance_switch, LV_STATE_CHECKED));
	balance_refresh();
}

static void balance_slider_cb(lv_event_t *e) {
	(void)e;
	int tenths = BALANCE_MIN + (int)lv_slider_get_value(balance_slider) * BALANCE_STEP;
	balance_set_value(tenths);
	balance_set_value_label(balance_get_value());
}

static void build_balance_page(gui_config_t *cfg) {
	balance_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(balance_screen, cfg, "musicsettings_channel_balance");

	balance_card = settingsrow_toggle_slider(container, "musicsettings_balance", BALANCE_STEPS, &balance_switch,
											 &balance_value, &balance_slider, balance_toggle_cb, balance_slider_cb);
	lv_slider_set_value(balance_slider, (balance_get_value() - BALANCE_MIN) / BALANCE_STEP, LV_ANIM_OFF);

	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr("musicsettings_balance_note"));

	balance_refresh();
	switcher_attach_back_gesture(balance_screen);
}

// ---------------------------------------------------------------------------
// Volume limit
//
// A switch, and while it is on one ceiling per output: the level cannot be
// raised past it from anywhere (see alsa-controls.h). One each because the two
// sockets and USB-C are three different things to listen through, and keep
// three levels for the same reason. The R1 has no 4.4 mm socket, and so no
// slider for it.
// ---------------------------------------------------------------------------

static void refresh_active_chevrons(void);

static lv_obj_t *vlimit_screen;
static lv_obj_t *vlimit_switch;
#define VLIMIT_OUTPUT_COUNT 3
static lv_obj_t *vlimit_cards[VLIMIT_OUTPUT_COUNT], *vlimit_values[VLIMIT_OUTPUT_COUNT],
	*vlimit_sliders[VLIMIT_OUTPUT_COUNT];
static const volume_output_t VLIMIT_OUTPUTS[VLIMIT_OUTPUT_COUNT] = {VOLUME_OUTPUT_PHONES, VOLUME_OUTPUT_BALANCED,
																	 VOLUME_OUTPUT_USB};

#define VLIMIT_STEPS (100 - VOLUME_LIMIT_MIN + 1)

static bool vlimit_has_balanced(void) { return !sysinfo_model()->cs43131; }

static void vlimit_refresh(void) {
	bool on = volume_limit_enabled();
	if (on) {
		lv_obj_add_state(vlimit_switch, LV_STATE_CHECKED);
	} else {
		lv_obj_remove_state(vlimit_switch, LV_STATE_CHECKED);
	}
	for (int i = 0; i < VLIMIT_OUTPUT_COUNT; i++) {
		int limit = volume_limit(VLIMIT_OUTPUTS[i]);
		lv_label_set_text_fmt(vlimit_values[i], "%d", limit);
		lv_slider_set_value(vlimit_sliders[i], limit - VOLUME_LIMIT_MIN, LV_ANIM_OFF);
		bool absent = VLIMIT_OUTPUTS[i] == VOLUME_OUTPUT_BALANCED && !vlimit_has_balanced();
		lv_obj_set_hidden(vlimit_cards[i], !on || absent);
	}
}

// The level may just have come down under a new ceiling, and the number in
// the status bar is the one place on screen that says what it is.
static void vlimit_level_moved(void) { topbar_refresh_volume(get_volume_percent()); }

static void vlimit_toggle_cb(lv_event_t *e) {
	(void)e;
	volume_limit_set_enabled(lv_obj_has_state(vlimit_switch, LV_STATE_CHECKED));
	vlimit_refresh();
	vlimit_level_moved();
	refresh_active_chevrons();
}

static void vlimit_slider_cb(lv_event_t *e) {
	int i = (int)(intptr_t)lv_event_get_user_data(e);
	int limit = VOLUME_LIMIT_MIN + (int)lv_slider_get_value(vlimit_sliders[i]);
	volume_limit_set(VLIMIT_OUTPUTS[i], limit);
	lv_label_set_text_fmt(vlimit_values[i], "%d", volume_limit(VLIMIT_OUTPUTS[i]));
	vlimit_level_moved();
}

static void vlimit_released_cb(lv_event_t *e) {
	(void)e;
	config_save();
}

static void vlimit_loaded_cb(lv_event_t *e) {
	(void)e;
	vlimit_refresh();
}

static void build_volume_limit_page(gui_config_t *cfg) {
	vlimit_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(vlimit_screen, cfg, "musicsettings_volume_limit");

	settingsrow_toggle(container, "on", &vlimit_switch, vlimit_toggle_cb);

	static const char *const NAMES[VLIMIT_OUTPUT_COUNT] = {"musicsettings_volume_limit_phones",
														   "musicsettings_volume_limit_balanced",
														   "musicsettings_volume_limit_usb"};
	for (int i = 0; i < VLIMIT_OUTPUT_COUNT; i++) {
		vlimit_cards[i] = settingsrow_slider(container, NAMES[i], VLIMIT_STEPS, &vlimit_values[i], &vlimit_sliders[i],
											 NULL);
		lv_obj_add_event_cb(vlimit_sliders[i], vlimit_slider_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
		lv_obj_add_event_cb(vlimit_sliders[i], vlimit_released_cb, LV_EVENT_RELEASED, NULL);
	}

	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr("musicsettings_volume_limit_note"));

	vlimit_refresh();
	lv_obj_add_event_cb(vlimit_screen, vlimit_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(vlimit_screen);
}

// ---------------------------------------------------------------------------
// ReplayGain and Sound Check (mutually exclusive)
// ---------------------------------------------------------------------------

static lv_obj_t *rg_switch;
static lv_obj_t *rg_card, *rg_pills;
static lv_obj_t *rg_track_pill, *rg_album_pill, *rg_track_when_shuffled_pill;

static lv_obj_t *sc_switch;
static lv_obj_t *sc_card, *sc_pills;
static lv_obj_t *sc_adaptive_pill, *sc_consistent_pill;

static void rg_refresh(void) {
	if (!rg_switch) {
		return;
	}
	replaygain_mode_t mode = replaygain_mode();
	bool on = mode != REPLAYGAIN_OFF;

	if (on) {
		lv_obj_add_state(rg_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(rg_pills, false);
	} else {
		lv_obj_remove_state(rg_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(rg_pills, true);
	}
	settingsrow_pill_active(rg_track_pill, mode == REPLAYGAIN_TRACK);
	settingsrow_pill_active(rg_album_pill, mode == REPLAYGAIN_ALBUM);
	settingsrow_pill_active(rg_track_when_shuffled_pill, mode == REPLAYGAIN_TRACK_WHEN_SHUFFLED);
}

static void sc_refresh(void) {
	if (!sc_switch) {
		return;
	}
	soundcheck_mode_t mode = soundcheck_mode();
	bool on = mode != SOUNDCHECK_OFF;

	if (on) {
		lv_obj_add_state(sc_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(sc_pills, false);
	} else {
		lv_obj_remove_state(sc_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(sc_pills, true);
	}
	settingsrow_pill_active(sc_adaptive_pill, mode == SOUNDCHECK_ADAPTIVE);
	settingsrow_pill_active(sc_consistent_pill, mode == SOUNDCHECK_CONSISTENT);
}

static void normalization_refresh_ui(void) {
	rg_refresh();
	sc_refresh();
}

// Whatever the setting becomes, the track already loaded has to be re-measured
// against it -- otherwise switching this on does nothing until the next song.
static void normalization_apply_to_loaded_track(void) { device_state_refresh_normalization(); }

static void rg_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(rg_switch, LV_STATE_CHECKED);
	long last = config_get_int("audio", "replaygain_last", REPLAYGAIN_TRACK);
	if (last < REPLAYGAIN_TRACK || last > REPLAYGAIN_TRACK_WHEN_SHUFFLED) {
		last = REPLAYGAIN_TRACK;
	}
	replaygain_set_mode(on ? (replaygain_mode_t)last : REPLAYGAIN_OFF);
	normalization_apply_to_loaded_track();
	normalization_refresh_ui();
}

static void rg_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	replaygain_mode_t mode = (replaygain_mode_t)(intptr_t)lv_event_get_user_data(e);
	replaygain_set_mode(mode);
	config_set_int("audio", "replaygain_last", (long)mode);
	config_save();
	normalization_apply_to_loaded_track();
	normalization_refresh_ui();
}

static void sc_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(sc_switch, LV_STATE_CHECKED);
	long last = config_get_int("audio", "soundcheck_last", SOUNDCHECK_ADAPTIVE);
	if (last != SOUNDCHECK_ADAPTIVE && last != SOUNDCHECK_CONSISTENT) {
		last = SOUNDCHECK_ADAPTIVE;
	}
	soundcheck_set_mode(on ? (soundcheck_mode_t)last : SOUNDCHECK_OFF);
	normalization_apply_to_loaded_track();
	normalization_refresh_ui();
}

static void sc_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	soundcheck_mode_t mode = (soundcheck_mode_t)(intptr_t)lv_event_get_user_data(e);
	soundcheck_set_mode(mode);
	config_set_int("audio", "soundcheck_last", (long)mode);
	config_save();
	normalization_apply_to_loaded_track();
	normalization_refresh_ui();
}

// ---------------------------------------------------------------------------
// DSD gain compensation
//
// What the number means is in alsa-controls.h. Here it is one switch and the
// six compensations: off is 0 dB, so there is no 0 dB pill -- it would be a
// second way to say what the switch already says, and a state where the switch
// reads on and nothing is being compensated.
// ---------------------------------------------------------------------------

// The pills are +1 dB upwards; pill i carries index i + 1.
static lv_obj_t *dsd_gain_switch;
static lv_obj_t *dsd_gain_pills;
static lv_obj_t *dsd_gain_pill[DSD_GAIN_MAX_DB];

static void dsd_gain_refresh(void) {
	if (!dsd_gain_switch) {
		return;
	}
	int index = alsa_dsd_gain_index();
	bool on = index > 0;

	if (on) {
		lv_obj_add_state(dsd_gain_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(dsd_gain_pills, false);
	} else {
		lv_obj_remove_state(dsd_gain_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(dsd_gain_pills, true);
	}
	for (int i = 0; i < DSD_GAIN_MAX_DB; i++) {
		settingsrow_pill_active(dsd_gain_pill[i], i + 1 == index);
	}
}

static void dsd_gain_store(int index) {
	alsa_set_dsd_gain_index(index);
	config_set_int("audio", "dsd_gain", index);
	if (index > 0) {
		config_set_int("audio", "dsd_gain_last", index);
	}
	config_save();
	dsd_gain_refresh();
	volume_reading_moved();
}

static void dsd_gain_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(dsd_gain_switch, LV_STATE_CHECKED);
	// Switching it on goes back to the last compensation chosen. The first time,
	// that is the whole 6 dB: this exists because DSD comes out quieter than the
	// stock player, and the largest step is the one that answers it.
	dsd_gain_store(on ? (int)config_get_int("audio", "dsd_gain_last", DSD_GAIN_MAX_DB) : 0);
}

static void dsd_gain_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	dsd_gain_store((int)(intptr_t)lv_event_get_user_data(e));
}

// The round corner buttons on the MSEB and equalizer pages, the same shape the
// music page uses for its gear and its search.
static lv_obj_t *corner_button(lv_obj_t *screen, gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph,
							   lv_event_cb_t cb, void *user) {
	lv_obj_t *button = lv_btn_create(screen);
	settingsrow_place_corner_button(button, cfg, slot);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);
	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, user);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	settingsrow_scale_corner_icon(icon, cfg);
	lv_obj_center(icon);

	return button;
}

// --- the two "back to flat" buttons ---------------------------------------

static void refresh_mseb_sliders_values(void);

static void mseb_reset_action(void *user) {
	(void)user;
	mseb_reset();
	refresh_mseb_sliders_values();
}

static void mseb_reset_cb(lv_event_t *e) {
	(void)e;
	confirm_show("musicsettings_reset_mseb", "musicsettings_mseb_reset_confirm_note", "reset", mseb_reset_action, NULL);
}

static void refresh_eq_sliders_values(void);

static void eq_reset_action(void *user) {
	(void)user;
	eq_reset();
	refresh_eq_sliders_values();
}

static void eq_reset_cb(lv_event_t *e) {
	(void)e;
	confirm_show("musicsettings_reset_the_equaliser", "musicsettings_eq_reset_confirm_note", "reset", eq_reset_action, NULL);
}

static void mseb_open_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(msebsettings_screen());
}

static void eq_open_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(eqsettings_screen());
}

// Puts every MSEB slider where the engine's values are -- after a reset, a
// preset, or a change of range (whose ends have just moved).
static void refresh_mseb_sliders_values(void) {
	int range = mseb_get_range();
	for (int i = 0; i < MSEB_BANDS; i++) {
		if (!mseb_sliders[i]) {
			continue;
		}
		lv_slider_set_range(mseb_sliders[i], -range, range);
		lv_slider_set_value(mseb_sliders[i], mseb_get_value(i), LV_ANIM_OFF);
		lv_label_set_text_fmt(mseb_values[i], "%+d", mseb_get_value(i));
	}
}

static void build_mseb_page(gui_config_t *cfg) {
	mseb_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(mseb_screen, cfg, "mseb");

	settingsrow_toggle(container, "on", &mseb_enable_switch, mseb_enable_cb);
	if (mseb_get_enabled()) {
		lv_obj_add_state(mseb_enable_switch, LV_STATE_CHECKED);
	}

	for (int i = 0; i < MSEB_BANDS; i++) {
		lv_obj_t *card = lv_obj_create(container);
		lv_obj_set_width(card, lv_pct(100));
		lv_obj_set_height(card, bp_pick(100, 138));
		lv_obj_add_style(card, &theme_style_card, 0);
		lv_obj_set_style_radius(card, bp_pick(bp_tile_radius(), 12), 0);
		lv_obj_set_style_border_width(card, 0, 0);
		lv_obj_set_style_shadow_width(card, 0, 0);
		lv_obj_set_style_pad_hor(card, bp_pick(8, 20), 0);
		lv_obj_set_style_pad_ver(card, bp_pick(8, 12), 0);
		lv_obj_set_scrollable(card, false);
		lv_obj_set_event_bubble(card, true);

		lv_obj_t *name = lv_label_create(card);
		lv_label_set_text(name, tr(mseb_band_name[i]));
		lv_obj_add_style(name, &theme_style_text, 0);
		lv_obj_set_style_text_font(name, &font_ui_22, 0);
		lv_obj_align(name, LV_ALIGN_TOP_LEFT, 0, 0);

		mseb_values[i] = lv_label_create(card);
		lv_label_set_text_fmt(mseb_values[i], "%+d", mseb_get_value(i));
		lv_obj_add_style(mseb_values[i], &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(mseb_values[i], &font_ui_22, 0);
		lv_obj_align(mseb_values[i], LV_ALIGN_TOP_RIGHT, 0, 0);

		lv_obj_t *slider = lv_slider_create(card);
		lv_obj_set_width(slider, bp_pick(lv_pct(92), lv_pct(96)));
		lv_obj_set_height(slider, 10);
		lv_obj_align(slider, LV_ALIGN_BOTTOM_MID, 0, bp_pick(-27, -34));
		lv_slider_set_range(slider, -mseb_get_range(), mseb_get_range());
		// MSEB sliders are bipolar: zero sits in the middle and the coloured
		// bar grows from there, forwards for positives and backwards for
		// negatives. Without symmetrical mode LVGL fills from the left, so "-3"
		// would read as "almost nothing" rather than "a step below".
		lv_slider_set_mode(slider, LV_SLIDER_MODE_SYMMETRICAL);
		lv_slider_set_value(slider, mseb_get_value(i), LV_ANIM_OFF);

		lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
		lv_obj_set_style_bg_color(slider, theme()->text_secondary, LV_PART_MAIN);
		lv_obj_set_style_bg_opa(slider, LV_OPA_40, LV_PART_MAIN);
		lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
		lv_obj_set_style_bg_color(slider, theme()->accent, LV_PART_INDICATOR);
		lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
		lv_obj_set_style_bg_color(slider, lv_color_white(), LV_PART_KNOB);
		theme_apply_slider_knob(slider);
		lv_obj_set_style_pad_all(slider, bp_pick(5, 7), LV_PART_KNOB);
		lv_obj_set_style_shadow_width(slider, 6, LV_PART_KNOB);
		lv_obj_set_style_shadow_opa(slider, LV_OPA_30, LV_PART_KNOB);
		lv_obj_set_style_shadow_color(slider, lv_color_black(), LV_PART_KNOB);
		// Drag the knob, do not tap the track. A plain LVGL slider jumps its
		// value to wherever the finger lands, so brushing a row on the way past
		// would move a band. With ADV_HITTEST the slider only answers a press
		// that begins on the knob; anywhere else on the track the press goes to
		// the card behind it and scrolls the page.
		lv_obj_set_adv_hittest(slider, true);
		// The knob is 24 px across, and with ADV_HITTEST the extended click area
		// belongs to the knob alone rather than padding the whole track.
		lv_obj_set_ext_click_area(slider, 18);
		lv_obj_add_event_cb(slider, mseb_slider_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);
		lv_obj_add_event_cb(slider, mseb_released_cb, LV_EVENT_RELEASED, NULL);
		lv_obj_add_event_cb(slider, mseb_tap_cb, LV_EVENT_PRESSED, (void *)(intptr_t)i);
		lv_obj_add_event_cb(slider, mseb_tap_cb, LV_EVENT_PRESSING, (void *)(intptr_t)i);
		lv_obj_add_event_cb(slider, mseb_tap_cb, LV_EVENT_RELEASED, (void *)(intptr_t)i);
		lv_obj_add_event_cb(slider, mseb_tap_cb, LV_EVENT_PRESS_LOST, (void *)(intptr_t)i);
		lv_obj_add_event_cb(slider, mseb_tap_cb, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
		lv_obj_add_event_cb(slider, mseb_tap_cb, LV_EVENT_DOUBLE_CLICKED, (void *)(intptr_t)i);

		// Keep the ends below the track and out of the knob's drag area.
		for (int end = 0; end < 2; end++) {
			lv_obj_t *hint = lv_label_create(card);
			lv_label_set_text(hint, tr(mseb_ends[i][end]));
			lv_obj_set_width(hint, lv_pct(49));
			lv_label_set_long_mode(hint, LV_LABEL_LONG_CLIP);
			lv_obj_set_style_text_align(hint, end == 0 ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_RIGHT, 0);
			lv_obj_add_style(hint, &theme_style_text_dim, 0);
			lv_obj_set_style_text_font(hint, bp_is_tempotec_v1() ? &font_ui_14 : &font_ui_18, 0);
			lv_obj_align(hint, end == 0 ? LV_ALIGN_BOTTOM_LEFT : LV_ALIGN_BOTTOM_RIGHT, 0, 0);
		}

		mseb_sliders[i] = slider;
	}

	for (int i = 0; i < MSEB_BANDS; i++) {
		lv_obj_set_style_opa(mseb_sliders[i], LV_OPA_40, LV_STATE_DISABLED);
	}
	mseb_apply_sliders_enabled(mseb_get_enabled());

	// The gear and the reset, in the corner: the same pair of buttons the music
	// page wears.
	corner_button(mseb_screen, cfg, 0, &icon_music_settings, mseb_open_settings_cb, NULL);
	mseb_reset_btn = corner_button(mseb_screen, cfg, 1, &icon_reset, mseb_reset_cb, NULL);
	reset_button_enabled(mseb_reset_btn, mseb_get_enabled());
	msebsettings_set_reload_cb(refresh_mseb_sliders_values);

	switcher_attach_back_gesture(mseb_screen);
	theme_register_refresh(refresh_mseb_sliders);
}

// Remember track / remember volume: what survives a power cycle.
static lv_obj_t *remember_track_switch;
static lv_obj_t *remember_volume_switch;

static void remember_track_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(remember_track_switch, LV_STATE_CHECKED);
	config_set_int("player", "remember_track", on ? 1 : 0);
	config_save();
}

static void remember_volume_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(remember_volume_switch, LV_STATE_CHECKED);
	config_set_int("player", "remember_volume", on ? 1 : 0);
	if (on) {
		// Every output's own level, each into its own slot, as in the status bar
		// poll: what is remembered is where each socket was left, not the one
		// number the player happens to be at.
		//
		// The profiles' levels and not the one the hardware is at: in line out
		// the output sits at the fixed index, which is a mode and not a level
		// the user chose to come back to.
		volume_profile_persist_now();
	}
	config_save();
}

// ---------------------------------------------------------------------------
// Equaliser: the 10-band graphic EQ (src/system/eq.c), one vertical slider per
// octave band, +/-12 dB.
// ---------------------------------------------------------------------------

static lv_obj_t *eq_screen;
static lv_obj_t *eq_enable_switch;
static lv_obj_t *eq_sliders[EQ_BANDS];

// Puts every equalizer slider where the engine's gains are, after a reset.
static void refresh_eq_sliders_values(void) {
	for (int i = 0; i < EQ_BANDS; i++) {
		if (eq_sliders[i]) {
			lv_slider_set_value(eq_sliders[i], eq_get_band(i), LV_ANIM_OFF);
		}
	}
}

static void eq_apply_sliders_enabled(bool enabled) {
	for (int i = 0; i < EQ_BANDS; i++) {
		if (!eq_sliders[i]) {
			continue;
		}
		if (enabled) {
			lv_obj_remove_state(eq_sliders[i], LV_STATE_DISABLED);
		} else {
			lv_obj_add_state(eq_sliders[i], LV_STATE_DISABLED);
		}
	}
}

static void eq_enable_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(eq_enable_switch, LV_STATE_CHECKED);
	eq_set_enabled(on);
	eq_apply_sliders_enabled(on);
	reset_button_enabled(eq_reset_btn, on);
}

static void eq_slider_cb(lv_event_t *e) {
	int band = (int)(intptr_t)lv_event_get_user_data(e);
	if (band >= 0 && band < EQ_BANDS && eq_sliders[band]) {
		eq_set_band(band, (int)lv_slider_get_value(eq_sliders[band]));
	}
}

// "31" ... "16k": the label under each slider.
static void eq_freq_text(int freq, char *out, size_t size) {
	freq &= 0xffff; // the table tops out at 16000; quiets -Wformat-truncation
	if (freq >= 1000) {
		snprintf(out, size, "%dk", freq / 1000);
	} else {
		snprintf(out, size, "%d", freq);
	}
}

// Re-paint the sliders' fills after a theme/accent change.
static void refresh_eq_sliders(void) {
	for (int i = 0; i < EQ_BANDS; i++) {
		theme_apply_slider_knob(eq_sliders[i]);
		if (eq_sliders[i]) {
			lv_obj_set_style_bg_color(eq_sliders[i], theme()->accent, LV_PART_INDICATOR);
			lv_obj_set_style_bg_color(eq_sliders[i], theme()->text_secondary, LV_PART_MAIN);
		}
	}
}

static void build_eq_page(gui_config_t *cfg) {
	eq_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(eq_screen, cfg, "equaliser");

	settingsrow_toggle(container, "on", &eq_enable_switch, eq_enable_cb);
	if (eq_get_enabled()) {
		lv_obj_add_state(eq_enable_switch, LV_STATE_CHECKED);
	}

	// The band card: ten vertical sliders side by side, frequency underneath.
	//
	// Ten columns do not fit across 240 px, and a 360 px card is taller than
	// the whole V1 panel, so on that board the card is as tall as the page can
	// give it and the row of bands scrolls sideways inside it. Squeezing ten
	// columns into 216 px instead would leave 21 px each: narrower than the
	// frequency under them, which is what made the page unreadable.
	lv_obj_t *card = lv_obj_create(container);
	lv_obj_set_width(card, lv_pct(100));
	lv_obj_set_height(card, bp_pick(176, 360));
	lv_obj_add_style(card, &theme_style_card, 0);
	lv_obj_set_style_radius(card, bp_pick(bp_tile_radius(), 12), 0);
	lv_obj_set_style_border_width(card, 0, 0);
	lv_obj_set_style_shadow_width(card, 0, 0);
	lv_obj_set_style_pad_all(card, bp_pick(8, 14), 0);
	lv_obj_set_style_pad_gap(card, 0, 0);
	lv_obj_set_scrollable(card, bp_is_tempotec_v1());
	lv_obj_set_scroll_dir(card, LV_DIR_HOR);
	lv_obj_set_scrollbar_mode(card, LV_SCROLLBAR_MODE_AUTO);
	lv_obj_set_flex_flow(card, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(card, bp_pick(LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_SPACE_EVENLY), LV_FLEX_ALIGN_CENTER,
						  LV_FLEX_ALIGN_CENTER);

	for (int i = 0; i < EQ_BANDS; i++) {
		lv_obj_t *column = lv_obj_create(card);
		lv_obj_set_size(column, bp_pick(30, 38), lv_pct(100));
		lv_obj_set_style_bg_opa(column, 0, 0);
		lv_obj_set_style_border_width(column, 0, 0);
		lv_obj_set_style_pad_all(column, 0, 0);
		lv_obj_set_style_pad_gap(column, bp_pick(4, 8), 0);
		lv_obj_set_scrollable(column, false);
		lv_obj_set_flex_flow(column, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_flex_align(column, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

		lv_obj_t *slider = lv_slider_create(column);
		lv_obj_set_size(slider, 6, lv_pct(80));
		lv_slider_set_range(slider, EQ_GAIN_MIN_DB, EQ_GAIN_MAX_DB);
		lv_slider_set_value(slider, eq_get_band(i), LV_ANIM_OFF);

		lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_MAIN);
		lv_obj_set_style_bg_color(slider, theme()->text_secondary, LV_PART_MAIN);
		lv_obj_set_style_bg_opa(slider, LV_OPA_40, LV_PART_MAIN);
		lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_INDICATOR);
		lv_obj_set_style_bg_color(slider, theme()->accent, LV_PART_INDICATOR);
		lv_obj_set_style_radius(slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
		lv_obj_set_style_bg_color(slider, lv_color_white(), LV_PART_KNOB);
		theme_apply_slider_knob(slider);
		lv_obj_set_style_pad_all(slider, 7, LV_PART_KNOB);
		lv_obj_set_style_shadow_width(slider, 6, LV_PART_KNOB);
		lv_obj_set_style_shadow_opa(slider, LV_OPA_30, LV_PART_KNOB);
		lv_obj_set_style_shadow_color(slider, lv_color_black(), LV_PART_KNOB);
		// A 6 px trough is no touch target; each column's full width is.
		lv_obj_set_ext_click_area(slider, 16);
		lv_obj_add_event_cb(slider, eq_slider_cb, LV_EVENT_VALUE_CHANGED, (void *)(intptr_t)i);

		eq_sliders[i] = slider;

		char text[8];
		eq_freq_text(eq_band_freq[i], text, sizeof(text));
		lv_obj_t *label = lv_label_create(column);
		lv_label_set_text(label, text);
		lv_obj_add_style(label, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(label, bp_is_tempotec_v1() ? &font_ui_14 : &font_ui_18, 0);
	}

	// A dead slider looks dead: half opacity while the EQ is off.
	for (int i = 0; i < EQ_BANDS; i++) {
		lv_obj_set_style_opa(eq_sliders[i], LV_OPA_40, LV_STATE_DISABLED);
	}
	eq_apply_sliders_enabled(eq_get_enabled());

	// The gear and the reset, in the corner, like the MSEB page.
	corner_button(eq_screen, cfg, 0, &icon_music_settings, eq_open_settings_cb, NULL);
	eq_reset_btn = corner_button(eq_screen, cfg, 1, &icon_reset, eq_reset_cb, NULL);
	reset_button_enabled(eq_reset_btn, eq_get_enabled());
	eqsettings_set_reload_cb(refresh_eq_sliders_values);

	// What the scale means, in one dim line under the sliders.
	lv_obj_t *note = lv_label_create(container);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_label_set_text(note, tr("musicsettings_eq_note"));

	switcher_attach_back_gesture(eq_screen);
	theme_register_refresh(refresh_eq_sliders);
}

// ---------------------------------------------------------------------------
// What the control centre's quick buttons reach in here: the two pages, and
// the two switches, so a toggle from outside leaves this page consistent.
// ---------------------------------------------------------------------------

lv_obj_t *musicsettings_eq_screen(void) { return eq_screen; }
lv_obj_t *musicsettings_mseb_screen(void) { return mseb_screen; }

lv_obj_t *musicsettings_fade_screen(void) { return fade_screen; }

static lv_obj_t *playback_screen;
lv_obj_t *musicsettings_playback_screen(void) { return playback_screen; }
lv_obj_t *musicsettings_soundfield_screen(void) { return soundfield_screen; }
lv_obj_t *musicsettings_crossfeed_screen(void) { return crossfeed_screen; }


bool musicsettings_fade_enabled(void) { return config_get_bool("audio", "fade", false); }

bool musicsettings_endless_shuffle(void) { return config_get_bool("player", "endless_shuffle", false); }

// The A-B loop row in the now-playing menu. The loop is armed by marking its
// points, so this is not a global switch for the loop itself -- it decides
// whether the menu reaches it. On by default.
bool musicsettings_ab_loop_enabled(void) { return config_get_bool("player", "ab_loop", true); }

// The setters below are also called by the control centre, which can sit open
// on top of this page, so the chevrons have to be repainted from here.
static void refresh_active_chevrons(void);

void musicsettings_set_fade_enabled(bool enabled) {
	config_set_bool("audio", "fade", enabled);
	config_save();
	fade_apply_setting();
	if (fade_switch) {
		fade_refresh_labels(); // the page's own switch and its slider follow
	}
	refresh_active_chevrons();
}

bool musicsettings_high_gain(void) { return config_get_int("audio", "high_gain", 0) != 0; }

void musicsettings_set_high_gain(bool enabled) {
	config_set_int("audio", "high_gain", enabled ? 1 : 0);
	config_save();
	set_high_gain(enabled ? 1 : 0);
	volume_reading_moved();
	if (gain_switch) {
		if (enabled) {
			lv_obj_add_state(gain_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(gain_switch, LV_STATE_CHECKED);
		}
	}
}

void musicsettings_set_eq_enabled(bool enabled) {
	eq_set_enabled(enabled);
	if (eq_enable_switch) {
		if (enabled) {
			lv_obj_add_state(eq_enable_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(eq_enable_switch, LV_STATE_CHECKED);
		}
	}
	eq_apply_sliders_enabled(enabled);
	reset_button_enabled(eq_reset_btn, enabled);
	refresh_active_chevrons();
}

void musicsettings_set_mseb_enabled(bool enabled) {
	mseb_set_enabled(enabled);
	if (mseb_enable_switch) {
		if (enabled) {
			lv_obj_add_state(mseb_enable_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(mseb_enable_switch, LV_STATE_CHECKED);
		}
	}
	mseb_apply_sliders_enabled(enabled);
	reset_button_enabled(mseb_reset_btn, enabled);
	refresh_active_chevrons();
}

// The rows whose chevron says whether what lies behind it is on. Every row
// that can be switched off, not a selection of them: a green chevron on MSEB
// and a grey one on an enabled fade is not a nuance, it is a lie.
static lv_obj_t *eq_row, *peq_row, *mseb_row, *soundfield_row, *spatial_row, *crossfeed_row, *fade_row, *balance_row, *vlimit_row;

// A row whose module is off was never built, so there is no row to paint.
static void chevron_if(lv_obj_t *row, bool active) {
	if (row) {
		settingsrow_chevron_active(row, active);
	}
}

static void refresh_active_chevrons(void) {
	chevron_if(eq_row, eq_get_enabled());
	chevron_if(peq_row, peq_get_enabled());
	chevron_if(mseb_row, mseb_get_enabled());
	chevron_if(soundfield_row, soundfield_get_enabled());
	chevron_if(spatial_row, spatial_get_enabled());
	chevron_if(crossfeed_row, crossfeed_get_enabled());
	settingsrow_chevron_active(fade_row, musicsettings_fade_enabled());
	chevron_if(balance_row, balance_get_enabled());
	chevron_if(vlimit_row, volume_limit_enabled());
}

static void screen_loaded_cb(lv_event_t *e) {
	(void)e;
	refresh_filter_checks();
	// Back from either page: the chevron follows what was left switched on.
	refresh_active_chevrons();
}

// The row asks which folders first; the scan page opens only from there,
// which is why it carries no chevron.
static void scan_row_cb(lv_event_t *e) {
	(void)e;
	libraryscan_choose_folders();
}

static void album_chain_cb(lv_event_t *e) {
	device_state_set_album_chaining(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// ---------------------------------------------------------------------------
// Playback options
//
// What playback does around a track rather than to it: which track comes next
// when the queue runs out, what survives the power switch, and whether the
// silence between two tracks is real. A page of its own rather than toggles on
// the music page among the DAC's own settings: nothing here touches the sound.
// ---------------------------------------------------------------------------

static lv_obj_t *folder_chain_switch;
static lv_obj_t *scan_screen;
static lv_obj_t *keep_articles_switch;
static lv_obj_t *detect_changes_switch;
static lv_obj_t *display_screen;
static lv_obj_t *library_screen;
static lv_obj_t *album_view_switch;
static lv_obj_t *album_grid_switch;
static lv_obj_t *browse_covers_switch;
static lv_obj_t *browse_grid_switch;
static lv_obj_t *quality_badges_switch;
static lv_obj_t *allow_delete_switch;
static lv_obj_t *go_to_current_switch;

static void folder_chain_cb(lv_event_t *e) {
	device_state_set_folder_chaining(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// The dim paragraph under a toggle that needs one.
static lv_obj_t *option_note(lv_obj_t *parent, const char *text) {
	lv_obj_t *note = lv_label_create(parent);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_label_set_text(note, tr(text));
	return note;
}

// ---------------------------------------------------------------------------
// Scan options
//
// The scan itself, and the one setting that only means anything to a scan: how
// a name is filed. It is a page of its own because the answer to "why did
// nothing change?" lives here -- the article switch is written into the index
// while it is being built, so it is read at the same moment the scan is
// started, in the same place.
// ---------------------------------------------------------------------------

static void keep_articles_cb(lv_event_t *e) {
	bool keep = lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED);
	config_set_int("player", "skip_articles", keep ? 0 : 1);
	config_save();
	// Straight away, so a scan started from the row above it uses the answer
	// the switch is showing.
	library_set_skip_articles(!keep);
}

// The retag check is part of Detect changes, and shown only while that is on.
static lv_obj_t *retagged_row, *retagged_note;

static void retagged_show(void) {
	bool on = library_detect_changes();
	lv_obj_set_hidden(retagged_row, !on);
	lv_obj_set_hidden(retagged_note, !on);
}

// Detect changes can be turned on behind the page's back, by the first scan
// (libraryscan.c), so the switch is read again each time the page comes up.
static void scan_page_loading_cb(lv_event_t *e) {
	(void)e;
	lv_obj_set_state(detect_changes_switch, LV_STATE_CHECKED, library_detect_changes());
	retagged_show();
}

static void detect_changes_cb(lv_event_t *e) {
	library_set_detect_changes(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	retagged_show();
}

static void detect_retagged_cb(lv_event_t *e) {
	library_set_detect_retagged(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// How tracks are filed: artists and genres split, albums joined. The index is
// filed again once, when the page is left, however many of these were touched
// on the way (library_reorganize).
static bool organize_changed;

static void organize_touched(void) { organize_changed = true; }

static lv_obj_t *split_artists_switch, *split_artists_pills;
static lv_obj_t *split_genres_switch, *split_genres_pills;
static lv_obj_t *unsplit_row;
static lv_obj_t *join_albums_switch;

typedef struct {
	const char *text;
	unsigned bit;
} split_pill_t;

static const split_pill_t SPLIT_ARTIST_PILLS[] = {
	{";", LIBRARY_SPLIT_SEMICOLON},
	{"/", LIBRARY_SPLIT_SLASH},
	{"&", LIBRARY_SPLIT_AMPERSAND},
	{",", LIBRARY_SPLIT_COMMA},
	{"feat.", LIBRARY_SPLIT_FEAT},
	{"vs.", LIBRARY_SPLIT_VS},
};
static const split_pill_t SPLIT_GENRE_PILLS[] = {
	{";", LIBRARY_SPLIT_SEMICOLON},
	{"/", LIBRARY_SPLIT_SLASH},
	{",", LIBRARY_SPLIT_COMMA},
};
#define SPLIT_ARTIST_COUNT (int)(sizeof(SPLIT_ARTIST_PILLS) / sizeof(SPLIT_ARTIST_PILLS[0]))
#define SPLIT_GENRE_COUNT (int)(sizeof(SPLIT_GENRE_PILLS) / sizeof(SPLIT_GENRE_PILLS[0]))
static lv_obj_t *split_artist_pill[SPLIT_ARTIST_COUNT];
static lv_obj_t *split_genre_pill[SPLIT_GENRE_COUNT];

static void organize_refresh(void) {
	bool artists = library_split_artists();
	bool genres = library_split_genres();
	unsigned a = library_artist_separators();
	unsigned g = library_genre_separators();

	lv_obj_set_state(split_artists_switch, LV_STATE_CHECKED, artists);
	lv_obj_set_hidden(split_artists_pills, !artists);
	lv_obj_set_hidden(unsplit_row, !artists);
	for (int i = 0; i < SPLIT_ARTIST_COUNT; i++) {
		settingsrow_pill_active(split_artist_pill[i], (a & SPLIT_ARTIST_PILLS[i].bit) != 0);
	}
	lv_obj_set_state(split_genres_switch, LV_STATE_CHECKED, genres);
	lv_obj_set_hidden(split_genres_pills, !genres);
	for (int i = 0; i < SPLIT_GENRE_COUNT; i++) {
		settingsrow_pill_active(split_genre_pill[i], (g & SPLIT_GENRE_PILLS[i].bit) != 0);
	}
	lv_obj_set_state(join_albums_switch, LV_STATE_CHECKED, library_join_albums());
}

static void split_artists_cb(lv_event_t *e) {
	library_set_split_artists(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	organize_touched();
	organize_refresh();
}

static void split_genres_cb(lv_event_t *e) {
	library_set_split_genres(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	organize_touched();
	organize_refresh();
}

// The pills are switches of their own: any number of separators at once.
static void split_artist_pill_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	unsigned bit = (unsigned)(uintptr_t)lv_event_get_user_data(e);
	library_set_artist_separators(library_artist_separators() ^ bit);
	organize_touched();
	organize_refresh();
}

static void genre_pill_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	unsigned bit = (unsigned)(uintptr_t)lv_event_get_user_data(e);
	library_set_genre_separators(library_genre_separators() ^ bit);
	organize_touched();
	organize_refresh();
}

static void join_albums_cb(lv_event_t *e) {
	library_set_join_albums(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	organize_touched();
}

// Leaving for anywhere but the exceptions page, which is part of this one.
static void organize_leave_cb(lv_event_t *e) {
	(void)e;
	lv_obj_t *next = lv_screen_active();
	if (!organize_changed || next == scan_screen || next == artistexceptions_screen) {
		return;
	}
	organize_changed = false;
	library_reorganize();
}

static void build_scan_page(gui_config_t *cfg) {
	scan_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(scan_screen, cfg, "musicsettings_scan_options");
	settingsrow_title_corner_slots(settingsrow_page_title(scan_screen), cfg, 0);

	settingsrow_action(container, "musicsettings_scan_music_library", scan_row_cb, NULL);

	settingsrow_toggle(container, "musicsettings_do_not_ignore_articles", &keep_articles_switch, keep_articles_cb);
	if (!library_skip_articles()) {
		lv_obj_add_state(keep_articles_switch, LV_STATE_CHECKED);
	}

	// What happens when the card comes back from somewhere else: its new
	// files go into the index without a scan.
	settingsrow_toggle(container, "musicsettings_detect_changes", &detect_changes_switch, detect_changes_cb);
	option_note(container, "musicsettings_detect_changes_note");
	if (library_detect_changes()) {
		lv_obj_add_state(detect_changes_switch, LV_STATE_CHECKED);
	}

	lv_obj_t *retagged_switch = NULL;
	retagged_row = settingsrow_toggle(container, "musicsettings_detect_retagged", &retagged_switch, detect_retagged_cb);
	retagged_note = option_note(container, "musicsettings_detect_retagged_note");
	lv_obj_set_state(retagged_switch, LV_STATE_CHECKED, library_detect_retagged());
	retagged_show();

	settingsrow_toggle_pills(container, "musicsettings_split_artists", split_artists_cb, &split_artists_switch,
							 &split_artists_pills);
	for (int i = 0; i < SPLIT_ARTIST_COUNT; i++) {
		split_artist_pill[i] = settingsrow_pill_text(split_artists_pills, SPLIT_ARTIST_PILLS[i].text, (int)SPLIT_ARTIST_PILLS[i].bit,
											   split_artist_pill_cb);
	}
	unsplit_row = settingsrow_add(container, "musicsettings_unsplit_artists", NULL, switch_screen_cb,
								  artistexceptions_screen);

	settingsrow_toggle_pills(container, "musicsettings_split_genres", split_genres_cb, &split_genres_switch,
							 &split_genres_pills);
	for (int i = 0; i < SPLIT_GENRE_COUNT; i++) {
		split_genre_pill[i] =
			settingsrow_pill_text(split_genres_pills, SPLIT_GENRE_PILLS[i].text, (int)SPLIT_GENRE_PILLS[i].bit, genre_pill_cb);
	}
	option_note(container, "musicsettings_split_note");

	settingsrow_toggle(container, "musicsettings_join_albums", &join_albums_switch, join_albums_cb);
	option_note(container, "musicsettings_join_albums_note");

	organize_refresh();
	lv_obj_add_event_cb(scan_screen, scan_page_loading_cb, LV_EVENT_SCREEN_LOAD_START, NULL);
	lv_obj_add_event_cb(scan_screen, organize_leave_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	lv_obj_add_event_cb(artistexceptions_screen, organize_leave_cb, LV_EVENT_SCREEN_UNLOADED, NULL);

	switcher_attach_back_gesture(scan_screen);
}

// ---------------------------------------------------------------------------
// Display options
//
// What the lists and the now-playing page show, as opposed to what playback
// does with them. A page of its own rather than rows on the music page: it is
// the third such question -- how a name is filed, what happens after a track,
// what a list shows -- and the other two already have one. How the library's
// own lists look is one page further in, under Library.
// ---------------------------------------------------------------------------

static void album_view_cb(lv_event_t *e) {
	medialist_set_album_view(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void album_grid_cb(lv_event_t *e) {
	medialist_set_album_grid(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void browse_covers_cb(lv_event_t *e) {
	config_set_bool("library", "browse_covers", lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	config_save();
}

static void browse_grid_cb(lv_event_t *e) {
	config_set_bool("library", "browse_grid", lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	config_save();
}

// Which of Browse and Playlists the Music page puts on its sixth tile. Kept
// here with the rest of the display options; the Music page reads it and paints
// itself.
static lv_obj_t *playlists_first_switch;

bool musicsettings_playlists_first(void) { return config_get_bool("music", "playlists_first", false); }

static void playlists_first_cb(lv_event_t *e) {
	config_set_bool("music", "playlists_first", lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	config_save();
	music_refresh_layout();
}

// Duplicate handling: ask / skip / allow
static lv_obj_t *duplicate_pills;
static lv_obj_t *duplicate_ask_pill;
static lv_obj_t *duplicate_skip_pill;
static lv_obj_t *duplicate_allow_pill;

static void duplicate_refresh(void) {
	playlists_duplicate_mode_t m = playlists_duplicate_mode();
	if (duplicate_ask_pill) settingsrow_pill_active(duplicate_ask_pill, m == PLAYLISTS_DUPLICATE_ASK);
	if (duplicate_skip_pill) settingsrow_pill_active(duplicate_skip_pill, m == PLAYLISTS_DUPLICATE_SKIP);
	if (duplicate_allow_pill) settingsrow_pill_active(duplicate_allow_pill, m == PLAYLISTS_DUPLICATE_ALLOW);
}

static void duplicate_pick_cb(lv_event_t *e) {
	int v = (int)(intptr_t)lv_event_get_user_data(e);
	playlists_set_duplicate_mode((playlists_duplicate_mode_t)v);
	duplicate_refresh();
}

static lv_obj_t *nowplaying_at_boot_switch;

static void nowplaying_at_boot_cb(lv_event_t *e) {
	config_set_bool("music", "nowplaying_at_boot", lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	config_save();
}

static void go_to_current_cb(lv_event_t *e) {
	medialist_set_go_to_current(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void quality_badges_cb(lv_event_t *e) {
	medialist_set_quality_badges(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// Deleting tracks from the card. Off by default: of everything a selection can
// do, this is the one that destroys something, and it is not a thing to
// discover by pressing the button next to "add to the favourites".
bool musicsettings_allow_delete(void) { return config_get_bool("library", "allow_delete", false); }

static void allow_delete_cb(lv_event_t *e) {
	config_set_bool("library", "allow_delete", lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	config_save();
}

// "Show artist": a switch, and under it one pill per list it can be shown on.
// The pills are each on or off rather than one of three -- the artist can be
// wanted on the albums and on all the tracks alike -- and at least one stays
// on: a switch that is on and shows nothing anywhere is one nobody can read.
static lv_obj_t *artist_switch;
static lv_obj_t *artist_pills;
#define ARTIST_PILLS 7
static lv_obj_t *artist_pill[ARTIST_PILLS];
static const int ARTIST_PILL_BITS[ARTIST_PILLS] = {
	MEDIALIST_ARTIST_TRACKS,	 MEDIALIST_ARTIST_ALBUMS,	MEDIALIST_ARTIST_GENRES,	  MEDIALIST_ARTIST_YEARS,
	MEDIALIST_ARTIST_FAVOURITES, MEDIALIST_ARTIST_PLAYLISTS, MEDIALIST_ARTIST_MOST_PLAYED};

static void artist_refresh(void) {
	if (!artist_switch) {
		return;
	}
	bool on = medialist_show_artist();
	int lists = medialist_artist_lists();
	if (on) {
		lv_obj_add_state(artist_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(artist_pills, false);
	} else {
		lv_obj_remove_state(artist_switch, LV_STATE_CHECKED);
		lv_obj_set_hidden(artist_pills, true);
	}
	for (int i = 0; i < ARTIST_PILLS; i++) {
		settingsrow_pill_active(artist_pill[i], (lists & ARTIST_PILL_BITS[i]) != 0);
	}
}

static void artist_toggle_cb(lv_event_t *e) {
	(void)e;
	medialist_set_show_artist(lv_obj_has_state(artist_switch, LV_STATE_CHECKED), medialist_artist_lists());
	artist_refresh();
}

static void artist_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	int lists = medialist_artist_lists() ^ (int)(intptr_t)lv_event_get_user_data(e);
	if ((lists & MEDIALIST_ARTIST_ALL) == 0) {
		return; // the last one stays on
	}
	medialist_set_show_artist(medialist_show_artist(), lists);
	artist_refresh();
}

static lv_obj_t *track_artist_switch;

static void track_artist_cb(lv_event_t *e) {
	metadata_set_track_artist(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
	player_refresh_artist();
}

static lv_obj_t *coverflow_switch;

static void coverflow_cb(lv_event_t *e) {
	coverflow_set_enabled(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// ---------------------------------------------------------------------------
// Which of the four arrangements the now-playing page uses
//
// Here and not under Appearance, where everything applies to the whole
// interface: this is about the music and nothing else. Which of the four a
// given source can use is the page's question and not this one's -- Waveform is
// built out of a file on the card and a station keeps Standard whatever is
// chosen, while Studio and Immersive take all of them (see the note under the
// pills).
//
// The page owns the setting; this stores it and asks the page to decide again.
// ---------------------------------------------------------------------------

static lv_obj_t *art_shape_pills[3];

static void art_shape_refresh(void) {
	for (int i = 0; i < 3; i++) {
		if (art_shape_pills[i]) settingsrow_pill_active(art_shape_pills[i], player_art_shape_get() == (player_art_shape_t)i);
	}
}

static void art_shape_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) return;
	player_art_shape_set((player_art_shape_t)(intptr_t)lv_event_get_user_data(e));
	art_shape_refresh();
}

static lv_obj_t *hires_pills[3];
static lv_obj_t *hires_style_pills[HIRESBADGE_STYLE_COUNT];
static lv_obj_t *hires_card;

static void hires_refresh(void) {
	player_layout_t layout = player_layout_get();
	if (hires_card)
		lv_obj_set_hidden(hires_card, layout == PLAYER_LAYOUT_ALBUM_ART_MAX || layout == PLAYER_LAYOUT_STICKER);
	player_hires_position_t pos = player_hires_position_get(layout);
	for (int i = 0; i < 3; i++) {
		if (hires_pills[i]) settingsrow_pill_active(hires_pills[i], pos == (player_hires_position_t)i);
	}
	hiresbadge_style_t style = player_hires_style_get();
	for (int i = 0; i < HIRESBADGE_STYLE_COUNT; i++) {
		if (hires_style_pills[i]) settingsrow_pill_active(hires_style_pills[i], style == (hiresbadge_style_t)i);
	}
}

static void hires_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) return;
	player_hires_position_set(player_layout_get(), (player_hires_position_t)(intptr_t)lv_event_get_user_data(e));
	hires_refresh();
}

static void hires_style_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) return;
	player_hires_style_set((hiresbadge_style_t)(intptr_t)lv_event_get_user_data(e));
	hires_refresh();
}

static lv_obj_t *layout_standard_pill;
static lv_obj_t *layout_alternative_pill;
static lv_obj_t *layout_studio_pill;
static lv_obj_t *layout_immersive_pill;
static lv_obj_t *layout_poster_pill;
static lv_obj_t *layout_vinyl_pill;
static lv_obj_t *layout_sticker_pill;
static lv_obj_t *layout_aam_pill; // only built on the V1, the panel it is measured for
// Album Art Max's own row: the band along the foot of the sleeve or up its left
// edge. Shown only while that arrangement is the chosen one, and only where it
// is offered at all -- it says nothing about the other five.
static lv_obj_t *aam_leftie_row, *aam_leftie_note;

// The row belongs to the arrangement, so it appears with it, on the same
// answer the pills are drawn from rather than on a second reading of the
// setting.
static void aam_leftie_show(void) {
	bool on = aam_leftie_row && player_layout_get() == PLAYER_LAYOUT_ALBUM_ART_MAX;
	if (aam_leftie_row) {
		lv_obj_set_hidden(aam_leftie_row, !on);
	}
	if (aam_leftie_note) {
		lv_obj_set_hidden(aam_leftie_note, !on);
	}
}

static void layout_refresh(void) {
	if (!layout_standard_pill) {
		return;
	}
	player_layout_t chosen = player_layout_get();
	settingsrow_pill_active(layout_standard_pill, chosen == PLAYER_LAYOUT_STANDARD);
	settingsrow_pill_active(layout_alternative_pill, chosen == PLAYER_LAYOUT_ALTERNATIVE);
	settingsrow_pill_active(layout_studio_pill, chosen == PLAYER_LAYOUT_STUDIO);
	settingsrow_pill_active(layout_immersive_pill, chosen == PLAYER_LAYOUT_IMMERSIVE);
	settingsrow_pill_active(layout_poster_pill, chosen == PLAYER_LAYOUT_POSTER);
	if (layout_vinyl_pill) settingsrow_pill_active(layout_vinyl_pill, chosen == PLAYER_LAYOUT_VINYL);
	if (layout_sticker_pill) settingsrow_pill_active(layout_sticker_pill, chosen == PLAYER_LAYOUT_STICKER);
	if (layout_aam_pill) {
		settingsrow_pill_active(layout_aam_pill, chosen == PLAYER_LAYOUT_ALBUM_ART_MAX);
	}
	aam_leftie_show();
	hires_refresh();
}

static void layout_pick_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	player_layout_set((player_layout_t)(intptr_t)lv_event_get_user_data(e));
	layout_refresh();
}

static void player_status_color_cb(lv_event_t *e) {
	player_status_color_set(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void player_status_bar_cb(lv_event_t *e) {
	player_status_bar_set(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

static void player_aam_blur_cb(lv_event_t *e) {
	player_aam_blur_set(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// The sleeve's colour on the play button and the progress bar, in whichever
// arrangement is up. The page owns the setting, as for the layout above; this
// only stores it and lets the repaint it does show behind this page.
static lv_obj_t *cover_tint_switch;

static void cover_tint_cb(lv_event_t *e) {
	player_cover_tint_set(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// The play/pause button on a filled disc, as the original player drew it
// ("legacy"). Stored and repainted by the player, like the tint above.
static lv_obj_t *legacy_play_switch;

static void legacy_play_cb(lv_event_t *e) { player_legacy_play_set(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED)); }

// Replace the format line with the tagged year in custom player layouts.
static void recording_year_cb(lv_event_t *e) {
	player_recording_year_set(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// Where Album Art Max puts its scrub bar: along the foot of the sleeve, or up
// its left edge. Only the arrangement above can answer for it, so this stores
// the setting and lets the page move the bar if it is the one on screen.
static lv_obj_t *aam_leftie_switch;

static void aam_leftie_cb(lv_event_t *e) {
	player_aam_leftie_set(lv_obj_has_state(lv_event_get_target(e), LV_STATE_CHECKED));
}

// ---------------------------------------------------------------------------
// Rearrange main page
//
// The tiles on the Music page, ordered and shown or hidden with the same
// two-section grip drag as the control centre and keyboard layout pages.
// ---------------------------------------------------------------------------

// What a row of "Rearrange main page" needs: the words it is labelled with and
// the glyph it wears. The name it is saved under, and the rule about which
// tiles are offered at all, live in tilelayout.c -- including the retired
// "Most played" tile and the newly orderable Favourites tile.
typedef struct {
	const char *label;
	const lv_image_dsc_t *icon;
} tile_info_t;

static const tile_info_t TILE_INFO[MUSIC_TILE_COUNT] = {
	[MUSIC_TILE_ALL_TRACKS] = {"music_all_tracks", &icon_music2},
	[MUSIC_TILE_ALBUMS] = {"albums", &icon_album},
	[MUSIC_TILE_ARTISTS] = {"artists", &icon_artist},
	[MUSIC_TILE_ALBUM_ARTISTS] = {"music_album_artists", &icon_artist_album},
	[MUSIC_TILE_GENRES] = {"music_genres", &icon_genre},
	[MUSIC_TILE_YEARS] = {"music_years", &icon_year},
	[MUSIC_TILE_PLAYLISTS] = {"playlists", &icon_list_music},
	[MUSIC_TILE_MOST_PLAYED] = {"music_most_played", &icon_most_played},
	[MUSIC_TILE_BROWSE] = {"music_browse", &icon_folder},
	[MUSIC_TILE_FAVOURITES] = {"favourites", &icon_star},
};

int musicsettings_main_tiles(music_tile_id_t *out, int max) { return tilelayout_active(out, max); }

int musicsettings_hidden_tiles(music_tile_id_t *out, int max) { return tilelayout_hidden(out, max); }

static void rearrange_populate(void);

void musicsettings_set_main_tiles(const music_tile_id_t *active, int active_count, const music_tile_id_t *hidden,
								  int hidden_count) {
	tilelayout_save(active, active_count, hidden, hidden_count);

	rearrange_populate();
	music_refresh_layout();
}

#define REARRANGE_ROW_HEIGHT bp_pick(38, 66)
#define REARRANGE_ROW_GAP bp_pick(6, 10)
#define REARRANGE_ROW_PITCH (REARRANGE_ROW_HEIGHT + REARRANGE_ROW_GAP)
#define REARRANGE_HEADING_HEIGHT bp_pick(24, 38)
#define REARRANGE_HEADING_TOP_GAP bp_pick(10, 18)
#define REARRANGE_IN_USE_ROWS_TOP REARRANGE_HEADING_HEIGHT

typedef struct {
	lv_obj_t *row;
	lv_obj_t *icon;
	lv_obj_t *name;
	lv_obj_t *grip;
	music_tile_id_t tile;
	bool in_use;
} rearrange_entry_t;

typedef struct {
	bool in_use;
	int slot;
} rearrange_drop_target_t;

static lv_obj_t *rearrange_screen;
static lv_obj_t *rearrange_page;
static lv_obj_t *rearrange_body;
static lv_obj_t *rearrange_in_use_count;
static lv_obj_t *rearrange_others_heading;
static lv_obj_t *rearrange_drop_line;
static rearrange_entry_t rearrange_entries[MUSIC_TILE_COUNT];

static int rearrange_drag_row = -1;
static int rearrange_drag_grab_y = 0;
static bool rearrange_drag_moved = false;

lv_obj_t *musicsettings_library_screen(void) { return library_screen; }
lv_obj_t *musicsettings_rearrange_screen(void) { return rearrange_screen; }

static int rearrange_count_in_use(void) {
	int n = 0;
	for (int i = 0; i < MUSIC_TILE_COUNT; i++) {
		if (rearrange_entries[i].in_use) {
			n++;
		}
	}
	return n;
}

static int rearrange_others_top(void) {
	int n = rearrange_count_in_use();
	return REARRANGE_IN_USE_ROWS_TOP + n * REARRANGE_ROW_PITCH - REARRANGE_ROW_GAP + REARRANGE_HEADING_TOP_GAP;
}

static int rearrange_others_rows_top(void) { return rearrange_others_top() + REARRANGE_HEADING_HEIGHT; }

static int rearrange_row_y(int index) {
	if (rearrange_entries[index].in_use) {
		return REARRANGE_IN_USE_ROWS_TOP + index * REARRANGE_ROW_PITCH;
	}
	int n_in_use = rearrange_count_in_use();
	return rearrange_others_rows_top() + (index - n_in_use) * REARRANGE_ROW_PITCH;
}

static void rearrange_populate(void) {
	if (!rearrange_body) {
		return;
	}

	music_tile_id_t active[MUSIC_TILE_COUNT];
	music_tile_id_t hidden[MUSIC_TILE_COUNT];
	int act_n = 0, hid_n = 0;
	tilelayout_load(active, &act_n, hidden, &hid_n);

	for (int i = 0; i < act_n; i++) {
		rearrange_entries[i].tile = active[i];
		rearrange_entries[i].in_use = true;
	}
	for (int i = 0; i < hid_n; i++) {
		rearrange_entries[act_n + i].tile = hidden[i];
		rearrange_entries[act_n + i].in_use = false;
	}

	char count_str[16];
	snprintf(count_str, sizeof(count_str), "%d/%d", act_n, MUSIC_TILE_COUNT);
	lv_label_set_text(rearrange_in_use_count, count_str);

	lv_obj_set_y(rearrange_others_heading, rearrange_others_top());

	for (int i = 0; i < MUSIC_TILE_COUNT; i++) {
		rearrange_entry_t *e = &rearrange_entries[i];
		lv_image_set_src(e->icon, TILE_INFO[e->tile].icon);
		// Tiles swap between 4x artwork (music2) and built-in 32 px glyphs;
		// the drawn size has to follow the source, not the creation size.
		theme_icon_fit_scale(e->icon, lv_image_get_src(e->icon), bp_pick(22, 32));
		lv_label_set_text(e->name, tr(TILE_INFO[e->tile].label));
		lv_obj_set_pos(e->row, 0, rearrange_row_y(i));
		lv_obj_set_style_border_width(e->row, 0, 0);
		// A tile the page no longer offers sits here dimmed, and tapping it
		// does nothing: it is where an arrangement written by an older build
		// keeps it, so that arranging the page again does not throw it away.
		bool offered = tilelayout_available(e->tile);
		lv_obj_set_style_opa(e->row, offered ? LV_OPA_COVER : LV_OPA_50, 0);
	}

	int rows_below = hid_n > 0 ? hid_n : 1;
	lv_obj_set_height(rearrange_body, rearrange_others_rows_top() + rows_below * REARRANGE_ROW_PITCH + 8);
}

static void rearrange_refresh_async(void *unused) {
	(void)unused;
	rearrange_populate();
}

static void rearrange_save_entries(void) {
	music_tile_id_t active[MUSIC_TILE_COUNT];
	music_tile_id_t hidden[MUSIC_TILE_COUNT];
	int act_n = 0, hid_n = 0;
	for (int i = 0; i < MUSIC_TILE_COUNT; i++) {
		if (rearrange_entries[i].in_use) {
			active[act_n++] = rearrange_entries[i].tile;
		} else {
			hidden[hid_n++] = rearrange_entries[i].tile;
		}
	}
	musicsettings_set_main_tiles(active, act_n, hidden, hid_n);
}

static rearrange_drop_target_t rearrange_target_at(lv_point_t screen_pt) {
	lv_area_t body_area;
	lv_obj_get_coords(rearrange_body, &body_area);
	int local_y = screen_pt.y - body_area.y1;

	int n_in_use = rearrange_count_in_use();
	int split = rearrange_others_top() - REARRANGE_HEADING_TOP_GAP / 2;

	bool lock_in_use = rearrange_drag_row >= 0 && rearrange_entries[rearrange_drag_row].in_use && n_in_use <= 1;
	if (lock_in_use || local_y < split) {
		int rel = local_y - REARRANGE_IN_USE_ROWS_TOP + REARRANGE_ROW_PITCH / 2;
		int slot = rel / REARRANGE_ROW_PITCH;
		if (slot < 0) {
			slot = 0;
		}
		if (slot > n_in_use) {
			slot = n_in_use;
		}
		return (rearrange_drop_target_t){.in_use = true, .slot = slot};
	}

	int n_others = MUSIC_TILE_COUNT - n_in_use;
	int rows_top = rearrange_others_rows_top();
	int rel = local_y - rows_top + REARRANGE_ROW_PITCH / 2;
	int slot = rel / REARRANGE_ROW_PITCH;
	if (slot < 0) {
		slot = 0;
	}
	if (slot > n_others) {
		slot = n_others;
	}
	return (rearrange_drop_target_t){.in_use = false, .slot = slot};
}

static void rearrange_drop_line_show(rearrange_drop_target_t t) {
	int y;
	if (t.in_use) {
		y = REARRANGE_IN_USE_ROWS_TOP + t.slot * REARRANGE_ROW_PITCH - REARRANGE_ROW_GAP / 2 - 2;
	} else {
		y = rearrange_others_rows_top() + t.slot * REARRANGE_ROW_PITCH - REARRANGE_ROW_GAP / 2 - 2;
	}
	lv_obj_set_y(rearrange_drop_line, y);
	lv_obj_set_hidden(rearrange_drop_line, false);
	lv_obj_move_foreground(rearrange_drop_line);
}

static void rearrange_carried_look(int index, bool carried) {
	lv_obj_t *row = rearrange_entries[index].row;
	lv_obj_set_style_border_width(row, carried ? 2 : 0, 0);
	lv_obj_set_style_border_color(row, theme()->accent, 0);
}

static void rearrange_edge_scroll(lv_point_t screen_pt) {
	lv_area_t area;
	lv_obj_get_coords(rearrange_page, &area);
	int zone = bp_pick(28, 42);
	int step = bp_pick(6, 10);

	if (screen_pt.y < area.y1 + zone) {
		int up = lv_obj_get_scroll_top(rearrange_page);
		if (up > 0) {
			lv_obj_scroll_by(rearrange_page, 0, step < up ? step : up, LV_ANIM_OFF);
		}
	} else if (screen_pt.y > area.y2 - zone) {
		int down = lv_obj_get_scroll_bottom(rearrange_page);
		if (down > 0) {
			lv_obj_scroll_by(rearrange_page, 0, -(step < down ? step : down), LV_ANIM_OFF);
		}
	}
}

static void rearrange_drop(int from, rearrange_drop_target_t target) {
	int n_in_use = rearrange_count_in_use();
	int to = target.in_use ? target.slot : n_in_use + target.slot;
	if (from < to) {
		to--;
	}
	if (to < 0) {
		to = 0;
	}
	if (to >= MUSIC_TILE_COUNT) {
		to = MUSIC_TILE_COUNT - 1;
	}

	music_tile_id_t tile = rearrange_entries[from].tile;
	if (from < to) {
		for (int i = from; i < to; i++) {
			rearrange_entries[i].tile = rearrange_entries[i + 1].tile;
			rearrange_entries[i].in_use = rearrange_entries[i + 1].in_use;
		}
	} else if (from > to) {
		for (int i = from; i > to; i--) {
			rearrange_entries[i].tile = rearrange_entries[i - 1].tile;
			rearrange_entries[i].in_use = rearrange_entries[i - 1].in_use;
		}
	}
	rearrange_entries[to].tile = tile;
	rearrange_entries[to].in_use = target.in_use;

	rearrange_save_entries();
}

static void rearrange_toggle_entry(int index) {
	if (index < 0 || index >= MUSIC_TILE_COUNT) {
		return;
	}
	// The retired tile has no business being put back on the page: what it
	// showed is Music > Stats now. Tapping its row does nothing, and the row is
	// dimmed to say so (see rearrange_populate()).
	if (!tilelayout_available(rearrange_entries[index].tile)) {
		return;
	}
	int n_in_use = rearrange_count_in_use();
	if (rearrange_entries[index].in_use) {
		if (n_in_use <= 1) {
			return;
		}
		rearrange_drop_target_t target = {.in_use = false, .slot = MUSIC_TILE_COUNT - n_in_use};
		rearrange_drop(index, target);
	} else {
		rearrange_drop_target_t target = {.in_use = true, .slot = n_in_use};
		rearrange_drop(index, target);
	}
}

static void rearrange_row_tap_cb(lv_event_t *e) {
	if (rearrange_drag_row >= 0 || player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	rearrange_toggle_entry(index);
	lv_async_call(rearrange_refresh_async, NULL);
}

static void rearrange_drag_cb(lv_event_t *e) {
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	lv_event_code_t code = lv_event_get_code(e);

	lv_indev_t *indev = lv_indev_active();
	if (!indev) {
		return;
	}
	lv_point_t point;
	lv_indev_get_point(indev, &point);

	if (code == LV_EVENT_PRESSED) {
		lv_area_t row_area;
		lv_obj_get_coords(rearrange_entries[index].row, &row_area);
		rearrange_drag_row = index;
		rearrange_drag_grab_y = point.y - row_area.y1;
		rearrange_drag_moved = false;
	} else if (code == LV_EVENT_PRESSING && rearrange_drag_row == index) {
		if (!rearrange_drag_moved) {
			rearrange_drag_moved = true;
			rearrange_carried_look(index, true);
		}
		rearrange_edge_scroll(point);

		lv_area_t body_area;
		lv_obj_get_coords(rearrange_body, &body_area);
		int y = point.y - body_area.y1 - rearrange_drag_grab_y;
		if (y < 0) {
			y = 0;
		}
		lv_obj_set_y(rearrange_entries[index].row, y);
		rearrange_drop_line_show(rearrange_target_at(point));
		lv_obj_move_foreground(rearrange_entries[index].row);
	} else if ((code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) && rearrange_drag_row == index) {
		lv_obj_set_hidden(rearrange_drop_line, true);
		rearrange_carried_look(index, false);
		bool moved = rearrange_drag_moved;
		if (code == LV_EVENT_RELEASED && moved) {
			rearrange_drop(index, rearrange_target_at(point));
		} else if (code == LV_EVENT_RELEASED && !moved) {
			rearrange_toggle_entry(index);
		}
		rearrange_drag_row = -1;
		rearrange_drag_moved = false;
		lv_async_call(rearrange_refresh_async, NULL);
	}
}

static lv_obj_t *make_rearrange_heading(lv_obj_t *parent, const char *key, int y) {
	lv_obj_t *label = lv_label_create(parent);
	lv_label_set_text(label, tr(key));
	lv_obj_add_style(label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(label, bp_is_tempotec_v1() ? &font_ui_14 : &font_ui_20, 0);
	lv_obj_set_pos(label, 0, y + 4);
	return label;
}

static void build_rearrange_row(int index) {
	rearrange_entry_t *entry = &rearrange_entries[index];

	entry->row = lv_obj_create(rearrange_body);
	lv_obj_set_size(entry->row, lv_pct(100), REARRANGE_ROW_HEIGHT);
	lv_obj_set_pos(entry->row, 0, rearrange_row_y(index));
	lv_obj_add_style(entry->row, &theme_style_card, 0);
	lv_obj_set_style_radius(entry->row, bp_pick(10, 12), 0);
	lv_obj_set_style_border_width(entry->row, 0, 0);
	lv_obj_set_style_shadow_width(entry->row, 0, 0);
	lv_obj_set_style_pad_all(entry->row, 0, 0);
	lv_obj_set_scrollable(entry->row, false);
	lv_obj_set_event_bubble(entry->row, true);
	lv_obj_add_event_cb(entry->row, rearrange_row_tap_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

	const int icon_box = bp_pick(22, 32);
	entry->icon = lv_image_create(entry->row);
	lv_image_set_src(entry->icon, &icon_music2);
	lv_obj_add_style(entry->icon, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(entry->icon, LV_OPA_COVER, 0);
	lv_obj_set_size(entry->icon, icon_box, icon_box);
	theme_icon_fit_scale(entry->icon, &icon_music2, icon_box);
	lv_image_set_inner_align(entry->icon, LV_IMAGE_ALIGN_CENTER);
	lv_obj_align(entry->icon, LV_ALIGN_LEFT_MID, bp_pick(10, 16), 0);

	entry->name = lv_label_create(entry->row);
	lv_obj_add_style(entry->name, &theme_style_text, 0);
	lv_obj_set_style_text_font(entry->name, bp_is_tempotec_v1() ? &font_ui_16 : &font_ui_24, 0);
	lv_obj_align(entry->name, LV_ALIGN_LEFT_MID, bp_pick(38, 60), 0);

	entry->grip = lv_obj_create(entry->row);
	lv_obj_remove_style_all(entry->grip);
	lv_obj_set_size(entry->grip, bp_pick(44, 68), REARRANGE_ROW_HEIGHT);
	lv_obj_align(entry->grip, LV_ALIGN_RIGHT_MID, 0, 0);
	lv_obj_set_scrollable(entry->grip, false);
	lv_obj_set_scroll_chain_ver(entry->grip, false);
	lv_obj_set_scroll_chain_hor(entry->grip, false);
	lv_obj_add_event_cb(entry->grip, rearrange_drag_cb, LV_EVENT_PRESSED, (void *)(intptr_t)index);
	lv_obj_add_event_cb(entry->grip, rearrange_drag_cb, LV_EVENT_PRESSING, (void *)(intptr_t)index);
	lv_obj_add_event_cb(entry->grip, rearrange_drag_cb, LV_EVENT_RELEASED, (void *)(intptr_t)index);
	lv_obj_add_event_cb(entry->grip, rearrange_drag_cb, LV_EVENT_PRESS_LOST, (void *)(intptr_t)index);

	const int grip_box = bp_pick(18, 24);
	lv_obj_t *bars = lv_image_create(entry->grip);
	lv_image_set_src(bars, &icon_grip);
	lv_obj_add_style(bars, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(bars, LV_OPA_COVER, 0);
	lv_obj_set_style_image_opa(bars, LV_OPA_50, 0);
	lv_obj_set_size(bars, grip_box, grip_box);
	theme_icon_fit_scale(bars, &icon_grip, grip_box);
	lv_image_set_inner_align(bars, LV_IMAGE_ALIGN_CENTER);
	lv_obj_center(bars);
}

static void rearrange_loaded_cb(lv_event_t *e) {
	(void)e;
	rearrange_populate();
}

static void rearrange_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (rearrange_drag_row >= 0) {
		rearrange_carried_look(rearrange_drag_row, false);
		rearrange_drag_row = -1;
		rearrange_drag_moved = false;
	}
	if (rearrange_drop_line) {
		lv_obj_set_hidden(rearrange_drop_line, true);
	}
}

static void build_rearrange_page(gui_config_t *cfg) {
	rearrange_screen = lv_obj_create(NULL);
	rearrange_page = settingsrow_page(rearrange_screen, cfg, "musicsettings_rearrange_main_page");
	settingsrow_title_corner_slots(settingsrow_page_title(rearrange_screen), cfg, 0);
	lv_obj_set_style_pad_row(rearrange_page, 0, 0);

	rearrange_body = lv_obj_create(rearrange_page);
	lv_obj_set_width(rearrange_body, lv_pct(100));
	lv_obj_set_style_bg_opa(rearrange_body, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(rearrange_body, 0, 0);
	lv_obj_set_style_shadow_width(rearrange_body, 0, 0);
	lv_obj_set_style_pad_all(rearrange_body, 0, 0);
	lv_obj_set_scrollable(rearrange_body, false);
	lv_obj_set_event_bubble(rearrange_body, true);

	make_rearrange_heading(rearrange_body, "in_use", 0);

	rearrange_in_use_count = lv_label_create(rearrange_body);
	lv_obj_add_style(rearrange_in_use_count, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(rearrange_in_use_count, bp_is_tempotec_v1() ? &font_ui_14 : &font_ui_20, 0);
	lv_obj_align(rearrange_in_use_count, LV_ALIGN_TOP_RIGHT, 0, 4);

	rearrange_others_heading = make_rearrange_heading(rearrange_body, "not_in_use", 0);

	for (int i = 0; i < MUSIC_TILE_COUNT; i++) {
		build_rearrange_row(i);
	}

	rearrange_drop_line = lv_obj_create(rearrange_body);
	lv_obj_set_size(rearrange_drop_line, lv_pct(100), 4);
	lv_obj_set_pos(rearrange_drop_line, 0, 0);
	lv_obj_add_style(rearrange_drop_line, &theme_style_accent_bg, 0);
	lv_obj_set_style_radius(rearrange_drop_line, 2, 0);
	lv_obj_set_style_border_width(rearrange_drop_line, 0, 0);
	lv_obj_set_style_shadow_width(rearrange_drop_line, 0, 0);
	lv_obj_set_scrollable(rearrange_drop_line, false);
	lv_obj_set_hidden(rearrange_drop_line, true);

	rearrange_populate();
	lv_obj_add_event_cb(rearrange_screen, rearrange_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(rearrange_screen, rearrange_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(rearrange_screen);
}

// ---------------------------------------------------------------------------
// Library
//
// How the library's lists are drawn: what an artist opens on, what a row says
// under its title, and which tiles the Music page shows. Inside Display
// options, and also reachable directly from the Music settings page.
// ---------------------------------------------------------------------------

static void build_library_page(gui_config_t *cfg) {
	library_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(library_screen, cfg, "musicsettings_library");
	settingsrow_title_corner_slots(settingsrow_page_title(library_screen), cfg, 0);

	build_rearrange_page(cfg);
	settingsrow_add(container, "musicsettings_rearrange_main_page", NULL, switch_screen_cb, rearrange_screen);

	// On: an artist is a list of their records. Off: a flat list of their
	// tracks, with the grouping button in the corner.
	settingsrow_toggle(container, "musicsettings_album_view", &album_view_switch, album_view_cb);
	option_note(container, "musicsettings_artist_opens_albums_note");
	if (medialist_album_view()) {
		lv_obj_add_state(album_view_switch, LV_STATE_CHECKED);
	}

	// Four covers to a screen instead of rows of names, on the album list and
	// nowhere else. Off by default: the list is how the rest of the player
	// reads, and a grid is a thing to choose.
	settingsrow_toggle(container, "musicsettings_album_grid", &album_grid_switch, album_grid_cb);
	option_note(container, "musicsettings_album_grid_note");
	if (medialist_album_grid()) {
		lv_obj_add_state(album_grid_switch, LV_STATE_CHECKED);
	}

	settingsrow_toggle(container, "musicsettings_browse_covers", &browse_covers_switch, browse_covers_cb);
	option_note(container, "musicsettings_browse_covers_note");
	if (config_get_bool("library", "browse_covers", false)) lv_obj_add_state(browse_covers_switch, LV_STATE_CHECKED);
	settingsrow_toggle(container, "musicsettings_browse_grid", &browse_grid_switch, browse_grid_cb);
	option_note(container, "musicsettings_browse_grid_note");
	if (config_get_bool("library", "browse_grid", false)) lv_obj_add_state(browse_grid_switch, LV_STATE_CHECKED);

	// Who a row is by, under its title, on the lists picked here.
	settingsrow_toggle_pills(container, "musicsettings_show_artist", artist_toggle_cb, &artist_switch, &artist_pills);
	artist_pill[0] = settingsrow_pill(artist_pills, "music_all_tracks", MEDIALIST_ARTIST_TRACKS, artist_pick_cb);
	artist_pill[1] = settingsrow_pill(artist_pills, "albums", MEDIALIST_ARTIST_ALBUMS, artist_pick_cb);
	artist_pill[2] = settingsrow_pill(artist_pills, "music_genres", MEDIALIST_ARTIST_GENRES, artist_pick_cb);
	artist_pill[3] = settingsrow_pill(artist_pills, "music_years", MEDIALIST_ARTIST_YEARS, artist_pick_cb);
	artist_pill[4] = settingsrow_pill(artist_pills, "favourites", MEDIALIST_ARTIST_FAVOURITES, artist_pick_cb);
	artist_pill[5] = settingsrow_pill(artist_pills, "playlists", MEDIALIST_ARTIST_PLAYLISTS, artist_pick_cb);
	artist_pill[6] = settingsrow_pill(artist_pills, "music_most_played", MEDIALIST_ARTIST_MOST_PLAYED, artist_pick_cb);
	option_note(container, "musicsettings_show_artist_note");
	artist_refresh();
	theme_register_refresh(artist_refresh);

	settingsrow_toggle(container, "musicsettings_playlists_first", &playlists_first_switch, playlists_first_cb);
	option_note(container, "musicsettings_playlists_first_note");
	if (musicsettings_playlists_first()) {
		lv_obj_add_state(playlists_first_switch, LV_STATE_CHECKED);
	}

	// Duplicate protection: what happens when a track already in the playlist is added again
	duplicate_pills = NULL;
	settingsrow_pills(container, "playlist_duplicate_mode", &duplicate_pills);
	duplicate_ask_pill = settingsrow_pill(duplicate_pills, "playlist_duplicate_ask", PLAYLISTS_DUPLICATE_ASK, duplicate_pick_cb);
	duplicate_skip_pill = settingsrow_pill(duplicate_pills, "playlist_duplicate_skip", PLAYLISTS_DUPLICATE_SKIP, duplicate_pick_cb);
	duplicate_allow_pill = settingsrow_pill(duplicate_pills, "playlist_duplicate_allow", PLAYLISTS_DUPLICATE_ALLOW, duplicate_pick_cb);
	option_note(container, "playlist_duplicate_mode_note");
	duplicate_refresh();
	theme_register_refresh(duplicate_refresh);

	// A small mark under a track's title saying what the file is. It comes from
	// what the scan wrote down, so a library indexed by an older build wears no
	// badges until it is scanned again.
	settingsrow_toggle(container, "audio_quality", &quality_badges_switch, quality_badges_cb);
	option_note(container, "musicsettings_shows_the_tracks_audio_quality_wi");
	if (medialist_quality_badges()) {
		lv_obj_add_state(quality_badges_switch, LV_STATE_CHECKED);
	}

	// Deleting tracks from the card: from a library selection or the now-playing
	// menu. Off by default, because it is the one thing the player can do that
	// cannot be undone.
	settingsrow_toggle(container, "musicsettings_allow_delete", &allow_delete_switch, allow_delete_cb);
	option_note(container, "musicsettings_allow_delete_note");
	if (musicsettings_allow_delete()) {
		lv_obj_add_state(allow_delete_switch, LV_STATE_CHECKED);
	}

	switcher_attach_back_gesture(library_screen);
}

static void build_display_page(gui_config_t *cfg) {
	display_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(display_screen, cfg, "musicsettings_display_options");
	settingsrow_title_corner_slots(settingsrow_page_title(display_screen), cfg, 0);

	build_library_page(cfg);
	settingsrow_add(container, "musicsettings_library", NULL, switch_screen_cb, library_screen);

	// Whose name goes under the title on the now-playing page, in the control
	// centre and on the screensaver: the album's artist, as the record is
	// filed, or the track's own. Off by default -- see metadata_shown_artist().
	settingsrow_toggle(container, "musicsettings_track_artist", &track_artist_switch, track_artist_cb);
	option_note(container, "musicsettings_track_artist_note");
	if (metadata_track_artist()) {
		lv_obj_add_state(track_artist_switch, LV_STATE_CHECKED);
	}

	// The library lists open on what is playing: the track in All tracks, what
	// it belongs to in the others.
	settingsrow_toggle(container, "musicsettings_go_to_current", &go_to_current_switch, go_to_current_cb);
	option_note(container, "musicsettings_go_to_current_note");
	if (medialist_go_to_current()) {
		lv_obj_add_state(go_to_current_switch, LV_STATE_CHECKED);
	}

	// The album carousel. Off by default: it is a second way into the records,
	// not a replacement for the list, and the covers it draws are decoded at a
	// size the lists never ask for -- so switching it on fills the thumbnail
	// database with rather bigger pictures the first time it is flicked through.
	if (addons_enabled("coverflow")) {
		settingsrow_toggle(container, "cover_flow", &coverflow_switch, coverflow_cb);
		option_note(container, "cover_flow_note");
		if (coverflow_enabled()) {
			lv_obj_add_state(coverflow_switch, LV_STATE_CHECKED);
		}
	}

	// How the now-playing page is arranged.
	lv_obj_t *layout_pills = NULL;
	settingsrow_pills(container, "musicsettings_player_layout", &layout_pills);
	layout_standard_pill =
		settingsrow_pill(layout_pills, "musicsettings_layout_standard", PLAYER_LAYOUT_STANDARD, layout_pick_cb);
	layout_alternative_pill =
		settingsrow_pill(layout_pills, "musicsettings_layout_alternative", PLAYER_LAYOUT_ALTERNATIVE, layout_pick_cb);
	layout_studio_pill =
		settingsrow_pill(layout_pills, "musicsettings_layout_studio", PLAYER_LAYOUT_STUDIO, layout_pick_cb);
	layout_immersive_pill =
		settingsrow_pill(layout_pills, "musicsettings_layout_immersive", PLAYER_LAYOUT_IMMERSIVE, layout_pick_cb);
	layout_poster_pill =
		settingsrow_pill(layout_pills, "musicsettings_layout_poster", PLAYER_LAYOUT_POSTER, layout_pick_cb);
	// Album Art Max is offered where it was measured: the 240x320 V1 panel.
	// On the wide boards the pill is not built at all, rather than built and
	// quietly ignored -- a layout that does nothing when chosen reads as a
	// broken page, not as a limitation.
	if (bp_is_tempotec_v1()) {
		layout_vinyl_pill = settingsrow_pill(layout_pills, "musicsettings_layout_vinyl",
											 PLAYER_LAYOUT_VINYL, layout_pick_cb);
		layout_sticker_pill = settingsrow_pill(layout_pills, "musicsettings_layout_sticker",
											   PLAYER_LAYOUT_STICKER, layout_pick_cb);
		layout_aam_pill = settingsrow_pill(layout_pills, "musicsettings_layout_aam",
										   PLAYER_LAYOUT_ALBUM_ART_MAX, layout_pick_cb);
	}

	layout_refresh();
	theme_register_refresh(layout_refresh);

	if (bp_is_tempotec_v1()) {
		lv_obj_t *status_switch;
		settingsrow_toggle(container, "musicsettings_player_status_bar", &status_switch, player_status_bar_cb);
		lv_obj_set_state(status_switch, LV_STATE_CHECKED, player_status_bar_get());
		lv_obj_t *color_switch;
		settingsrow_toggle(container, "musicsettings_player_status_color", &color_switch, player_status_color_cb);
		lv_obj_set_state(color_switch, LV_STATE_CHECKED, player_status_color_get());
		lv_obj_t *aam_blur_switch;
		settingsrow_toggle(container, "musicsettings_aam_blur", &aam_blur_switch, player_aam_blur_cb);
		lv_obj_set_state(aam_blur_switch, LV_STATE_CHECKED, player_aam_blur_get());
	}

	// The position belongs to the selected arrangement, not all of them.
	lv_obj_t *hires_row = NULL;
	hires_card = settingsrow_pills(container, "musicsettings_hires_badge", &hires_row);
	hires_pills[PLAYER_HIRES_OFF] = settingsrow_pill(hires_row, "musicsettings_hires_off", PLAYER_HIRES_OFF, hires_pick_cb);
	hires_pills[PLAYER_HIRES_RIGHT] = settingsrow_pill(hires_row, "musicsettings_hires_right", PLAYER_HIRES_RIGHT, hires_pick_cb);
	hires_pills[PLAYER_HIRES_LEFT] = settingsrow_pill(hires_row, "musicsettings_hires_left", PLAYER_HIRES_LEFT, hires_pick_cb);
	option_note(hires_card, "musicsettings_hires_note");
	// The design is global, unlike the corner/visibility pills above. Keep it
	// in the same card so Album Art Max hides the whole badge section together.
	lv_obj_t *hires_style_row = NULL;
	lv_obj_t *hires_style_group = settingsrow_pills_group(hires_card, "musicsettings_hires_style", &hires_style_row);
	hires_style_pills[HIRESBADGE_TWO_LINE] = settingsrow_pill(hires_style_row, "musicsettings_hires_two_line", HIRESBADGE_TWO_LINE, hires_style_pick_cb);
	hires_style_pills[HIRESBADGE_ONE_LINE] = settingsrow_pill(hires_style_row, "musicsettings_hires_one_line", HIRESBADGE_ONE_LINE, hires_style_pick_cb);
	hires_style_pills[HIRESBADGE_INITIALS] = settingsrow_pill_text(hires_style_row, "HR", HIRESBADGE_INITIALS, hires_style_pick_cb);
	hires_style_pills[HIRESBADGE_LOGO] = settingsrow_pill(hires_style_row, "musicsettings_hires_logo", HIRESBADGE_LOGO, hires_style_pick_cb);
	option_note(hires_style_group, "musicsettings_hires_style_note");
	hires_refresh();
	theme_register_refresh(hires_refresh);

	// Inset sleeves can be square, softly rounded, or circular like a record.
	lv_obj_t *art_pills = NULL;
	settingsrow_pills(container, "musicsettings_art_shape", &art_pills);
	art_shape_pills[PLAYER_ART_ROUNDED] = settingsrow_pill(art_pills, "musicsettings_art_rounded", PLAYER_ART_ROUNDED, art_shape_pick_cb);
	art_shape_pills[PLAYER_ART_SQUARE] = settingsrow_pill(art_pills, "musicsettings_art_square", PLAYER_ART_SQUARE, art_shape_pick_cb);
	art_shape_pills[PLAYER_ART_VINYL] = settingsrow_pill(art_pills, "musicsettings_art_vinyl", PLAYER_ART_VINYL, art_shape_pick_cb);
	option_note(container, "musicsettings_art_shape_note");
	art_shape_refresh();
	theme_register_refresh(art_shape_refresh);

	// Standard keeps its format line; custom layouts can show the tagged year.
	lv_obj_t *recording_year_switch;
	settingsrow_toggle(container, "musicsettings_recording_year", &recording_year_switch, recording_year_cb);
	option_note(container, "musicsettings_recording_year_note");
	lv_obj_set_state(recording_year_switch, LV_STATE_CHECKED, player_recording_year_get());

	// Album Art Max's own sub-setting. Under the pills and not on its own page:
	// it is one arrangement's business, and there is nothing else to say. It is
	// shown only while that arrangement is the one chosen -- the pills above
	// already say so, and an arrangement's own switch standing under five
	// others it does not apply to reads as a sixth layout.
	if (bp_is_tempotec_v1()) {
		aam_leftie_row = settingsrow_toggle(container, "musicsettings_aam_leftie", &aam_leftie_switch, aam_leftie_cb);
		aam_leftie_note = option_note(container, "musicsettings_aam_leftie_note");
		lv_obj_set_state(aam_leftie_switch, LV_STATE_CHECKED, player_aam_leftie_get());
		aam_leftie_show(); // the row was not there when layout_refresh() last ran
	}

	// Said here rather than left to be discovered: the Waveform arrangement is
	// built out of a file on the card -- the shape of the track, the sleeve it
	// takes its colour from, the tags in the pill -- so a radio station, a
	// stream from a phone and an audiobook all get the standard one whatever
	// this says. Studio asks for less and takes all of them.
	option_note(container, "musicsettings_local_only_note");

	// The sleeve's main colour on the play button and the played part of the
	// progress bar, whatever arrangement is up. It costs nothing to keep: the
	// colour is already worked out from the artwork the page decoded, so an
	// on switch is two repaints a track and an off one is the page as it was.
	settingsrow_toggle(container, "musicsettings_cover_tint", &cover_tint_switch, cover_tint_cb);
	option_note(container, "musicsettings_cover_tint_note");
	if (player_cover_tint_get()) {
		lv_obj_add_state(cover_tint_switch, LV_STATE_CHECKED);
	}

	// The play/pause button on a disc instead of a bare glyph, the way the
	// original player drew it. A look and nothing more: it moves nothing, takes
	// the same room as the button it replaces, and follows the cover tint's
	// colour when that is on.
	settingsrow_toggle(container, "musicsettings_legacy_play", &legacy_play_switch, legacy_play_cb);
	option_note(container, "musicsettings_legacy_play_note");
	lv_obj_set_state(legacy_play_switch, LV_STATE_CHECKED, player_legacy_play_get());

	// Whether a start with a remembered track lands on the now-playing page
	// rather than on the home screen. Read once, at startup (main.c).
	settingsrow_toggle(container, "musicsettings_nowplaying_at_boot", &nowplaying_at_boot_switch,
					   nowplaying_at_boot_cb);
	option_note(container, "musicsettings_nowplaying_at_boot_note");
	if (config_get_bool("music", "nowplaying_at_boot", false)) {
		lv_obj_add_state(nowplaying_at_boot_switch, LV_STATE_CHECKED);
	}

	switcher_attach_back_gesture(display_screen);
}

static lv_obj_t *endless_shuffle_switch;
static lv_obj_t *mono_switch;

static void mono_cb(lv_event_t *e) {
	(void)e;
	mono_set_enabled(lv_obj_has_state(mono_switch, LV_STATE_CHECKED));
}

static void endless_shuffle_cb(lv_event_t *e) {
	(void)e;
	config_set_bool("player", "endless_shuffle", lv_obj_has_state(endless_shuffle_switch, LV_STATE_CHECKED));
	config_save();
}

// The sleep timer for music, which is the card, Tidal and Qobuz: one transport,
// one timer. Books and podcasts have their own, on their own pages, because the
// stretch that suits one is not the one that suits another.
static settingsrow_duration_t sleep_row;

static void sleep_refresh(void) {
	settingsrow_duration_expanded(&sleep_row, sleeptimer_enabled(SLEEPTIMER_MUSIC));
	settingsrow_duration_repaint(&sleep_row);
}

static void sleep_toggle_cb(lv_event_t *e) {
	(void)e;
	sleeptimer_set_enabled(SLEEPTIMER_MUSIC, lv_obj_has_state(sleep_row.toggle, LV_STATE_CHECKED));
	sleep_refresh();
}

static void sleep_wheel_cb(lv_event_t *e) {
	(void)e;
	sleeptimer_set_minutes(SLEEPTIMER_MUSIC, settingsrow_duration_minutes(&sleep_row));
}

// The control centre switches the same timer from outside this page, so the
// switch and the wheels are read again every time the page comes up.
static void playback_loaded_cb(lv_event_t *e) {
	(void)e;
	settingsrow_duration_set_minutes(&sleep_row, sleeptimer_minutes(SLEEPTIMER_MUSIC));
	sleep_refresh();
	// ReplayGain, Sound Check and mono stay in step with the control centre.
	normalization_refresh_ui();
	if (mono_switch) {
		if (mono_get_enabled()) {
			lv_obj_add_state(mono_switch, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(mono_switch, LV_STATE_CHECKED);
		}
	}
}

static void build_playback_page(gui_config_t *cfg) {
	playback_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(playback_screen, cfg, "musicsettings_playback_options");
	// No corner buttons on this page, so the heading can have the width the
	// default reserves for one -- "Opzioni di riproduzione" does not fit without
	// it.
	settingsrow_title_corner_slots(settingsrow_page_title(playback_screen), cfg, 0);

	// No gaps between tracks. Underneath it is a PCM that stays open (see
	// audio.h): it works only for music on the card, and only between tracks of
	// the same format.
	// The engine's state and not the file's: with nothing saved the engine
	// starts with gapless off (see main.c), and the switch has to say so.
	settingsrow_toggle(container, "musicsettings_gapless_playback", &gapless_switch, gapless_toggle_cb);
	if (musicsettings_gapless_enabled()) {
		lv_obj_add_state(gapless_switch, LV_STATE_CHECKED);
	}

	// The A-B loop row in the now-playing menu, on by default. The loop is
	// armed by marking its two points rather than by a global mode, so this
	// switch is about the menu: off, the row that reaches it is not built.
	settingsrow_toggle(container, "musicsettings_ab_loop", &ab_loop_switch, ab_loop_toggle_cb);
	option_note(container, "musicsettings_ab_loop_note");
	if (musicsettings_ab_loop_enabled()) {
		lv_obj_add_state(ab_loop_switch, LV_STATE_CHECKED);
	}

	// ReplayGain: off, corrected per track, corrected per album or corrected per track when shuffled.
	rg_card = settingsrow_toggle_pills(container, "musicsettings_replay_gain", rg_toggle_cb, &rg_switch, &rg_pills);
	rg_track_pill = settingsrow_pill(rg_pills, "track", REPLAYGAIN_TRACK, rg_pick_cb);
	rg_album_pill = settingsrow_pill(rg_pills, "albums", REPLAYGAIN_ALBUM, rg_pick_cb);
	rg_track_when_shuffled_pill = settingsrow_pill(rg_pills, "track_when_shuffled", REPLAYGAIN_TRACK_WHEN_SHUFFLED, rg_pick_cb);
	rg_refresh();

	// Apple Sound Check (`iTunNORM` on M4A and AIFF/AIFF-C), mutually exclusive with ReplayGain.
	sc_card = settingsrow_toggle_pills(container, "musicsettings_sound_check", sc_toggle_cb, &sc_switch, &sc_pills);
	sc_adaptive_pill = settingsrow_pill(sc_pills, "soundcheck_adaptive", SOUNDCHECK_ADAPTIVE, sc_pick_cb);
	sc_consistent_pill = settingsrow_pill(sc_pills, "soundcheck_consistent", SOUNDCHECK_CONSISTENT, sc_pick_cb);
	sc_refresh();
	option_note(container, "musicsettings_sound_check_note");

	// The fade at the two ends of a track: a page of its own because it carries
	// a length as well as a switch.
	build_fade_page(cfg);
	fade_row = settingsrow_add(container, "musicsettings_fade_crossfade", NULL, switch_screen_cb, fade_screen);

	// Both channels as one, for a single earbud or one ear.
	if (addons_enabled("mono")) {
		settingsrow_toggle(container, "musicsettings_mono_audio", &mono_switch, mono_cb);
		if (mono_get_enabled()) {
			lv_obj_add_state(mono_switch, LV_STATE_CHECKED);
		}
	}

	// Which of the two shuffles "Play in random order" starts. The mode button
	// on the player still reaches both by hand; this only decides what that one
	// action means. Off by default, so the action stays the plain shuffle: once
	// through the list and stop.
	settingsrow_toggle(container, "musicsettings_continuous_shuffle", &endless_shuffle_switch, endless_shuffle_cb);
	option_note(container, "musicsettings_shuffle_note");
	if (musicsettings_endless_shuffle()) {
		lv_obj_add_state(endless_shuffle_switch, LV_STATE_CHECKED);
	}

	// The sleep timer, directly under it, with its two wheels revealed by the
	// switch the way the screensaver's two pills are.
	settingsrow_toggle_duration(container, "sleep_timer", sleep_toggle_cb, sleep_wheel_cb, &sleep_row);
	settingsrow_duration_set_minutes(&sleep_row, sleeptimer_minutes(SLEEPTIMER_MUSIC));
	sleep_refresh();
	theme_register_refresh(sleep_refresh);
	lv_obj_add_event_cb(playback_screen, playback_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	// And again whenever the control centre switches something while the page
	// is the one under it.
	lv_obj_add_event_cb(playback_screen, playback_loaded_cb, LV_EVENT_REFRESH, NULL);

	// One record into the next, instead of the queue simply running out.
	settingsrow_toggle(container, "musicsettings_play_albums_back_to_back", &album_chain_switch, album_chain_cb);
	// What "back to back" means here, since the answer is not obvious: the next
	// record is the next one in the album list, and the repeat setting does not
	// get to send the same one round again.
	option_note(container, "musicsettings_album_chaining_note");
	if (device_state_album_chaining()) {
		lv_obj_add_state(album_chain_switch, LV_STATE_CHECKED);
	}

	// The same for a folder started from the browser. The order it walks in is
	// worth spelling out, because it is chosen and not obvious.
	settingsrow_toggle(container, "musicsettings_play_by_folder", &folder_chain_switch, folder_chain_cb);
	option_note(container, "musicsettings_folder_chaining_note");
	if (device_state_folder_chaining()) {
		lv_obj_add_state(folder_chain_switch, LV_STATE_CHECKED);
	}

	// What survives the power switch: the loaded track and the volume level.
	settingsrow_toggle(container, "musicsettings_remember_track", &remember_track_switch, remember_track_cb);
	if (config_get_int("player", "remember_track", 0)) {
		lv_obj_add_state(remember_track_switch, LV_STATE_CHECKED);
	}
	settingsrow_toggle(container, "musicsettings_remember_volume", &remember_volume_switch, remember_volume_cb);
	if (config_get_int("player", "remember_volume", 0)) {
		lv_obj_add_state(remember_volume_switch, LV_STATE_CHECKED);
	}

	switcher_attach_back_gesture(playback_screen);
}

static void musicsettings_loaded_cb(lv_event_t *e) {
	(void)e;
	normalization_refresh_ui();
}

// Every destination in the Music settings menu gets a persistent, theme-accent
// glyph, so the section markers remain visible in Dark and Light too.
static lv_obj_t *musicsettings_section_row(lv_obj_t *container, const char *name, lv_obj_t *screen,
											   const lv_image_dsc_t *icon) {
	lv_obj_t *row = settingsrow_add(container, name, NULL, switch_screen_cb, screen);
	settingsrow_add_accent_icon(row, icon);
	return row;
}

void musicsettings_init(gui_config_t *cfg) {
	lv_obj_t *container = settingsrow_page(musicsettings_screen, cfg, "music");

	// The pages of behaviour first: how the index is built, what playback does
	// around a track, how the lists look, and Last.fm, which only reports what
	// was played. Then the sound, from the widest tool to the narrowest, and the
	// DAC's own switches at the end.
	artistexceptions_init(cfg, organize_touched);
	build_scan_page(cfg);
	musicsettings_section_row(container, "musicsettings_scan_options", scan_screen, &icon_library_checking);

	build_playback_page(cfg);
	musicsettings_section_row(container, "musicsettings_playback_options", playback_screen, &icon_play_status);

	build_display_page(cfg);
	musicsettings_section_row(container, "musicsettings_display_options", display_screen, &icon_monitor);
	musicsettings_section_row(container, "musicsettings_library", library_screen, &icon_list_music);

	if (addons_enabled("lastfm")) {
		lastfmsettings_init(cfg);
		musicsettings_section_row(container, "lastfm", lastfmsettings_screen(), &icon_music2);
	}

	if (addons_enabled("listenbrainz")) {
		listenbrainzsettings_init(cfg);
		musicsettings_section_row(container, "listenbrainz", listenbrainzsettings_screen(), &icon_sort_played);
	}

	if (addons_enabled("eq")) {
		build_eq_page(cfg);
		eq_row = musicsettings_section_row(container, "equaliser", eq_screen, &icon_equalizer);
	}

	// PEQ right below: the same thing said more precisely, so whoever comes
	// looking for the equaliser finds the slider one first and the parametric
	// one next to it.
	if (addons_enabled("peq")) {
		peqpage_init(cfg);
		peq_row = musicsettings_section_row(container, "peq", peqpage_screen(), &icon_peq_quick);
	}

	if (addons_enabled("mseb")) {
		build_mseb_page(cfg);
		mseb_row = musicsettings_section_row(container, "mseb", mseb_screen, &icon_mseb);
	}

	if (addons_enabled("soundfield")) {
		build_soundfield_page(cfg);
		soundfield_row = musicsettings_section_row(container, "musicsettings_soundfield", soundfield_screen,
												   &icon_soundfield_quick);
	}

	// Crossfeed sits next to soundfield because they are relatives: one widens
	// the stereo image, the other pulls it back inside the head. Anyone looking
	// for one wants to see the other.
	if (addons_enabled("spatial")) {
		build_spatial_page(cfg);
		spatial_row = musicsettings_section_row(container, "musicsettings_spatial", spatial_screen,
												&icon_soundfield_quick);
	}

	if (addons_enabled("crossfeed")) {
		build_crossfeed_page(cfg);
		crossfeed_row = musicsettings_section_row(container, "musicsettings_crossfeed", crossfeed_screen,
												  &icon_crossfeed_quick);
	}

	if (addons_enabled("channel_balance")) {
		build_balance_page(cfg);
		balance_row = musicsettings_section_row(container, "musicsettings_channel_balance", balance_screen,
												 &icon_lineout);
	}

	if (addons_enabled("volume_limit")) {
		build_volume_limit_page(cfg);
		vlimit_row = musicsettings_section_row(container, "musicsettings_volume_limit", vlimit_screen,
											   &icon_volume_low);
	}

	// The gain step: off = low gain (the stock default), on = +6 dB.
	lv_obj_t *gain_row = settingsrow_toggle(container, "musicsettings_high_gain", &gain_switch, gain_toggle_cb);
	settingsrow_add_accent_icon(gain_row, &icon_high_gain);
	if (config_get_int("audio", "high_gain", 0)) {
		lv_obj_add_state(gain_switch, LV_STATE_CHECKED);
	}

	// How loud DSD comes out. The DAC is the only thing that plays it here, so
	// this is the only place its level can be touched at all.
	//
	// What was chosen last time is loaded before the row rather than with the
	// other settings at the end of this function: the row paints itself from
	// what the audio side holds, so a load after it would leave the switch off
	// with the compensation on.
	alsa_set_dsd_gain_index((int)config_get_int("audio", "dsd_gain", 0));
	lv_obj_t *dsd_gain_card = settingsrow_toggle_pills(container, "musicsettings_dsd_gain", dsd_gain_toggle_cb,
													 &dsd_gain_switch, &dsd_gain_pills);
	settingsrow_toggle_pills_add_accent_icon(dsd_gain_card, &icon_quality_dsd);
	for (int i = 0; i < DSD_GAIN_MAX_DB; i++) {
		char text[16];
		snprintf(text, sizeof(text), "+%d dB", i + 1);
		dsd_gain_pill[i] = settingsrow_pill_text(dsd_gain_pills, text, i + 1, dsd_gain_pick_cb);
	}
	dsd_gain_refresh();

	build_filter_page(cfg);
	musicsettings_section_row(container, "musicsettings_filters", dacfilter_screen, &icon_audio_waveform);

	// Non-oversampling off and dynamic-range enhancement on by default, like the
	// stock player. The R1's CS43131 driver has neither: no rows there, and
	// alsa-controls.c keeps both off.
	if (!alsa_board_is_cs43131()) {
		lv_obj_t *nos_row = settingsrow_toggle(container, "musicsettings_nos", &nos_switch, nos_toggle_cb);
		settingsrow_add_accent_icon(nos_row, &icon_nos);
		if (config_get_int("audio", "dac_nos", 0)) {
			lv_obj_add_state(nos_switch, LV_STATE_CHECKED);
		}

		lv_obj_t *dre_row = settingsrow_toggle(container, "musicsettings_dac_dre", &dre_switch, dre_toggle_cb);
		settingsrow_add_accent_icon(dre_row, &icon_replaygain_quick);
		if (config_get_int("audio", "dac_dre", 1)) {
			lv_obj_add_state(dre_switch, LV_STATE_CHECKED);
		}
	}

	theme_register_refresh(normalization_refresh_ui);
	theme_register_refresh(fade_refresh_labels);
	theme_register_refresh(dsd_gain_refresh);
	lv_obj_add_event_cb(musicsettings_screen, musicsettings_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);

	// What was chosen last time becomes effective at boot. audio_init has
	// already written a volume by this point, so the gain is re-applied here to
	// keep the two consistent.
	fade_apply_setting();

	set_dac_filter((int)config_get_int("audio", "dac_filter", 0));
	set_dac_dre((int)config_get_int("audio", "dac_dre", 1));
	set_dac_nos((int)config_get_int("audio", "dac_nos", 0));
	set_high_gain((int)config_get_int("audio", "high_gain", 0));


	lv_obj_add_event_cb(musicsettings_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	// The parametric equaliser's chevron, which no setter on this page repaints,
	// follows the control centre's button while the page is under it.
	lv_obj_add_event_cb(musicsettings_screen, screen_loaded_cb, LV_EVENT_REFRESH, NULL);
}
