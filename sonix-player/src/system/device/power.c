/*
 * This file is largely LLM-written, be warned
 */

#include "power.h"
#include "backlight.h"
#ifdef HOST_WEB_EMU
#include "webemu.h"
#endif

// LVGL 9.2 made lv_timer_t opaque. There is a lv_timer_set_period() but no
// getter, and both places here have to read the period before changing it.
#include "lvgl/src/misc/lv_timer_private.h"

#include "src/system/audio/waveform.h"
#include "src/system/device/ota.h"
#include "src/gui/library/browser.h"
#include "src/gui/settings/screensaver.h"
#include "src/gui/video/videoplayer_ui.h"
#include "src/system/device/system.h"
#include "src/system/core/panel.h"

#include <dirent.h>
#include <sys/reboot.h>
#include <sys/stat.h>

#include "src/system/audio/alsa-controls.h"
#include "src/system/audio/audio.h"
#include "src/system/audio/powersound.h"
#include "src/system/audio/headset.h"
#include "src/system/audio/tapepads.h"
#include "src/system/audio/taperecorder.h"
#include "src/system/library/audiobookdb.h"
#include "src/system/device/clock.h"
#include "src/system/pet/petwatch.h"
#include "src/system/playback/device_state.h"
#include "src/system/remote/dlna.h"
#include "src/system/remote/sonixlink.h"
#include "src/system/streaming/qobuzcache.h"
#include "src/system/streaming/qobuzdl.h"
#include "src/system/streaming/audiobookshelfdl.h"
#include "src/system/streaming/audiobookshelfstream.h"
#include "src/system/streaming/subsonicstream.h"
#include "src/system/streaming/subsonicdl.h"
#include "src/system/streaming/podcastcache.h"
#include "src/system/streaming/podcastdl.h"
#include "src/system/streaming/jellyfin.h"
#include "src/system/streaming/jellyfincache.h"
#include "src/gui/streaming/jellyfinpage.h"
#include "src/system/streaming/soundcloud.h"
#include "src/system/streaming/soundcloudcache.h"
#include "src/gui/streaming/soundcloudpage.h"
#include "src/system/streaming/tidalcache.h"
#include "src/system/device/adb.h"
#include "src/system/library/library.h"
#include "src/system/remote/airplay.h"
#include "src/system/streaming/radio.h"
#include "src/system/net/wifi.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/streaming/networkmusic.h"
#include "src/system/lastfm/lastfm.h"
#include "src/system/listenbrainz/listenbrainz.h"
#include "src/system/bluetooth/bluetooth.h"
#include "src/system/bluetooth/btafh.h"
#include "src/system/bluetooth/btreceiver.h"
#include "src/system/core/config.h"
#include "src/system/core/logging.h"
#include "src/system/device/usb.h"
#include "src/system/audio/usbdac.h"
#include "src/system/audio/usbaudio.h"
#include "src/system/audio/usbhostmode.h"
#include "src/system/audio/usbhostprobe.h"
#include "src/system/gearboy/gearboy.h"
#include "src/system/device/led.h"
#include "src/system/device/sysinfo.h"
#include "src/system/device/axpcharge.h"
#include "src/system/device/batteryguard.h"
#include "src/system/device/batteryhistory.h"
#include "src/system/device/chargelimit.h"
#include "src/system/device/chargemode.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/topbar.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// How often the power state machine polls. Kept short so a power-button press
// feels responsive; the work done per tick is trivial.
#define POWER_TICK_MS 250

// How long ago a marker was stamped, from the tick the caller is working with.
//
// A mark can be a fraction ahead of `now`: the tick reads lv_tick_get() once at
// the top and carries that value through, while power_screen_off() -- called
// from inside the very same tick -- stamps its markers with a fresh
// lv_tick_get(). A plain unsigned `now - mark` would then read as forty-nine
// days rather than as minus one, so the difference is taken signed and clamped
// at zero.
static uint32_t since(uint32_t mark, uint32_t now) {
	int32_t elapsed = (int32_t)(now - mark);
	return elapsed > 0 ? (uint32_t)elapsed : 0;
}

// The dimmest level offered on the slider. Zero would be accepted by the
// backlight driver and put the PWM out, but it would leave a black screen on a
// fully powered panel: turning the screen off is the blank node's job.
#define BRIGHTNESS_MIN 1

// The two blank levels written to the framebuffer node, spelled out here
// rather than pulled in from linux/fb.h so the host build compiles unchanged.
#define FB_BLANK_UNBLANK 0
#define FB_BLANK_POWERDOWN 4

// Never treat a backlight level below this as a valid "on" level. Guards against
// adopting a leftover dim value -- e.g. a previous run that exited with the
// screen off left the panel at BRIGHTNESS_MIN -- which would make "screen on"
// come back essentially black (backlight technically on, but too dim to see).
#define BRIGHTNESS_ON_FLOOR 20

// The level the backlight is put at for the whole of a wake -- from before the
// unblank, across the panel's own init, until the frame pushed afterwards has
// been scanned out: a true zero.
//
// Zero and not BRIGHTNESS_MIN, although the floor exists so that no *user*
// chooses a level too dim to see. The floor is a level the panel is *looked at
// through*; this one is a level it is never seen at, and a white reset frame
// at the floor's five percent is still a white frame -- which is the flash. Nor
// is a zero the risk a stopped PWM pin is sometimes said to be: the blank the
// driver already performs on this board puts the PWM at zero with the panel
// unpowered behind it, and the screen stays dark for as long as the screen is
// off. A zeroed PWM is therefore demonstrably dark here. Overridable as
// [screen] wake_hold_level in device_config.ini; 1 restores the old
// floor-level hold.
#define WAKE_HOLD_LEVEL_DEFAULT 0

// The wake of this panel, and what the white flash was.
//
// The panel is an SLCD: its glass shows the contents of its own memory, and a
// reset leaves that memory white. Writing 0 to the blank node resets and
// re-initialises the panel and re-arms the controller's scan-out, but the
// write returns before the panel's own init sequence has finished -- sleep-out
// style panels want up to 120 ms of it -- and a frame pushed before the panel
// is listening is simply lost. So a frame that is only painted into the
// framebuffer *before* the unblank leaves the controller nothing to carry to
// the glass: the panel keeps its reset white until something unrelated (the
// clock, a keypress) next happens to paint, and the backlight comes up over
// that white. No amount of holding the backlight down covers a glass that is
// still white when it is released, which is why the longer and longer holds of
// the first attempts did not fix it.
//
// Three things therefore have to hold, in this order (see power_screen_on):
//
//   1. the backlight is at a true zero from before the unblank until the frame
//      has reached the glass (WAKE_HOLD_LEVEL). Nothing is visible while the
//      panel is white, whatever the kernel does on the way through;
//   2. the panel's own init is waited out, still dark, before a frame is
//      pushed to it. Allow the documented 120 ms plus a short margin, so the
//      frame is drawn once, after the panel is ready;
//   3. the hold spans that frame, ending only once the controller has scanned
//      two whole frames out to the panel (FBIO_WAITFORVSYNC, see
//      display_wait_vsync) or the fallback has run out. The hold level is
//      re-asserted every WAKE_HOLD_STEP_MS in case unblank restores its own
//      backlight level along the way.
//
// The vsync answer is only believed when it cost what two scan-outs cost: some
// fb drivers return from FBIO_WAITFORVSYNC at once (or error out only on the
// second call), and counting that as having watched two frames ends the hold
// while the panel is still coming up. A too-fast answer falls through to the
// same long wait as no answer at all. The fallback is short because the panel
// has had its settle and the fresh frame by then -- it stands in for the two
// scan-outs, not for the wake.
#define WAKE_PANEL_SETTLE_MS 120
#define WAKE_PANEL_MARGIN_MS 60
// Two credible vsync waits already prove that the freshly drawn frame has
// reached the panel. Keep a short minimum total hold around that check, but
// avoid the old 90 ms minimum on the normal page-flipping path; unsupported or
// untrusted vsync still gets the longer fallback below.
#define WAKE_HOLD_MIN_MS 50
#define WAKE_HOLD_FALLBACK_MS 150
#define WAKE_HOLD_STEP_MS 15
#define WAKE_VSYNC_FRAMES 2
// Faster than two frames could physically be scanned out: a vsync wait that
// returns within this time was not waiting on any frame.
#define WAKE_VSYNC_PLAUSIBLE_MS 25

// Bluetooth. A firmware whose /etc/init.d/S80_bt_init has not been replaced
// still powers the chip up at every boot -- rfkill on, patchram, bluetoothd,
// bluealsa -- whether anything uses it or not. Putting it back down is
// bluetooth.c's job and not a script's: the firmware's bt_suspend ends with
// `killall dbus-daemon` and would take the bus with it.

// Smooth dim: step size and per-step delay when ramping the backlight down.
// ~17 steps * 12ms ~= 200ms for a full 100->1 fade.
#define FADE_STEP 6
#define FADE_STEP_DELAY_US 12000

// --- Module state (owned by the LVGL/main thread unless noted) ---
static power_config_t g_cfg;
static lv_display_t *g_disp;
static lv_timer_t *g_refr_timer; // display refresh timer, paused while screen is off
static long g_max_brightness = -1;
static long g_wake_hold_level = WAKE_HOLD_LEVEL_DEFAULT; // what a wake holds the backlight at
static lv_timer_t *g_power_timer;
static bool g_screen_on = true;
static uint32_t g_screen_off_at; // lv_tick when the panel last went dark

// Whether the panel is blanked, which is not the same question as whether the
// screen is on: a wake turns the screen on first and unblanks the panel a few
// hundred milliseconds into its own sequence, after its first repaint. Kept by
// screen_power(), read by the display through power_panel_is_blanked().
static bool g_panel_blanked;

// The standby countdown: the idle wait before a suspend attempt. It restarts at
// every activity -- something playing, a key, the cable going in or out --
// rather than counting from the screen blank. Pause therefore counts as idle
// (the count advances and the device suspends), while a playing track or a
// cable just unplugged clear it. The short gap between one track and the next
// (gapless load) is far too brief to reach the timeout.
static uint32_t g_mem_active_ms;   // last activity tick, for standby purposes
static bool g_usb_present_last;    // cable state on the previous tick, to spot a change
static bool g_usb_present_known;   // false until the cable has been read at least once
static bool g_usb_now;             // this tick's reading, shared by the tick's rules


static long g_hw_brightness = -1;	   // last brightness value actually written to sysfs
static uint32_t g_last_playing_ms;	   // last tick audio was PLAYING (suspend clock)
static uint32_t g_ignore_button_until; // tick until which power presses are absorbed
static uint32_t g_last_active_boot_ms;	// last activity, on a clock that counts suspended time
static bool g_bt_powered_down;			// the boot-time stack has already been put down

// Cross-thread fields: written by input threads, read by the state machine.
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_power_button_pending = false;
static uint32_t g_last_button_activity_ms; // last physical-button/explicit activity

// The battery's level as the status bar's poll left it (see battery_guard_tick,
// which is where the guard itself lives); needed by suspend_if_idle above it.
static int battery_percent_cached(void);

// --- Small sysfs helpers ---
static long read_long_from_file(const char *path) {
	FILE *f = fopen(path, "r");
	if (!f) {
		return -1;
	}
	long value = -1;
	if (fscanf(f, "%ld", &value) != 1) {
		value = -1;
	}
	fclose(f);
	return value;
}

static void write_long_to_file(const char *path, long value) {
	FILE *f = fopen(path, "w");
	if (!f) {
		perror("power: open sysfs for write");
		return;
	}
	fprintf(f, "%ld", value); // no trailing newline, matching Rockbox's sysfs writer
	fclose(f);
}

static long brightness_max(void) { return g_max_brightness > 0 ? g_max_brightness : BACKLIGHT_MAX_DEFAULT; }

// The dimmest level the UI offers: 5% of the panel's range, or 1 if the
// driver's scale is under 20. Below it the screen is too dim to read
// comfortably, so the sliders stop there. The backlight itself still accepts
// BRIGHTNESS_MIN: the wake and fade code drives levels below this floor on
// purpose (see WAKE_HOLD_LEVEL_DEFAULT).
#define BRIGHTNESS_UI_MIN_PCT 5

long power_get_min_brightness(void) {
	long floor = brightness_max() * BRIGHTNESS_UI_MIN_PCT / 100;
	return floor > 0 ? floor : 1;
}

// Every hardware brightness write goes through the same endpoint guard,
// including init, live changes and both wake paths. Keep g_cfg.brightness in
// the user's range; g_hw_brightness tracks the actual, safe PWM level instead.
// Zero is reserved for screen-off / wake holds, not offered to the user.
// No-op on the host build (no brightness path), but still tracks the value.
static void backlight_write(long value) {
	value = backlight_safe_level(value, brightness_max());
	g_hw_brightness = value;
	if (g_cfg.brightness_path) {
		write_long_to_file(g_cfg.brightness_path, value);
	}
#ifdef HOST_WEB_EMU
	webemu_notify_backlight(value, brightness_max());
#endif
}

static uint32_t monotonic_ms(void);

// The level the backlight is held at across a wake: a true zero by default
// (see WAKE_HOLD_LEVEL_DEFAULT), which is darker than anything the user can
// choose. Written whether or not the tracked value already says so, because
// the unblank path in the kernel writes the hardware without telling anyone.
static void backlight_hold(void) { backlight_write(g_wake_hold_level); }

// A true zero, whatever [screen] wake_hold_level says. The override applies
// only during a wake; a dark screen must not retain a dimly visible picture,
// especially when a Bluetooth stream keeps the panel powered.
static void backlight_black(void) { backlight_write(0); }

// Re-asserts the hold every WAKE_HOLD_STEP_MS for `ms` in total. Used for the
// windows the panel spends doing something of its own -- its init after the
// unblank above all -- during which the kernel may write the backlight itself.
static void backlight_hold_for(uint32_t ms) {
	uint32_t started = monotonic_ms();
	backlight_hold();
	for (;;) {
		uint32_t elapsed = monotonic_ms() - started;
		if (elapsed >= ms) {
			break;
		}
		uint32_t left = ms - elapsed;
		usleep((left < WAKE_HOLD_STEP_MS ? left : WAKE_HOLD_STEP_MS) * 1000u);
		backlight_hold();
	}
}

// Keeps the backlight held until the frame pushed after the unblank is known
// to have reached the glass: until the controller has scanned
// WAKE_VSYNC_FRAMES frames out to the panel, or the fallback delay where the
// controller cannot be asked, and never less than WAKE_HOLD_MIN_MS in all. The
// hold level is re-asserted at every step.
//
// The vsync answer is only believed when it cost what two scan-outs cost:
// some fb drivers return from FBIO_WAITFORVSYNC at once (or error out only on
// the second call), and counting that as having watched two frames ends the
// hold while the panel is still coming up -- which is the white flash coming
// back. A too-fast answer falls through to the same long wait as no answer.
static void backlight_hold_until_panel_shows(void) {
	if (!g_cfg.blank_path) {
		return; // the panel was never powered down: no reset, nothing to wait out
	}
	uint32_t started = monotonic_ms();
	backlight_hold();

	uint32_t vsync_at = monotonic_ms();
	bool vsynced = display_wait_vsync(WAKE_VSYNC_FRAMES);
	uint32_t vsync_took = monotonic_ms() - vsync_at;
	if (vsynced && vsync_took < WAKE_VSYNC_PLAUSIBLE_MS) {
		vsynced = false; // too quick to have seen any frame go by
	}
	backlight_hold();

	uint32_t total = vsynced ? WAKE_HOLD_MIN_MS : WAKE_HOLD_FALLBACK_MS;
	uint32_t elapsed = monotonic_ms() - started;
	if (elapsed < total) {
		backlight_hold_for(total - elapsed);
	}
}

// Smoothly ramp the backlight from its current level to target, mirroring the
// stock/Rockbox dim-to-off feel. Blocking, but only for ~200ms during a screen
// transition (the UI isn't visible mid-transition anyway).
static void fade_to(long target) {
	// Compare against the actual PWM target, not an unreachable full-duty
	// request, or a fade towards 100% could loop forever at max - 1.
	target = backlight_safe_level(target, brightness_max());
	if (g_hw_brightness < 0) {
		backlight_write(target);
		return;
	}
	int dir = (target > g_hw_brightness) ? 1 : -1;
	while (g_hw_brightness != target) {
		long next = g_hw_brightness + dir * FADE_STEP;
		if ((dir > 0 && next > target) || (dir < 0 && next < target)) {
			next = target;
		}
		backlight_write(next);
		if (g_hw_brightness != target) {
			usleep(FADE_STEP_DELAY_US);
		}
	}
}

// Turn the panel on and off through the framebuffer blank node.
//
// Off is FB_BLANK_POWERDOWN and not FB_BLANK_NORMAL, because the two drivers
// behind the node read the value differently. The display driver only tests
// for non-zero, so either value stops the controller, drops its clock and
// calls the panel's power-off -- reset low, VCC and VCCIO opened at the PMIC.
// The touch driver compares against POWERDOWN exactly, and does nothing at
// all for the other blank levels: with NORMAL the controller kept scanning
// and holding its rail up for a screen nobody could see.
//
// What it does on the way down is its own decision, taken from the gesture
// flag set just before the blank: doze when double-tap wake is on, a full
// power-off when it is not. The backlight follows either way -- its driver
// takes the blank as a reason to put the PWM at zero.
static void screen_power(bool on) {
	if (!g_cfg.blank_path) {
		// No blank control on this platform, so the panel is never blanked --
		// which is what the flag has to say, or the display would skip the
		// pan on a panel that is perfectly able to take it.
		g_panel_blanked = false;
		return;
	}
	g_panel_blanked = !on;
	write_long_to_file(g_cfg.blank_path, on ? FB_BLANK_UNBLANK : FB_BLANK_POWERDOWN);
}

// What screen_power() last wrote. Asked by the display, which must not attempt
// a page flip on a panel that is still blanked (see display_wake_begin).
bool power_panel_is_blanked(void) { return g_panel_blanked; }

// ---------------------------------------------------------------------------
// The panel's power-up, and what it does to a Bluetooth stream
//
// Waking the panel is not a neutral act on this board, and the unblank is the
// half of it that is not. Writing 0 to the blank node does not merely light a
// backlight: the display driver resets the panel, brings its VCC and VCCIO back
// up at the PMIC, re-initialises the glass and re-arms the scan-out (which is
// what WAKE_PANEL_SETTLE_MS exists to wait out). Everything on the board sees
// that. The CS43198 comes out of it with a stale volume register -- the
// distortion of issue #167, patched for by rewriting the volume at the end of
// the wake -- and the Bluetooth module comes out of it with its link disturbed,
// which is what a stream being encoded for a pair of headphones (A2DP source)
// or decoded from a phone (A2DP sink) is heard to stutter over, in either
// direction, at the one moment the user presses the power button. The
// power-*down* is reported to do neither: a rail going away is quiet, a rail
// coming back up is not, and that asymmetry is exactly what the reports say.
//
// So while a Bluetooth stream is playing, the screen going dark no longer
// powers the panel down. The backlight goes to zero -- which is the whole of
// what the user sees -- and the panel is left unblanked with its last frame
// still being scanned out to the glass. The wake is then the backlight coming
// back up over a frame that never left it: no reset, no panel power-up, no
// settle window, no second repaint for a panel that might not be listening.
// Nothing at all happens to the rail, the link, or the DAC at the moment the
// user presses the button, so there is nothing left to hear.
//
// It is a trade and it is made on purpose. An unblanked panel, its controller
// and a touch controller that stays awake behind it cost a few tens of
// milliwatts that a blanked one would not -- but only for as long as the stream
// lasts. As soon as the music stops (a pause, the end of the album, the
// headphones walking away) the panel is powered down for real on the next tick,
// PANEL_HOLD_QUIET_MS later so that a track change, a skip or the gap between
// two gapless tracks is not a power cycle. Nothing playing, nothing held. A
// card that would rather have the milliwatts than the steady stream sets
// `panel_hold = 0` under [screen], and gets the old behaviour back.
// ---------------------------------------------------------------------------

#define PANEL_HOLD_QUIET_MS 4000

static bool g_panel_held;                    // screen dark, panel deliberately left unblanked
static bool g_panel_hold_enabled = true;     // [screen] panel_hold
static bool g_bt_was_sounding;               // a stream has played since the panel went dark
static uint32_t g_bt_quiet_at;               // tick when it last stopped sounding

// Whether sound is going out over the air, in either direction: this player's
// own track being encoded for a pair of headphones, or a phone's stream being
// decoded here and handed to the DAC. Both live on the link the panel's
// power-up disturbs, which is why both are here.
static bool bluetooth_stream_playing(void) {
	if (btreceiver_is_streaming()) {
		return true;
	}
	return audio_get_status() == AUDIO_STATUS_PLAYING && audio_output_is_bluetooth();
}

// Whether the panel has to stay powered at `now`: the stream is playing, or
// stopped too recently for a power cycle to be worth making (see the note).
static bool panel_hold_wanted(uint32_t now) {
	if (!g_cfg.blank_path || !g_panel_hold_enabled) {
		g_bt_was_sounding = false;
		return false;
	}
	if (bluetooth_stream_playing()) {
		g_bt_was_sounding = true;
		g_bt_quiet_at = 0;
		return true;
	}
	if (!g_bt_was_sounding) {
		// Nothing has played since the panel went dark, so there is nothing to
		// protect: the usual blank is the honest answer and the usual wake is
		// the cheap one.
		return false;
	}
	if (g_bt_quiet_at == 0) {
		g_bt_quiet_at = now ? now : 1; // 0 means "sounding", never "now"
	}
	if (since(g_bt_quiet_at, now) >= PANEL_HOLD_QUIET_MS) {
		g_bt_was_sounding = false;
		return false;
	}
	return true;
}

// Enable/disable every LVGL input device (i.e. the touchscreen). Physical
// buttons live in their own threads and are unaffected, so volume/power keys
// keep working while the screen is off -- only stray touches are ignored.
//
// On the way back, a finger already on the panel is not a tap on the page.
// A double-tap wake fires on the second tap's touch-down, and that tap is
// usually still down when the panel comes back 60 ms later: LVGL would see it
// as a fresh press and click whatever lies under it on release. The position
// it reports is not to be trusted either: one the controller sent in doze, or
// the last touch before the blank, which is often the switch that was just
// turned on (the Wi-Fi transfer page's own, for one), which the wake would
// then turn straight off. lv_indev_wait_release() drops that press up to its
// release; with no finger down it clears on the first read and the next tap
// goes through as usual.
static void set_indevs_enabled(bool enable) {
	lv_indev_t *indev = lv_indev_get_next(NULL);
	while (indev) {
		lv_indev_enable(indev, enable);
		if (enable && lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER) {
			lv_indev_wait_release(indev);
		}
		indev = lv_indev_get_next(indev);
	}
}

// CLOCK_BOOTTIME, which -- unlike lv_tick_get()'s CLOCK_MONOTONIC -- keeps
// counting while the SoC is suspended. Everything measured in wall-clock
// terms (the automatic shutdown) has to use this one, or a device that spends
// the night suspended would come back thinking no time had passed.
static uint32_t boottime_ms(void) {
	struct timespec ts;
#ifdef CLOCK_BOOTTIME
	if (clock_gettime(CLOCK_BOOTTIME, &ts) == 0) {
		return (uint32_t)(ts.tv_sec * 1000) + (uint32_t)(ts.tv_nsec / 1000000);
	}
#endif
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000) + (uint32_t)(ts.tv_nsec / 1000000);
}

// Current idle time in ms considering touch (LVGL) and physical buttons.
//
// While the lock-screen screensaver is up, use the explicit activity marker
// instead of LVGL's pointer timestamp. The screensaver is a display that may
// be left in a pocket: a pointer held against it can keep LVGL's timestamp
// fresh forever, defeating the timeout that is supposed to save the battery.
// Its only gesture is a swipe to dismiss, which reports activity explicitly
// from drag_cb; physical keys already report through power_notify_activity().
static uint32_t input_idle_ms(uint32_t now) {
	uint32_t touch_idle = lv_display_get_inactive_time(g_disp);

	pthread_mutex_lock(&g_lock);
	uint32_t btn_idle = now - g_last_button_activity_ms;
	pthread_mutex_unlock(&g_lock);

	if (screensaver_is_visible()) {
		return btn_idle;
	}
	return touch_idle < btn_idle ? touch_idle : btn_idle;
}

static bool g_screen_on_hold;

// ---------------------------------------------------------------------------
// charge limit
//
// Holding the battery below full, and doing it in a way that cannot leave the
// player unable to charge. The node is not on every firmware build, so when it
// is missing the setting is remembered but cannot be enforced, and the settings
// page says so rather than pretending.
// ---------------------------------------------------------------------------

// How charging is stopped: one node on the charger driver.
//
// Despite its name -- the driver's own property is its step-charging algorithm,
// which is what the bit belongs to -- writing 0 here clears CHG_CONFIG in the
// MP2731's REG04h, and that disables charging while LEAVING THE INPUT PATH
// ACTIVE. The distinction is the whole point:
//
//   * the input current limit (input_current_limited) starves the system as
//     well as the battery. A flat battery behind a throttled input cannot
//     charge AND cannot boot the player that would release it -- which is the
//     soft-brick this replaces;
//   * CHG_CONFIG stops only what goes into the cell. The converter keeps
//     supplying the system from the cable, so the player always starts and
//     mp2731_hw_init resets the charger at every boot.
//
// Measured both ways on the device: with charging disabled the input still
// carried the system (250 mA in, 0 mA into the battery, the system rail held
// 200 mV above the cell), and with the battery physically removed the player
// powered on from the charger alone.
//
// The two nodes under /sys/class/power_supply/usb/ the stock player writes are
// not used at all: that supply is the AXP2101 PMIC, not the charger, and
// writing them does nothing to charging.
#define STEP_CHARGING_NODE "/sys/class/power_supply/mp2731-charger/step_charging_enabled"

static const char *g_charge_node;	 // the writable node, NULL if there is none
static int g_charge_limit = 100;	 // 100 = charge to full
static bool g_charging_suspended;

// Set while something has deliberately forbidden charging regardless of the
// battery level -- DAC mode with the charger switched off. Kept separate from
// g_charging_suspended, which is the automatic limit doing its job: the tick
// must not undo a choice the user made.
static bool g_charging_blocked;


static void find_charge_node(void) {
	static bool searched;
	if (searched) {
		return;
	}
	searched = true;

	if (access(STEP_CHARGING_NODE, W_OK) != 0) {
		if (axpcharge_applies()) {
			printf("power: no writable MP2731 charge node; AXP2101 charge settings are managed separately\n");
		} else {
			printf("power: %s is not writable; the MP2731 percentage limit cannot be enforced\n", STEP_CHARGING_NODE);
		}
		return;
	}

	g_charge_node = STEP_CHARGING_NODE;
	printf("power: charge limit will use %s\n", g_charge_node);
}

bool power_charge_limit_supported(void) {
	if (axpcharge_applies()) {
		return true;
	}
	find_charge_node();
	return g_charge_node != NULL;
}

int power_get_charge_limit(void) { return g_charge_limit; }

bool power_charging_held(void) { return g_charging_suspended || axpcharge_holding(); }

static void charger_run(bool run);

void power_charging_release(void) {
	if (axpcharge_applies()) {
		axpcharge_set_charging_enabled(true);
		g_charging_suspended = false;
		return;
	}
	find_charge_node();
	if (!g_charge_node) {
		return;
	}
	charger_run(true);
	g_charging_suspended = false;
}

void power_set_charge_limit(int percent) {
	if (percent < 80) {
		percent = 80;
	}
	if (percent > 100) {
		percent = 100;
	}
	g_charge_limit = percent;
}

static void charger_run(bool run) {
	if (g_charge_node) {
		write_long_to_file(g_charge_node, run ? 1 : 0);
	}
}

// Called from the tick, and from anything that changes one of the inputs.
//
// One place decides, and it decides from scratch every time rather than from
// what the last decision was: the charger is written only when the answer has
// changed, so this can be called as often as anything likes.
static void apply_charge_limit(void) {
	bool axp = axpcharge_applies();
	if (!axp) {
		find_charge_node();
		if (!g_charge_node) {
			return;
		}
	}

	bool allow;
	if (g_charging_blocked) {
		// DAC mode with charging switched off. Outranks the percentage limit
		// and outlasts it: the tick must not undo a choice the user made.
		allow = false;
	} else if (!usb_vbus_present()) {
		// Do not leave the charger disabled when the cable is removed: its
		// enable bit survives unplugging on both charger implementations.
		allow = true;
	} else if (g_charge_limit >= 100) {
		allow = true;
	} else {
		const char *level = read_battery_percent();
		if (!level || level[0] < '0' || level[0] > '9') {
			return; // no reading to judge by; leave the charger as it is
		}
		int percent = atoi(level);
		allow = charge_limit_should_allow(g_charge_limit, percent, g_charging_suspended);
	}

	// Written once at startup whatever the answer, so the player's idea of the
	// charger and the charger agree from the first tick rather than from the
	// first change.
	static bool ever_written;
	if (ever_written && !allow == g_charging_suspended) {
		return; // already where it should be
	}
	ever_written = true;

	if (axp) {
		axpcharge_set_charging_enabled(allow);
	} else {
		charger_run(allow);
	}
	g_charging_suspended = !allow;
	printf("power: charging %s%s\n", allow ? "on" : "held off",
		   allow ? "" : (g_charging_blocked ? " (forbidden)" : " at the limit"));
}

// Forbids or allows charging outright, on top of whatever the percentage limit
// is doing. DAC mode is the one caller: the choice is the user's and the
// percentage limit must not undo it.
void power_set_charging_allowed(bool allowed) {
	g_charging_blocked = !allowed;
	if (!axpcharge_applies()) {
		find_charge_node();
		if (!g_charge_node) {
			printf("power: charging cannot be controlled on this firmware\n");
			return;
		}
	}

	printf("power: charging %s\n", allowed ? "allowed again" : "forbidden");
	apply_charge_limit(); // one place decides, including this
}

// ---------------------------------------------------------------------------
// automatic shutdown
// ---------------------------------------------------------------------------

static bool g_auto_off_enabled;
static uint32_t g_auto_off_ms;

// ---------------------------------------------------------------------------
// Why a naive suspend-to-RAM does not work here
//
// Of the whole audio chain, the only module without suspend/resume callbacks is
// soc_aic, the I2S controller -- a block inside the SoC, so precisely the one
// that loses its registers when the SoC powers down. Nothing reprograms it on
// resume, and the first snd_pcm_open opens a device whose driver believes it is
// configured and whose hardware is not, which takes the device down. Reloading
// the module is no way out either: `rmmod soc_aic` followed by `insmod` crashes
// the device even cold, with no suspend involved, and soc_aic.ko exposes no
// power parameters.
//
// So most of the saving comes from cutting wake-ups -- screen off, Wi-Fi
// parked, Bluetooth down, timers paused -- and the
// suspend sequence further down tears the audio context all the way down before
// writing `mem`.
// ---------------------------------------------------------------------------

void power_set_auto_off(bool enabled, uint32_t minutes) {
	g_auto_off_enabled = enabled;
	g_auto_off_ms = minutes * 60u * 1000u;
}


static bool g_double_tap_wake; // rearmed at every blank; see power_set_double_tap_wake

// ---------------------------------------------------------------------------
// The headphone remote across a suspend
//
// The inline-remote module (see headset.h) reports a volume-up press as the
// device comes back from `mem`, while the audio route is re-initialised, and
// never the release that goes with it. Taken at its word that is a key held
// down: the volume climbs a step every 70 ms, all the way to the top, until the
// headphones are pulled out. So the remote's keys are not listened to from just
// before the write that suspends until a moment after the wake.
//
// Before and not only after: whatever the module reports while resuming is
// queued in the kernel and can be read by the input thread before this one has
// returned from the write.
// ---------------------------------------------------------------------------

#define HEADSET_SETTLE_MS 1500

static int g_headset_sleeping;			// set across the `mem` write
static uint32_t g_headset_settled_at;	// CLOCK_MONOTONIC, ms; 0 before any wake

static uint32_t monotonic_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000) + (uint32_t)(ts.tv_nsec / 1000000);
}

bool power_headset_keys_settling(void) {
	if (__atomic_load_n(&g_headset_sleeping, __ATOMIC_ACQUIRE)) {
		return true;
	}
	uint32_t settled_at = __atomic_load_n(&g_headset_settled_at, __ATOMIC_ACQUIRE);
	return settled_at != 0 && (int32_t)(settled_at - monotonic_ms()) > 0;
}

static void headset_keys_sleep(void) { __atomic_store_n(&g_headset_sleeping, 1, __ATOMIC_RELEASE); }

// The window is set before the flag comes down, so there is no moment between
// the two in which a key from the wake would be taken.
static void headset_keys_wake(void) {
	uint32_t at = monotonic_ms() + HEADSET_SETTLE_MS;
	__atomic_store_n(&g_headset_settled_at, at ? at : 1, __ATOMIC_RELEASE);
	__atomic_store_n(&g_headset_sleeping, 0, __ATOMIC_RELEASE);
}

// ---------------------------------------------------------------------------
// Parking the radio
//
// The stock player switches Wi-Fi off before every suspend (0x47f730 ->
// system_if_wifi_turn_off, and it waits up to a second for the confirmation)
// and switches it back on afterwards if the setting says so. An associated
// CYW43438 is 20-40 mA of the standby budget, and the SDIO rail it hangs off
// is deliberately kept alive across a suspend (msc0_keep_power_in_suspend=y),
// so nothing else is going to save it.
//
// Not on every screen-off, though: the screen goes dark after thirty seconds
// and a pocket-check a minute later would find the radio re-associating for no
// reason. Only after the screen has been dark this long with nothing playing.
//
// Sixty seconds, the same wait the suspend uses, and the same wait for both
// radios: a minute after the screen goes dark, anything nobody is using goes
// off -- Bluetooth first, then Wi-Fi, then the SoC itself if the Standby toggle
// allows it. The radios do not wait for that toggle, and with them off the
// suspend becomes possible in the first place.
#define RADIO_PARK_AFTER_MS_DEFAULT (60 * 1000)
static uint32_t g_radio_park_after_ms = RADIO_PARK_AFTER_MS_DEFAULT;

// No settings switch for this: parking is always on, and the two in_use() tests
// below are the only places that decide when not to switch off.
static bool g_wifi_parked; // this module switched it off, so it switches it back on
static bool g_bt_parked;

// Whether what is playing right now comes off the network. The download flags
// tested by wifi_in_use() do not cover it: they are raised while a fetch is
// wanted and dropped as soon as the bytes are in, so an album whose next track
// is already cached looks exactly like an idle device -- and parking the radio
// there means the track after that never arrives. What decides is who owns the
// file being played.
//
// radio_is_playing(), not radio_is_active(): a station merely loaded and
// stopped uses nothing, and counting it as in-use would leave the radio on and
// the automatic shutdown disabled for the rest of the day after one listen.
static bool streaming_playback_active(void) {
	if (radio_is_playing()) {
		return true;
	}
	if (audio_get_status() == AUDIO_STATUS_STOPPED) {
		return false;
	}

	char path[512];
	audio_get_current_file(path, sizeof(path));
	if (!path[0]) {
		return false;
	}
	return subsonicstream_owns(path) || absstream_owns(path) || qobuzcache_owns(path) || tidalcache_owns(path) ||
		   soundcloudcache_is_soundcloud_path(path) || jellyfincache_owns(path) || podcastcache_owns(path);
}

// Whether the network is the point rather than an idle drain: an AirPlay
// receiver waiting to be found, a DLNA server, a browser halfway through an
// upload, a station streaming, a Qobuz/Tidal/podcast fetch or a Last.fm request
// in flight.
//
// The *_network_wanted() halves matter as much as the downloading ones: between
// the end of one track and the first bytes of the next there is an HTTPS request
// during which nothing plays and nothing downloads, and parking the radio in
// that gap stops the next track from ever arriving.
static bool wifi_in_use(void) {
	// A scan or a connect in flight counts as use: parking the radio out from
	// under wpa_supplicant mid-association leaves the driver to sort out a
	// teardown it did not expect.
	return networkmusic_busy() || subsonic_api_busy() || subsonicstream_network_wanted() || subsonicdl_busy() ||
		   abs_api_busy() || absstream_network_wanted() || absdl_busy() || soundcloud_api_busy() ||
		   soundcloudcache_downloading() || soundcloudpage_waiting_for_track() || jellyfin_api_busy() ||
		   jellyfincache_downloading() || jellyfinpage_waiting_for_track() || jellyfinpage_download_busy() ||
		   wifi_busy() || wifi_scan_running() ||
		   streaming_playback_active() || airplay_get_enabled() ||
		   dlna_get_enabled() || sonixlink_get_enabled() ||
		   wifitransfer_get_enabled() || qobuzcache_downloading_id() > 0 ||
		   qobuzcache_network_wanted() || qobuzdl_busy() || tidalcache_downloading_id() > 0 || tidalcache_network_wanted() ||
		   podcastcache_downloading_id() > 0 || podcastcache_network_wanted() || podcastdl_busy() ||
		   lastfm_network_wanted() || listenbrainz_network_wanted() || ota_busy();
}

// Pushes the next suspend attempt out by the anti-hammer delay. A radio that has
// just been told to go off is still going off: writing `mem` while the SDIO
// chip's teardown is in flight leaves every suspend failing with the main thread
// stuck in D on wait_on_page_bit. The park and the suspend both fall due sixty
// seconds after the screen goes dark, so without this they would land on the
// same tick.
static void mem_defer_after_radio_change(void);

// Takes Wi-Fi down and records that this module did it, so the same module puts
// it back. Shared by the idle timer below and the suspend path.
static void park_wifi_now(void) {
	if (g_wifi_parked || !wifi_get_enabled()) {
		return;
	}
	g_wifi_parked = true;
	printf("power: Wi-Fi off\n");
	wifi_set_enabled_transient(false);
	mem_defer_after_radio_change();
}

// Bluetooth's own "the point rather than an idle drain": a sink being written
// to, a link that is up at all, a scan or a pairing in flight. A radio with
// nothing on the other end of it is worth exactly as much off as on.
//
// SonixLink switched on counts, as it does for the Wi-Fi radio: a phone can
// reach it over Bluetooth, and a parked radio is one the phone cannot find.
// The A2DP sink counts for the same reason. It used to be tied to the receiver
// page, which kept the screen -- and so the radio -- up on its own; now the
// receiver may be left running in the background, where a phone still has to
// be able to find it.
static bool bluetooth_in_use(void) {
	return bluetooth_a2dp_link_active() || bluetooth_connected_device(NULL) || bluetooth_scan_running() ||
		   bluetooth_busy() || bluetooth_receiver_profile() || sonixlink_get_enabled();
}

// Whether the player has anything on. This is what holds the shutdown timer at
// zero, so it is a list of things the player is DOING, which is not the same
// list as "the radio has to stay up".
//
// A pair of headphones merely connected is not on it: a silent link is exactly
// the state the shutdown timer exists for. Nor is an AirPlay or DLNA server
// switched on but idle -- those hold the Wi-Fi radio (see wifi_in_use) without
// holding the device awake, and counting them here would let one forgotten
// toggle disable the automatic shutdown for good.
//
// A key pressed with the screen dark counts. Skipping tracks in a pocket is the
// user doing something, and switching off under their fingers is not what a
// shutdown timer is for.
static bool player_is_busy(bool playing, uint32_t input_idle) {
	return playing ||							   // a track or a station
		   input_idle < POWER_TICK_MS * 4 ||	   // a key just pressed
		   usbdac_is_active() ||				   // a computer feeding the DAC
		   usb_storage_active() ||				   // the card exported over USB
		   gearboy_running() ||					   // the emulator
		   library_scan_running() ||			   // a scan, which is also writing to the card
		   audiobookdb_scan_running() || networkmusic_busy() || wifitransfer_running() || dlna_running() || airplay_running() ||
		   sonixlink_is_connected() || // a phone driving the player, not a switch left on
		   qobuzcache_downloading_id() > 0 || tidalcache_downloading_id() > 0 ||
		   soundcloudcache_downloading() || jellyfincache_downloading() || jellyfinpage_download_busy() ||
		   podcastcache_downloading_id() > 0 ||
		   ota_busy(); // a firmware update being fetched
}

static void park_bluetooth_now(void) {
	if (g_bt_parked || !bluetooth_get_enabled()) {
		return;
	}
	g_bt_parked = true;
	printf("power: Bluetooth off\n");
	bluetooth_set_enabled_transient(false);
	mem_defer_after_radio_change();
}

// Everything that holds the Wi-Fi radio up.
//
// The Bluetooth half of it is not a mistake: the two radios sit on one chip.
// Taking Wi-Fi down mid-teardown is the hazard described over park_wifi_now(),
// and `ifconfig wlan0 down` -- which is the whole of the firmware's
// wifi_off.sh -- takes bcmdhd through dhd_stop() on the shared part.
//
// It asks about the LINK and not about sound going over it. With the screen
// already dark and the album finishing, "playing" goes false the instant the
// last track ends, and the very next pass -- 250 ms later -- would otherwise
// park the Wi-Fi radio out from under a live pair of headphones. The cost is
// the Wi-Fi radio staying associated while headphones are connected and quiet;
// the alternative is dropping the link the user is wearing.
static bool wifi_wanted(void) {
	return wifi_in_use() || bluetooth_busy() || bluetooth_a2dp_link_active() || bluetooth_connected_device(NULL);
}

// A minute after a radio stops being wanted, it goes off. Not "unless something
// is playing", not "unless the Standby toggle is on" -- a radio with nothing on
// the other end of it is worth exactly as much off as on, and music coming out
// of the jack is no reason to keep the Wi-Fi associated.
//
// The minute runs from the later of two moments: the screen going dark, and the
// radio falling idle. Running it from the screen alone would make the wait
// vanish whenever the two do not coincide -- pausing an internet station an hour
// into a dark screen would take the Wi-Fi down on the next pass. The wait exists
// so that a pause somebody is about to undo does not cost a reassociation.
static uint32_t g_wifi_idle_since;
static uint32_t g_bt_idle_since;

// Follow the associated Wi-Fi channel while either A2DP direction is linked.
// Failed clears are retried; after a radio park, a previously sent restriction
// is reasserted or cleared instead of assuming the controller reset it.
static void bt_afh_follow_wifi(uint32_t now, bool a2dp_link) {
	static btafh_follow_t state;
	static bool last_link;
	static bool last_joined;
	static int last_freq;
	bool joined = false;
	int freq = 0;
	if (a2dp_link) {
		wifi_status_t st;
		wifi_get_status(&st);
		joined = st.state == WIFI_STATE_CONNECTED;
		if (joined) {
			freq = st.freq_mhz;
		}
	}
	// The Bluetooth log otherwise cannot distinguish "no AFH command" because
	// Wi-Fi was not associated from "frequency unknown" or a failed write.
	// Log only changes, and never the network name.
	if (a2dp_link && (!last_link || joined != last_joined || freq != last_freq)) {
		if (joined && freq > 0) {
			fprintf(stderr, "bluetooth: coexistence: A2DP linked, Wi-Fi at %d MHz\n", freq);
		} else {
			fprintf(stderr, "bluetooth: coexistence: A2DP linked, %s\n",
					joined ? "Wi-Fi frequency unknown" : "Wi-Fi not associated");
		}
	}
	last_link = a2dp_link;
	last_joined = joined;
	last_freq = freq;
	btafh_follow_wifi(&state, now, bluetooth_get_enabled(), a2dp_link, freq, btafh_apply_for_wifi);
}

static void park_radios_if_idle(uint32_t now) {
	// Held at now for as long as there is a reason to keep them, so `since`
	// below is "how long has nobody wanted this".
	if (g_screen_on || bluetooth_in_use()) {
		g_bt_idle_since = now;
	}
	if (g_screen_on || wifi_wanted()) {
		g_wifi_idle_since = now;
	}
	if (g_screen_on) {
		return;
	}

	// One radio per pass. Switching a radio off is a job posted to its worker,
	// and the flag this file reads flips before that job has run -- so parking
	// both in the same tick means writing to the SDIO chip while its neighbour's
	// teardown is still in flight, which wedges the suspend path. The next pass
	// is 250 ms away; the second radio can wait for it.
	if (!g_bt_parked && bluetooth_get_enabled() && since(g_bt_idle_since, now) >= g_radio_park_after_ms) {
		fprintf(stderr, "power: parking Bluetooth after %u ms unused\n", since(g_bt_idle_since, now));
		park_bluetooth_now();
		return;
	}

	if (g_wifi_parked || !wifi_get_enabled() || since(g_wifi_idle_since, now) < g_radio_park_after_ms) {
		return;
	}

	fprintf(stderr, "power: parking Wi-Fi after %u ms unused\n", since(g_wifi_idle_since, now));
	park_wifi_now();
}

static void unpark_radios(void) {
	if (g_wifi_parked) {
		g_wifi_parked = false;
		printf("power: Wi-Fi back on\n");
		wifi_set_enabled_transient(true);
	}
	if (g_bt_parked) {
		g_bt_parked = false;
		printf("power: Bluetooth back on\n");
		bluetooth_set_enabled_transient(true);
	}
}

// ---------------------------------------------------------------------------
// Suspend to RAM
//
// The stock firmware's standby writes `mem` 60 seconds after the screen goes
// dark, but only at the end of a precise sequence -- a real player stop, a wait
// for the stopped state, Wi-Fi and Bluetooth already dealt with, and only then
// the write. On resume it reuses nothing: the audio stream restarts from
// scratch (the CS43198's dai_shutdown/dai_prepare redo all the work).
//
// The same sequence is followed here, in the narrowest case:
//
//   * only with nothing playing (stopped or paused): no live music, no radio.
//     Pause is fine -- its PCM is already closed after 5 s and resuming reopens
//     everything from scratch. The only thing that crosses the suspend is RAM,
//     which is preserved.
//   * no live ALSA object: audio_suspend_freeze() also closes the PCM the
//     gapless path holds and waits for the audio thread to let go of everything.
//   * Wi-Fi parked first (an associated chip is 20-40 mA and the network would
//     die in the suspend anyway); with Bluetooth on it does not suspend at all,
//     because its resident daemons have no clean suspend path.
//   * not while a cable is in at all. What it is carrying is reason enough on
//     its own -- the card exported to a host, a computer feeding the DAC, an
//     ADB session -- and a cable that is only charging is reason too: the
//     charge limit is enforced by this file's tick, and the tick does not run
//     while the SoC is suspended.
//   * sync() first: the removable microSD loses power in the suspend
//     (keep_power_in_suspend=0 in the driver's script), so anything bound for it
//     must already have got there.
//
// The wake is the write() returning: the power key and PC28 are wake sources
// registered by the stock drivers. On return the clock and the idle markers are
// realigned, and the output path is forced to re-init so the resumed hardware
// is reprogrammed before the first PCM is opened.
//
// Switched off with [power] standby_mem = 0; the wait is set by
// [power] standby_mem_seconds (60 by default, like the stock firmware).
// ---------------------------------------------------------------------------

static bool g_mem_enabled;
// Raised by a suspend that failed or that came straight back. It stops the
// countdown for THIS dark-screen spell only, and power_screen_on() clears it, so
// standby is never left silently disabled for the rest of the session.
static bool g_mem_blocked_this_dark;
static uint32_t g_mem_after_ms;
static int g_mem_instant_wakes;		// consecutive 0-1 s wakes: something wakes it at once
static int g_mem_instant_wakes_max; // past this many, standby blocks itself
static uint32_t g_mem_last_attempt_ms; // to avoid hammering while a condition blocks
static char g_mem_skip_logged[96];	   // the last skip reason already written to the log

// Standby, toggled at runtime from the power settings. Still tied to
// /sys/power/state being available: on the simulator that path is NULL, so
// standby stays off regardless. Switching it on here also clears a block left by
// a failed suspend, since it has been asked for explicitly.
void power_set_standby_enabled(bool enabled) {
	g_mem_enabled = enabled && g_cfg.power_state_path != NULL;
	g_mem_blocked_this_dark = false;
	g_mem_instant_wakes = 0;
}

// What the kernel says about the last suspend: counters and, above all, the
// device or the step that made the attempt fail. It lives in debugfs, which may
// not be mounted on this firmware, so both known paths are tried.
static void log_suspend_stats(void) {
	static const char *paths[] = {"/sys/kernel/debug/suspend_stats", "/d/suspend_stats"};
	for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		FILE *f = fopen(paths[i], "r");
		if (!f) {
			continue;
		}
		char line[128];
		printf("power: mem: %s:\n", paths[i]);
		while (fgets(line, sizeof(line), f)) {
			printf("power: mem:   %s", line);
		}
		fclose(f);
		return;
	}
	printf("power: mem: suspend_stats not readable (debugfs not mounted?)\n");
}

static void mem_defer_after_radio_change(void) { g_mem_last_attempt_ms = lv_tick_get(); }

// One log line per skipped suspend, but only one per reason: on a 250 ms tick
// the same reason would otherwise be logged four times a second for hours.
static void mem_skip(const char *why) {
	if (strncmp(g_mem_skip_logged, why, sizeof(g_mem_skip_logged) - 1) != 0) {
		snprintf(g_mem_skip_logged, sizeof(g_mem_skip_logged), "%s", why);
		printf("power: mem deferred: %s\n", why);
	}
	// Stamping the attempt means the next try is 30 s away, not immediate.
	g_mem_last_attempt_ms = lv_tick_get();
}

// ---------------------------------------------------------------------------
// The RTC wake alarm that carries the automatic shutdown across a suspend.
//
// The process does not run while suspended: a shutdown deadline falling during
// the sleep would go unseen, and the wake (always by the user) restarts the idle
// markers, so with standby on the shutdown would never fire at all. The hardware
// is there, though: the Ingenic RTC is a registered wake source
// (system-power-controller, RTCLDO powered across the suspend).
//
// So before writing `mem`, if the automatic shutdown is on,
// /sys/class/rtc/rtc0/wakealarm is programmed for the moment it would fire. If
// the RTC is what wakes the device (no user: the deadline arrived), it really
// shuts down. If the user wakes it first, turning the screen on disarms the
// alarm, and the next suspend re-arms it with the new deadline.
// ---------------------------------------------------------------------------
#define RTC_WAKEALARM_PATH "/sys/class/rtc/rtc0/wakealarm"

static bool g_rtc_alarm_armed;
static time_t g_rtc_alarm_at;
// The same deadline on CLOCK_BOOTTIME. The wall clock is not usable for this:
// it does not count the sleep, and clock_resync() -- the one thing that would
// fix it -- refuses to do anything until the date has been set by hand or by
// ntpdate, so on a device that has seen neither the deadline check never comes
// true. CLOCK_BOOTTIME counts suspended time and needs nobody's permission.
static uint32_t g_rtc_alarm_boot_at;

static bool rtc_wakealarm_write(const char *val) {
#ifdef HOST_BUILD
	(void)val;
	return false; // never touch the development machine's RTC
#else
	FILE *f = fopen(RTC_WAKEALARM_PATH, "w");
	if (!f) {
		return false;
	}
	fputs(val, f);
	return fclose(f) == 0;
#endif
}

static void rtc_alarm_disarm(void) {
	if (!g_rtc_alarm_armed) {
		return;
	}
	g_rtc_alarm_armed = false;
	rtc_wakealarm_write("0");
	printf("power: RTC wake alarm disarmed\n");
}

static void rtc_alarm_arm_for_auto_off(void) {
	g_rtc_alarm_armed = false;
	// Cleared on every path, not only when a new one is written: an alarm left
	// over from an earlier suspend outlives the setting that armed it, and fires
	// later to wake a device that has no reason to wake -- with the software
	// flag down, so nothing acts on it and it simply burns battery in the dark.
	if (!g_auto_off_enabled || g_auto_off_ms == 0) {
		rtc_wakealarm_write("0");
		return;
	}
	uint32_t idle_wall = boottime_ms() - g_last_active_boot_ms;
	if (idle_wall >= g_auto_off_ms) {
		rtc_wakealarm_write("0");
		return; // already expired: the normal awake tick handles it
	}
	long remaining_s = (long)((g_auto_off_ms - idle_wall) / 1000u) + 5; // margin
	// Cleared first (the kernel rejects a new alarm over a pending one), then
	// the absolute time in epoch seconds, which is how the RTC keeps it.
	if (!rtc_wakealarm_write("0")) {
		return;
	}
	char buf[32];
	time_t at = time(NULL) + remaining_s;
	snprintf(buf, sizeof(buf), "%lld", (long long)at);
	if (!rtc_wakealarm_write(buf)) {
		return;
	}
	g_rtc_alarm_armed = true;
	g_rtc_alarm_at = at;
	g_rtc_alarm_boot_at = boottime_ms() + (uint32_t)remaining_s * 1000u;
	printf("power: mem: RTC wake in %ld s for the automatic shutdown\n", remaining_s);
}

void power_shutdown(void) {
	// First of all, while the settings partition is still writable and
	// mounted: the marker that says this power-off was deliberate. It is what
	// makes the next boot with a cable in a charger boot -- the charging
	// screen, rather than a player switched on into nobody's hands. See
	// chargemode.h.
	chargemode_player_stopping();

	// Where the music had got to, before anything else stops. The player's own
	// poll writes this only every ten seconds while playing and on a change of
	// state, so without this flush a power-off loses up to ten seconds -- and a
	// position seeked to while paused, which changes no state at all, would
	// never be written.
	device_state_remember_flush();
	browser_state_flush();

	// The pet's last couple of minutes of music, for the same reason: its
	// watcher writes every two minutes while something plays, and a clean
	// shutdown should not be the one that drops the difference.
	petwatch_flush();

	// Battery history is checkpointed separately from its five-minute cadence
	// before the writable settings partition is released. This is the final
	// powered-on slice; time after power-off deliberately never reaches it.
	batteryhistory_flush();

	// Dark the panel immediately, then fade/close audio before the kernel takes
	// power away from the output stage. In particular, the HBC3000 is parked on
	// its unused socket while its amplifier is still powered, avoiding a pop in
	// the connected headphones during shutdown.
	power_screen_off();
	// The screen is dark; start audible feedback before the optional LED fade
	// or the terminal DAC mute so it is not delayed or cut off.
	powersound_result_t sound = powersound_play(POWERSOUND_OFF, true);
	if (sound == POWERSOUND_MISSING || sound == POWERSOUND_INVALID) {
		fprintf(stderr, "power sound: custom power-off file %s\n", sound == POWERSOUND_MISSING ? "missing" : "invalid");
	}
	led_shutdown();
	if (!audio_prepare_poweroff()) {
		fprintf(stderr, "power: audio did not quiesce completely before shutdown\n");
	}

	// The time goes into the RTC before anything else, exactly as the stock
	// player does on its way out: whatever the clock has learned since it was
	// last set is otherwise lost the moment the power goes.
	clock_shutdown();

	// The radio database is on the card: close it so its journal is tidied
	// away before the power goes, rather than left for the next boot to find.
	radio_store_close();

	// Streamed and downloaded tracks are transient and must not survive a
	// power cycle: without this the hidden folders carry a gigabyte of files
	// the user never put there and will not listen to again.
	qobuzcache_clear_on_exit();
	tidalcache_clear_on_exit();
	soundcloudcache_clear_on_exit();
	jellyfincache_clear_on_exit();
	podcastcache_clear_on_exit();
	dlna_clear_on_exit();

	// The charger back on before the power goes: the driver keeps that bit
	// across a shutdown -- mp2731_shutdown writes it from the property it has
	// stored -- and a device put away at its charge limit would meet the next
	// cable with a charger that does nothing.
	power_charging_release();

	// Last, after everything above that writes to the card: a library check
	// running in the background is stopped, the databases closed and the card
	// unmounted.
	storage_release_for_shutdown();
	sync();

#ifdef HOST_WEB_EMU
	webemu_notify_power("poweroff");
	fflush(stdout);
	fflush(stderr);
	webemu_shutdown();
	_exit(42);
#endif

	int rc = system("poweroff");
	(void)rc;
	sleep(8);

	// Last resort if init never got there.
	reboot(RB_POWER_OFF);
}

// The automatic shutdown, from the normal awake tick and from the RTC alarm
// path just after a resume: the same way down as the power menu's.
static void power_auto_off_now(const char *why) {
	printf("power: automatic shutdown: %s\n", why);
	fflush(stdout);
	power_shutdown();
}

static void suspend_to_ram(void) {
	const char *path = g_cfg.power_state_path;

	printf("power: mem: starting the sequence (screen off for %u s)\n",
		   (unsigned)((lv_tick_get() - g_screen_off_at) / 1000));

	// A panel held up for a Bluetooth stream goes down before the sleep. It has
	// normally been put down already -- the stream had to stop for the suspend
	// to be allowed, and the tick follows the stream -- but a sleep that falls
	// inside the hold's grace period would otherwise leave the display powered
	// with its rail up for the whole suspend.
	if (g_panel_held) {
		g_panel_held = false;
		screen_power(false);
		backlight_black();
	}

	// 1. The freeze: a real stop, waited on until the track context is gone --
	//    play_file() returned, decoder and FILE* closed, gapless empty, PCM
	//    closed. Quiescing the ALSA objects is not enough: a paused track keeps
	//    the context alive, the card loses power in the suspend, and the first
	//    play after the wake (an unpause of that context) reboots the device. If
	//    there was a pause, the freeze arms a fresh restart: the next play
	//    rebuilds everything from scratch at the right position.
	if (!audio_suspend_freeze(3000)) {
		mem_skip("the audio context did not stop");
		return;
	}

	// 1-bis. The socket in use muted by the driver, so the amplifier losing
	//        its power is not heard in the headphones.
	audio_park_output_before_suspend();

	// 1-ter. The cable remote's module off, so its bias on the microphone ring
	//        is gone before mem cuts the power under it.
	headset_suspend_prepare();

	// 2. The time written where it survives: the RTC domain stays powered in
	//    suspend (RTCLDO at 1.8 V), but the copy in config is the insurance.
	clock_remember();

	// 3. The radio is already down: suspend_if_idle() switches it off a tick
	//    earlier on purpose -- never write `mem` with the SDIO teardown halfway.

	// 4. The card loses power in suspend, so nothing may be left in flight
	//    towards it.
	sync();

	// 4-ter. The RTC alarm: if the automatic shutdown deadline falls during the
	//        sleep, it is what wakes the device to actually shut down.
	rtc_alarm_arm_for_auto_off();

	// 5. The write that stops the SoC. Blocks until the wake: everything after
	//    it already runs on the other side.
	uint32_t before_wall = boottime_ms();
	printf("power: mem: writing '%s'\n", path);
	fflush(stdout);
	headset_keys_sleep();
	FILE *f = fopen(path, "w");
	if (!f) {
		printf("power: mem: %s will not open (%s) -- prototype off for this session\n", path, strerror(errno));
		g_mem_enabled = false;
		rtc_alarm_disarm(); // armed a moment ago for a sleep that never began
		headset_suspend_finish();
		headset_keys_wake();
		// The route was parked and the DAC muted for a sleep that never began.
		audio_force_output_reinit_after_resume();
		return;
	}
	// The status LED faded out before the sleep, so the light is gone with the
	// screen and comes back with it (led_resume below).
	led_suspend();
	fputs("mem", f);
	int rc = fclose(f);
	int write_errno = errno;
	// Back on before the settle window starts: whatever the module reports as
	// it comes up falls inside the window and is ignored.
	headset_suspend_finish();
	headset_keys_wake();
	uint32_t slept_s = (boottime_ms() - before_wall) / 1000;

	// --- awake from here on ---
	// The line is flushed at once: if the wake ends badly, the log must at least
	// record that the suspend itself succeeded.
	printf("power: mem: awake after %u s (fclose=%d)\n", slept_s, rc);
	fflush(stdout);

	// And the LED back, as a fade-in from the dark it was left in.
	led_resume();

	// There is no "one suspend per dark-screen spell" rule: the countdown simply
	// starts again, like any other countdown, and the instant-wake counter below
	// is what guards against a device that wakes itself in a loop.

	// Before the first play opens a PCM: force the output route to re-init. The
	// suspend powers the HBC3000 down and its kernel resume is a no-op, but the
	// software route survives, so auto_set_output() would see "X == X" and skip
	// hbc3000_enable(). A real X->Y->X on the mixer forces the chip's power-on
	// again, without which the first play after a standby reboots the device.
	//
	// And this is the whole of what a resume owes the audio path. Volume, gain,
	// digital filter, DRE and NOS are not rewritten because they are not lost:
	// the AXP2101 holds every rail at its working voltage through "mem"
	// (suspend_volage == work_voltage on all four DCDCs) and the codec driver's
	// PM callbacks are empty, so the CS43198 keeps its registers. See the note
	// on alsa_controls_reapply() in alsa-controls.c.
	//
	// After a refused suspend too: the route was parked and the DAC muted all
	// the same, and left that way the next play goes to the parked socket in
	// silence.
	audio_force_output_reinit_after_resume();
	if (rc == 0) {

		// And the same courtesy to the radio. The daemons came through the
		// suspend -- they are processes, nothing suspended them -- but the
		// chip under them did not, so without this the stack looks up and hears
		// nothing, and the headphones never come back. A radio that was parked
		// before the suspend is left to unpark_radios(), which rebuilds it
		// anyway.
		if (!g_bt_parked) {
			bluetooth_notify_resume();
		}
	}

	// The verdict. Never insist: a failed suspend followed by a retry a minute
	// later costs thirty seconds of freeze every round, which from outside looks
	// like a device that will no longer switch on. A failing suspend blocks
	// itself and leaves the device usable -- the diagnosis in the log is worth
	// more than an identical second attempt.
	if (rc != 0) {
		printf("power: mem: the suspend FAILED (%s) -- no further attempts while the screen stays off\n",
			   strerror(write_errno));
		log_suspend_stats();
		g_mem_blocked_this_dark = true;
		rtc_alarm_disarm(); // no stray alarm left over from a sleep that never began
		fflush(stdout);
	} else if (slept_s < 2) {
		// Succeeded but lasted no time: something woke it immediately. Once can
		// be chance; several in a row is a wake source that has to be found
		// rather than fought.
		g_mem_instant_wakes++;
		printf("power: mem: instant wake (%d of %d tolerated)\n", g_mem_instant_wakes,
			   g_mem_instant_wakes_max);
		if (g_mem_instant_wakes >= g_mem_instant_wakes_max) {
			printf("power: mem: too many instant wakes -- no further attempts while the screen stays off\n");
			log_suspend_stats();
			g_mem_blocked_this_dark = true;
		}
		fflush(stdout);
	} else {
		g_mem_instant_wakes = 0;
	}

	// The system clock did not count the sleep; the RTC did.
	clock_resync();

	// If the RTC alarm is what woke the device there is no user: the automatic
	// shutdown deadline arrived, so it shuts down here, before the idle markers
	// restart. A user wake before the deadline leaves the alarm armed, and
	// turning the screen on disarms it a moment later.
	//
	// The deadline is read off CLOCK_BOOTTIME rather than the wall clock (see
	// g_rtc_alarm_boot_at), and a queued power press counts as a user: the
	// disarm below only runs on the next tick, so without that test a press
	// within a couple of seconds of the deadline would switch the device off in
	// the user's hand.
	pthread_mutex_lock(&g_lock);
	bool user_woke_it = g_power_button_pending;
	pthread_mutex_unlock(&g_lock);

	if (rc == 0 && g_rtc_alarm_armed && !user_woke_it && (int32_t)(boottime_ms() - g_rtc_alarm_boot_at) >= 0) {
		power_auto_off_now("RTC wake after mem: the idle time has run out");
	}

	// No recovery of the old stream: there is nothing left to recover -- the
	// freeze closed everything before the suspend, and the next play is a fresh
	// start already armed.

	// A full idle wait again before the next sleep, and nothing else. The
	// automatic shutdown's own marker is deliberately left alone: the wake that
	// matters here is the RTC's, which is no sign of life, and restamping it
	// would push the shutdown out by a whole period on every suspend. That
	// shutdown counts on CLOCK_BOOTTIME, which counted the sleep; a real user
	// wake stamps the marker through power_screen_on().
	g_mem_active_ms = lv_tick_get();
	g_screen_off_at = lv_tick_get();
	g_mem_last_attempt_ms = lv_tick_get();
	g_mem_skip_logged[0] = '\0';
}

// Every condition in one place, each of them logged, so the log explains why
// the device is not sleeping.
static void suspend_if_idle(uint32_t now, bool playing) {
	if (!g_mem_enabled || g_mem_blocked_this_dark || !g_cfg.power_state_path || g_screen_on) {
		return;
	}
	if (since(g_mem_active_ms, now) < g_mem_after_ms) {
		return; // not yet the full idle wait (see g_mem_active_ms)
	}
	if (since(g_mem_last_attempt_ms, now) < 30 * 1000) {
		return; // the last attempt gave up: do not hammer
	}
	if (playing) {
		mem_skip("music is playing");
		return;
	}
	// The last few percent of the battery. A suspended player cannot watch its
	// own gauge, so the sleep that saves a few percent of a full battery is
	// exactly what would cost the clean shutdown at one percent: the cell would
	// simply run out with the databases open. Below BATTERYGUARD_AWAKE_PERCENT
	// the device therefore stays awake, the screen dark as it was, until either
	// the cable goes in or the guard takes it down.
	if (batteryguard_holds_awake(battery_percent_cached(), g_usb_now)) {
		mem_skip("the battery is low: it could not switch itself off from a suspend");
		return;
	}
	// The panel may be dark while the scan worker owns the card, including
	// Smart Mix ranking and publication. Keep its I/O awake as well as
	// preventing the automatic shutdown; neither needs the backlight on.
	if (library_scan_running()) {
		mem_skip("the library job is active");
		return;
	}
	// Pause counts as a stopped state: the PCM is already released after five
	// seconds ("DAC powered down" in the log) and resuming always reopens the
	// device from scratch, route included, which is the path every unpause
	// exercises. What must not cross the suspend is a live ALSA object, not a
	// remembered position: that sits in RAM, and RAM is preserved.
	if (wifi_in_use()) {
		mem_skip("something is using the network");
		return;
	}
	// Busy first, so the log tells the truth: bluetooth_in_use() counts a job in
	// flight as use, and right after the park that job is this file's own.
	if (bluetooth_busy()) {
		mem_skip("Bluetooth is still shutting down");
		return;
	}
	if (bluetooth_in_use()) {
		mem_skip("something is using Bluetooth");
		return;
	}
	if (bluetooth_get_enabled()) {
		// Enabled but idle: the park takes it down now and the suspend goes on
		// the next round, the same way Wi-Fi is handled below.
		park_bluetooth_now();
		mem_skip("Bluetooth just switched off: mem starts on the next round");
		return;
	}
	// The cable is a reason on its own: a player on the charger stays awake
	// until it comes out.
	//
	// The charge limit is what the tick at the bottom of this file enforces, and
	// nothing runs while the SoC is suspended -- a player asleep on the charger
	// charges straight past the limit, and the release point three percent below
	// it is never seen either. Reaching the limit does not lift this: the level
	// falls again on its own, and only something still awake notices.
	//
	// With no limit set there is nothing to enforce, but the answer is the same,
	// because a cable is the one case where sleeping saves nothing that matters.
	if (usb_vbus_present()) {
		mem_skip("the charger is plugged in");
		return;
	}
	// A forced host role is not a reason to stay awake. The external USB DAC
	// setting makes the port the host for as long as it is switched on, which
	// is for ever -- and the cable has just answered that nothing is plugged
	// in, so there is no DAC to cut. A role left forced with the SoC asleep
	// would also be one the resume could not account for, so it is given back
	// here, on the way into the sleep; the setting is untouched and the port
	// is taken again a second after the wake. This has to come before the
	// "controller in use" test below, which it would otherwise trip.
	if (usbhostmode_active() && !usb_vbus_present()) {
		usbhostmode_release(false);
		if (usbhostprobe_active()) {
			// Restoration could not be confirmed: do not sleep on an override
			// that may not survive it.
			mem_skip("the USB host role could not be given back");
			return;
		}
	}

	// And what the cable is carrying: the card exported over USB, or a computer
	// feeding the DAC, both of which the suspend would cut. Below the cable
	// itself now, and kept because a host can hold the port without VBUS.
	if (usb_storage_active() || usbdac_is_active() || usbaudio_active() ||
		usbaudio_handover_pending() || usbhostprobe_active()) {
		mem_skip("the USB controller is in use or its host role is being restored");
		return;
	}
	// And ADB, which is the same cable carrying something. adbd survives the
	// suspend as a process, but the gadget goes down with the SoC and the host
	// loses the device: a shell left open on a desk dies at the sixty-second
	// mark, and from the outside that is "ADB switches itself off when the
	// screen goes dark". The cable has to be there -- ADB left on with nothing
	// plugged in is a setting, not a connection, and must not keep a device in
	// a pocket awake all night.
	//
	// adb_is_running() walks /proc, so it is asked only once the cable has
	// already answered yes.
	if (usb_vbus_present() && adb_is_running()) {
		mem_skip("ADB is on with the cable plugged in");
		return;
	}
	if (wifi_get_enabled()) {
		// Wi-Fi goes off now, but the suspend waits for a later tick: the SDIO
		// chip's teardown is asynchronous, and writing `mem` right after the
		// radio goes down leaves every suspend failing with the main thread
		// stuck in D on wait_on_page_bit. Thirty seconds between the two gives
		// the driver time to settle.
		park_wifi_now();
		mem_skip("Wi-Fi just switched off: mem starts on the next round");
		return;
	}

	suspend_to_ram();
}

// ---------------------------------------------------------------------------
// What still runs with the panel dark
//
// Pausing the refresh timer and the animation timer at the blank is not enough
// on its own. These keep firing otherwise, and each firing wakes the CPU:
//
//   - LVGL's input-read timer, every 30 ms. lv_indev_enable(false) makes the
//     callback return immediately, but the timer still fires, and every firing
//     is a full pass of lv_timer_handler() and a return trip through the main
//     loop. Thirty-three wake-ups a second to decide there is nothing to read.
//   - the status bar's clock, radio and battery timers, painting a bar nobody
//     can see;
//   - the player page's progress timer, moving a slider nobody can see;
//   - the screensaver's own clock, redrawing a screensaver that is already in
//     the framebuffer and is not being scanned out.
//
// None of them has any effect while the panel is off, because nothing is
// presented. So they are all paused at the blank and started again at the
// wake, where each is also made ready so it runs once immediately rather than
// showing a stale value for a whole period.
//
// A page registers its timer here once and then forgets about it; power.c
// never looks at what the timer does.
// ---------------------------------------------------------------------------
// About fourteen pages register a timer, and the three games add three more when
// they are first opened. The registry never gives a slot back, so it is sized for
// every timer that can exist in one run, not for the pages on screen at a time.
#define STANDBY_TIMERS_MAX 24
static lv_timer_t *g_standby_timers[STANDBY_TIMERS_MAX];
// 0 = paused outright while the panel is dark. Anything else = kept running,
// at that period instead of its own. A timer that only paints can be stopped;
// one that also carries state the device needs in standby -- the battery poll
// drives the status LED, and the LED has to go out on its own after twenty
// seconds and turn red on a charger -- must merely be slowed down.
static uint32_t g_standby_timer_slow_ms[STANDBY_TIMERS_MAX];
static uint32_t g_standby_timer_normal_ms[STANDBY_TIMERS_MAX];
// Whether each one was actually running when the panel went dark. A registered
// timer is not necessarily live -- the screensaver's clock only runs while the
// screensaver is up -- and resuming one that was deliberately stopped would
// quietly start it painting a hidden page for ever.
static bool g_standby_timer_was_running[STANDBY_TIMERS_MAX];
static int g_standby_timer_count;

static void standby_register(lv_timer_t *timer, uint32_t slow_ms) {
	if (!timer) {
		return;
	}
	for (int i = 0; i < g_standby_timer_count; i++) {
		if (g_standby_timers[i] == timer) {
			g_standby_timer_slow_ms[i] = slow_ms; // last word wins
			return;
		}
	}
	if (g_standby_timer_count >= STANDBY_TIMERS_MAX) {
		fprintf(stderr, "power: no room to register another standby timer\n");
		return;
	}
	g_standby_timers[g_standby_timer_count] = timer;
	g_standby_timer_slow_ms[g_standby_timer_count] = slow_ms;
	g_standby_timer_count++;
}

void power_pause_in_standby(lv_timer_t *timer) { standby_register(timer, 0); }

void power_slow_in_standby(lv_timer_t *timer, uint32_t standby_period_ms) {
	standby_register(timer, standby_period_ms ? standby_period_ms : 1);
}

// LVGL's input-read timers, one per input device.
static void indev_timers_set_paused(bool paused) {
	lv_indev_t *indev = lv_indev_get_next(NULL);
	while (indev) {
		lv_timer_t *t = lv_indev_get_read_timer(indev);
		if (t) {
			if (paused) {
				lv_timer_pause(t);
			} else {
				lv_timer_resume(t);
			}
		}
		indev = lv_indev_get_next(indev);
	}
}

static void standby_timers_set_paused(bool paused) {
	for (int i = 0; i < g_standby_timer_count; i++) {
		lv_timer_t *t = g_standby_timers[i];
		if (!t) {
			continue;
		}

		if (g_standby_timer_slow_ms[i] != 0) {
			// Slowed, not stopped.
			if (paused) {
				g_standby_timer_normal_ms[i] = t->period; // opaque type, reached via lv_timer_private.h
				lv_timer_set_period(t, g_standby_timer_slow_ms[i]);
			} else if (g_standby_timer_normal_ms[i]) {
				lv_timer_set_period(t, g_standby_timer_normal_ms[i]);
				lv_timer_ready(t); // catch up at once on the way back
			}
			continue;
		}

		if (paused) {
			g_standby_timer_was_running[i] = !lv_timer_get_paused(t);
			if (g_standby_timer_was_running[i]) {
				lv_timer_pause(t);
			}
		} else if (g_standby_timer_was_running[i]) {
			lv_timer_resume(t);
			lv_timer_ready(t); // do not show a stale clock for a whole period
		}
	}
}

// Called on the UI thread around a screen transition, and returning true if it
// took over the frame. The GUI hangs the screensaver off it; nothing here knows
// what it does.
static bool (*g_wake_hook)(void);

void power_set_wake_hook(bool (*cb)(void)) { g_wake_hook = cb; }

void power_screen_off(void) {
	waveform_set_screen_on(false); // told, but not a reason to stop -- see waveform.h
	if (!g_screen_on) {
		return;
	}
	g_screen_on = false;
	// A level check belongs to the visible meter. An explicit recording can
	// keep running in a pocket even when the backlight times out.
	tape_rec_status_t tape;
	taperecorder_status(&tape);
	if (!tape.record && (tape.state == TAPE_REC_OPENING || tape.state == TAPE_REC_MONITORING)) {
		taperecorder_request_stop();
	}
	g_screen_off_at = lv_tick_get();
	// The screen going dark opens a new idle window: the standby countdown
	// starts here, unless activity keeps pushing it back.
	g_mem_active_ms = g_screen_off_at;

	// Written right before the blank, either way round: the touch driver reads
	// this flag when the blank reaches it, and chooses doze or a full
	// power-off from it. Off has to be written too, not merely left as the
	// settings page last put it, or the controller dozes on a night when
	// nothing is listening for the gesture.
	power_set_double_tap_wake(g_double_tap_wake);

	set_indevs_enabled(false); // no touch events into LVGL while the panel is down
	panel_touch_flush();
	fade_to(BRIGHTNESS_MIN);   // smooth dim down

	// The panel goes down with the screen, unless a Bluetooth stream is playing
	// (see the note over panel_hold_wanted(): it is the panel's power-up, not
	// its power-down, that a waking user hears). The backlight is taken to zero
	// either way, and that is all of the screen going dark the user sees.
	if (panel_hold_wanted(g_screen_off_at)) {
		g_panel_held = true;
		printf("power: screen off with the panel kept powered for the Bluetooth stream\n");
	} else {
		g_panel_held = false;
		screen_power(false);
	}

	// Off is always a true zero, not the fade's floor or a configured wake
	// hold. Leave the driver's saved level dark too, so an unblank cannot
	// restore a visible reset frame. The user's level is retained separately
	// in g_cfg.brightness and restored through the PWM endpoint guard on wake.
	backlight_black();
#ifdef HOST_WEB_EMU
	webemu_notify_screen(false);
#endif

	// Release direct-fb video before the wake hook renders the screensaver.
	videoplayer_ui_suspend();

	// With the panel dark, draw what the next wake should open on straight
	// into the framebuffer. Unblanking presents whatever the framebuffer
	// already holds, and it holds the last thing drawn, so without this the
	// page underneath flashes up before the screensaver however early the wake
	// hook runs. Done here it costs one invisible frame and the wake shows the
	// right thing from its very first scan-out.
	if (g_wake_hook && g_wake_hook()) {
		lv_obj_invalidate(lv_layer_top());
		lv_obj_t *scr = lv_screen_active();
		if (scr) {
			lv_obj_invalidate(scr);
		}
		lv_refr_now(g_disp);
	}

	// Stop rendering entirely while the panel is dark (physical buttons live
	// on their own threads, so they are still handled by the state machine).
	if (g_refr_timer) {
		lv_timer_pause(g_refr_timer);
	}

	// And stop reading input through LVGL. The touch controller is powered down
	// with the panel and the double-tap wake arrives on the button threads, so
	// this timer has nothing left to do.
	indev_timers_set_paused(true);

	// Everything that only paints: the status bar, the progress slider, the
	// screensaver's clock.
	standby_timers_set_paused(true);

	// And stop the animations with it. LVGL's animation timer runs every ~33 ms
	// for as long as any animation is alive, and the scrolling titles in the
	// player and the control centre are set to repeat for ever -- thirty
	// wake-ups a second computing positions for text nobody can see. They pick
	// up again on the way back.
	lv_timer_t *anim_timer = lv_anim_get_timer();
	if (anim_timer) {
		lv_timer_pause(anim_timer);
	}

	led_set_standby(true); // the LED standby option keys off this

	// The screen going dark is the natural moment to write the time down: a
	// battery pulled out while the device sits in standby then costs a few
	// seconds of clock, not however long was left on the slow timer.
	clock_remember();

	fprintf(stderr, "power: screen off\n");
}

// Paints the whole interface into the framebuffer once: every layer made
// dirty, then an explicit refresh -- which draws even while the refresh timer
// is paused. No wake kick of its own, because a panel that has been blanked
// needs one and a panel that has not is left alone: see wake_repaint() below.
static void repaint_now(void) {
	lv_obj_t *scr = lv_screen_active();
	if (scr) {
		lv_obj_invalidate(scr);
	}
	lv_obj_invalidate(lv_layer_top());
	lv_refr_now(g_disp);
}

// The same, inside the display's own wake kick, the one that puts the video
// mode and the scan-out back after a blank (see display_wake_begin).
static void wake_repaint(void) {
	display_wake_begin(g_disp);
	repaint_now();
	display_wake_end(g_disp);
}

// The panel up, the screen still dark and staying dark: a stream started
// behind a blanked panel, which is the state a user resumes from the
// headphones in a pocket. Done here rather than at the wake because the wake is
// the one moment the panel's power-up must not land on -- see the note over
// panel_hold_wanted().
//
// The frame is pushed after the unblank, and its being lost is acceptable in a
// way it is not at a wake: nothing is visible behind a backlight at zero, and
// the wake that follows repaints anyway. That is also why there is no settle
// window here -- it would only delay the start of the music.
static void panel_up_in_the_dark(void) {
	screen_power(true);
	wake_repaint();
	backlight_black(); // an unblank may leave the PWM where the driver had it
	g_panel_held = true;
	printf("power: the panel is kept powered while the Bluetooth stream plays\n");
}

// Keeps the panel's power state following the stream while the screen is dark:
// up while something is playing (however it got started), and put back down
// once nothing is, so the milliwatts are only spent for as long as the stream
// lasts. Called from the power tick; the screen-off and the wake own the state
// while the screen is up.
static void panel_hold_tick(uint32_t now) {
	if (g_screen_on) {
		return;
	}
	bool wanted = panel_hold_wanted(now);
	if (wanted && !g_panel_held) {
		panel_up_in_the_dark();
	} else if (!wanted && g_panel_held) {
		g_panel_held = false;
		screen_power(false);
		backlight_black();
		printf("power: nothing is playing over Bluetooth; the panel is powered down again\n");
	}
}

void power_screen_on(void) {
	waveform_set_screen_on(true);
	if (g_screen_on) {
		return;
	}
	g_screen_on = true;
	uint32_t wake_started = monotonic_ms();
	// Read once, at the top: the branch below clears it, and the log line at
	// the end has to be able to say which wake this was.
	const bool panel_was_held = g_panel_held;

	// And disarms the automatic-shutdown RTC alarm: there is a user. The
	// shutdown timer goes back to zero here and stays there until the screen is
	// dark again -- that is what makes it a shutdown timer rather than a
	// stopwatch that happens to notice the screen.
	rtc_alarm_disarm();
	g_last_active_boot_ms = boottime_ms();

	// A new dark spell gets a clean slate: whatever went wrong with the last
	// suspend, the countdown starts again the next time the screen goes off.
	g_mem_blocked_this_dark = false;
	g_mem_instant_wakes = 0;

	// The level the screen comes back at is the one the user chose, however dim.
	// No too-dim floor is applied here: that guess belongs at init, where the
	// stored level is adopted from the panel (see power_init). Applied here it
	// would overwrite a deliberate setting on every screen-off/on, while a
	// reboot -- which reads the setting and never passes through here -- would
	// honour it.

	// The clock first: the screen is about to show it, and a screen-off spell
	// may well have included a suspend the system clock did not count.
	clock_resync();

	// Before anything is drawn: whatever wants to own the first frame of the
	// wake (the screensaver) is raised here, while the panel is still blank.
	// Called after the wake repaint, it would show the page underneath for a
	// split second before appearing.
	if (g_wake_hook) {
		(void)g_wake_hook();
	}

	// --- The wake, in the order this panel needs it -----------------------
	//
	// The backlight goes down first and stays down until the picture has
	// reached the glass. Nothing below is meant to be visible before the backlight
	// is restored, so the panel may be white and the controller may still be
	// waking up: what matters is that the level comes back over the *picture*,
	// never over the panel's reset white (see WAKE_PANEL_SETTLE_MS).
	//
	// A held panel is dark at a true zero and stays there: its hold level is
	// the one a blanked panel is allowed to be *looked at through*, and this
	// one is holding a picture the whole time.
	if (panel_was_held) {
		backlight_black();
	} else {
		backlight_hold();
	}

	// Resume the timers first, so the one frame we draw below has the right
	// time, battery, playback position and audio-output state.
	standby_timers_set_paused(false);

	// The jack poll is slowed while the screen is dark. Read it synchronously
	// before the repaint, so an unplugged headphone cannot survive in the
	// first status-bar frame after wake.
	topbar_refresh_audio_outputs();

	if (g_refr_timer) {
		lv_timer_resume(g_refr_timer);
	}
	lv_timer_t *anim_timer = lv_anim_get_timer();
	if (anim_timer) {
		lv_timer_resume(anim_timer);
	}

	// Unblank: the panel resets to white, re-initialises and re-arms the
	// controller's scan-out. Keep the backlight held down through that init;
	// unlike an ordinary refresh, the frame has to be pushed after the panel
	// is listening or the SLCD silently loses it.
	//
	// A panel that was never blanked needs none of that, and must not be given
	// it: see the note over panel_hold_wanted(). Its glass still holds the frame
	// the screen went dark on, so the wake is one repaint -- the page underneath
	// may have changed while nobody was watching -- and then the light.
	if (panel_was_held) {
		g_panel_held = false;
		// No wake kick: the mode and the scan-out were never torn down, and
		// re-arming them on a panel that is still running is a change to the
		// timing of a live display for no reason.
		repaint_now();
		// One scan-out, so the level comes up over the frame just drawn rather
		// than over the one it replaced. One and not the blanked path's two:
		// this panel never stopped scanning, and nothing was reset to be waited
		// out.
		(void)display_wait_vsync(1);
	} else {
		screen_power(true);

		// Say so if the unblank lit the backlight on its way through. The read is
		// taken before the hold below overwrites it, and it is the one part of the
		// wake that cannot be seen from the outside: a level restored here is what
		// a white flash under the protection used to be.
		if (g_cfg.brightness_path) {
			long lit = read_long_from_file(g_cfg.brightness_path);
			if (lit > g_wake_hold_level) {
				printf("power: wake: the unblank left the backlight at %ld (hold %ld)\n", lit, g_wake_hold_level);
			}
		}

		// The hold again at once -- then leave the panel dark through its full
		// init window and a small safety margin. Drawing once, after that window,
		// avoids spending two full-screen renders on the single-core audio path
		// while still ensuring the SLCD gets a frame after it is ready.
		if (g_cfg.blank_path) {
			backlight_hold_for(WAKE_PANEL_SETTLE_MS + WAKE_PANEL_MARGIN_MS);
		}
		wake_repaint();

		// Hold at zero until the controller has carried the fresh frame out to
		// the panel -- the moment before this is when the reset white could show.
		backlight_hold_until_panel_shows();
	}
	// The picture is on the glass. Restore brightness in one write rather than
	// adding a visible fade to every wake. Do not shorten the guarded panel
	// initialization above: that would expose its white reset frame.
	backlight_write(g_cfg.brightness);
#ifdef HOST_WEB_EMU
	webemu_notify_screen(true);
#endif
	fprintf(stderr, "power: wake visible after %ums%s\n",
			(unsigned)(monotonic_ms() - wake_started), panel_was_held ? " (panel kept)" : "");

	panel_touch_flush();
	set_indevs_enabled(true);
	indev_timers_set_paused(false);
	lv_display_trigger_activity(g_disp);
	// A touch gesture can wake the panel without going through the queued
	// power-button path. Keep the explicit activity clock in step as well: the
	// screensaver's idle policy uses it while its lock screen is visible.
	power_notify_activity();

	// Resume direct-fb video if it was suspended for screen off and the
	// screensaver is not holding the screen.
	if (videoplayer_ui_is_suspended() && !screensaver_is_visible()) {
		videoplayer_ui_resume();
	}

	// Radio restoration can involve slow hardware work and does not belong
	// between the power press and the first visible frame.
	unpark_radios();

	// The panel blank/unblank cycle can disturb shared clock or power
	// domains and leave the CS43198's volume register stale, which is
	// heard as distortion when the screen comes back on while music is
	// playing. Rewrite the DAC volume so the codec output is certain to
	// match the level the user chose. Harmless if nothing changed: the
	// write is idempotent.
	//
	// Skipped while the sound is going out over the air: the CS43198 is not in
	// that path at all, so there is no register of its to put back, and the call
	// is not free of the stream's side either -- it ends in a write to bluealsa's
	// PCM object, through the same daemon that is encoding the track, which is
	// the one thing a wake must not do while the music plays. The Bluetooth
	// receiver is not this case: there the DAC is playing, and the rewrite is
	// exactly what it is for.
	//
	// And skipped over the USB-C port, for a reason of its own: that call is
	// the whole volume chain for whatever the sound is leaving through, and
	// the USB device's own control is at the end of it. It rewrites the
	// CS43198 -- which is not in that path -- and then re-parks the dongle's
	// control, and both writes land in the middle of a live stream. The CS43198
	// has a register worth putting back after a blank; a dongle on the USB bus
	// was never blanked, never lost its power, and has nothing to restore.
	if (!audio_output_is_bluetooth() && !usbaudio_active()) {
		set_volume_percent(get_volume_percent());
	}

	led_set_standby(false);

	fprintf(stderr, "power: screen on (brightness=%ld, wake %ums%s)\n", g_cfg.brightness,
			(unsigned)(monotonic_ms() - wake_started), panel_was_held ? ", panel kept" : "");
}

void power_toggle_screen(void) {
	if (g_screen_on) {
		power_screen_off();
	} else {
		power_screen_on();
	}
}

bool power_screen_is_on(void) { return g_screen_on; }

// Powers the Bluetooth chip down. Called once at startup, on a player whose
// Bluetooth switch is off: the init scripts leave the whole stack running even
// though nothing here talks to it.
void power_bluetooth_off(void) {
	if (g_bt_powered_down) {
		return;
	}
	g_bt_powered_down = true;
	fprintf(stderr, "power: switching off the Bluetooth the init script left running\n");
	bluetooth_power_down_stack();
}

// ---------------------------------------------------------------------------
// The battery's two ends
//
// Five percent warns, one percent switches the player off, and both are driven
// from this tick -- which runs whether the screen is on, dark, or playing
// something. That is the whole reason the guard lives here and not on the
// status bar's poll: the status bar is not there in standby.
//
// The reading is the one the status bar's poll already refreshed (the gauge is
// read every second while the screen is up and every two while it is dark), so
// this costs no sysfs traffic of its own. The cable is read directly, because
// the question is whether the player is being run by the charger -- not whether
// a charge is going in, which a battery held at the configured limit answers
// with a no while the cable is still carrying the player.
// ---------------------------------------------------------------------------
static batteryguard_t g_battery_guard;

// A warning that had to wake the panel is a warning on borrowed time: the
// screen goes back to dark once the card has been read, and not only when the
// screen-off setting happens to be on. The user touching anything cancels it.
#define LOW_BATTERY_WAKE_MS 10000
static uint32_t g_low_battery_woke_at;

static int battery_percent_cached(void) {
	const char *text = read_battery_percent();
	if (!text || text[0] < '0' || text[0] > '9') {
		return -1; // "!!", or whatever the gauge is not saying
	}
	int value = atoi(text);
	if (value < 0) {
		return 0;
	}
	return value > 100 ? 100 : value;
}

static void battery_guard_tick(void) {
	int percent = battery_percent_cached();
	batteryguard_action_t action = batteryguard_step(&g_battery_guard, percent, g_usb_now);

	if (action == BATTERYGUARD_WARN) {
		printf("power: battery at %d%% -- warning\n", percent);
		if (!g_screen_on) {
			// A warning nobody can see is not one. The wake is the ordinary
			// one, screensaver and all, and the card goes over it. It is put
			// down again below once it has been read -- a warning that leaves
			// the panel lit for the rest of the discharge costs more than the
			// percent it is about.
			power_screen_on();
			g_low_battery_woke_at = lv_tick_get();
		}
		led_notify_low_battery();
		gui_notify_battery_low();
		return;
	}

	if (action == BATTERYGUARD_SHUTDOWN) {
		// The ordinary way down, the same as the menu's Power off: position
		// written, databases closed, card unmounted. Which is the whole point
		// of doing this at one percent rather than at none.
		char why[64];
		snprintf(why, sizeof(why), "the battery is at %d%%", percent);
#ifdef HOST_BUILD
		// Nothing to protect on a PC, and `poweroff` there would stop the
		// developer's own machine: say what the device would do and carry on.
		printf("power: %s -- the player would switch itself off here\n", why);
		fflush(stdout);
#else
		power_auto_off_now(why);
#endif
	}
}

// The panel the warning woke, put back down. A press or a touch is the user
// taking over: the warning has been read, and what happens next is theirs.
static void low_battery_wake_expire(uint32_t now, uint32_t input_idle) {
	if (!g_low_battery_woke_at) {
		return;
	}
	if (input_idle < 1000) {
		g_low_battery_woke_at = 0;
		return;
	}
	if ((int32_t)(now - (g_low_battery_woke_at + LOW_BATTERY_WAKE_MS)) < 0) {
		return;
	}
	g_low_battery_woke_at = 0;
	if (g_screen_on) {
		printf("power: the low battery warning is over -- screen off again\n");
		power_screen_off();
	}
}

static void power_timer_cb(lv_timer_t *timer) {
	(void)timer;
	uint32_t now = lv_tick_get();

	// 1. consume a queued power-button short-press
	bool btn;
	pthread_mutex_lock(&g_lock);
	btn = g_power_button_pending;
	g_power_button_pending = false;
	pthread_mutex_unlock(&g_lock);

	if (btn) {
		if ((int32_t)(now - g_ignore_button_until) >= 0) {
			power_toggle_screen();
		}
		power_notify_activity(); // a power press always counts as activity
		lv_display_trigger_activity(g_disp);
		now = lv_tick_get();
	}

	// 2. music playing keeps resetting the suspend clock (but not the screen
	//    clock -- the screen still dims while a track plays untouched)
	// A live stream goes out through audio_external_*, which audio.c's own
	// status knows nothing about -- so without the second half of this the
	// automatic shutdown would count a playing radio as an idle device and
	// switch it off mid-broadcast.
	//
	// The Bluetooth receiver is the third of those: the music is on a phone and
	// comes in over A2DP, so neither of the first two answers says anything
	// about it. Streaming rather than merely active, because the mode left on
	// with the phone paused is exactly the idle state the timer exists for.
	bool playing = (audio_get_status() == AUDIO_STATUS_PLAYING) || radio_is_playing() || btreceiver_is_streaming();
	if (playing) {
		g_last_playing_ms = now;
	}
	bool audio_busy = playing || taperecorder_active() || tapepads_active();

	// 3. idle computations
	uint32_t input_idle = input_idle_ms(now);

	// Any activity pushes the standby countdown back: something playing, a key
	// pressed recently, or the cable changing state. Pause is not activity (the
	// count advances and the device eventually suspends), and the short gap
	// between two tracks is far too brief to reach the timeout, so a suspend
	// cannot fall in the middle of a track change.
	bool usb_now = usb_vbus_present();
	g_usb_now = usb_now; // read once: the guard and the sleep rule below reuse it
	// Record a full/limited charge or an unplug edge, and add only this running
	// session to the on-time shown under System > About. The gauge is cached by
	// the status-bar poll, so this is not another sysfs read every 250 ms.
	// Active means the screen is on or audio is playing: the suspended hours
	// stay in the total on-time but never in the active figure.
	batteryhistory_tick(battery_percent_cached(), usb_now, power_get_charge_limit(), g_screen_on || audio_busy);
	bool usb_changed = g_usb_present_known && usb_now != g_usb_present_last;
	if (audio_busy || input_idle < POWER_TICK_MS * 2 || usb_changed) {
		g_mem_active_ms = now;
	}
	g_usb_present_last = usb_now;
	g_usb_present_known = true;

	// The automatic shutdown is a shutdown timer, and behaves like one: it is
	// held at zero for as long as the screen is on or the player is doing
	// something, and it counts only from the moment the screen goes dark with
	// nothing left to do. Turning the screen on puts it back to zero, wherever
	// it had got to.
	//
	// It counts on CLOCK_BOOTTIME, which keeps running while the SoC is
	// suspended, so a device that spends the wait asleep still switches off at
	// the right moment.
	if (g_screen_on || player_is_busy(audio_busy, input_idle)) {
		g_last_active_boot_ms = boottime_ms();
	}
	uint32_t off_idle_wall = boottime_ms() - g_last_active_boot_ms;

	// 4. auto screen-off after the configured input-idle timeout
	if (g_screen_on && g_cfg.screen_off_enabled && !g_screen_on_hold &&
		input_idle >= g_cfg.screen_off_timeout_ms) {
		// Say why. A screen that goes dark on its own is indistinguishable
		// from a crash unless the log records that it was the idle timer.
		printf("power: screen off after %u ms without input (timeout %u ms)\n", input_idle,
			   g_cfg.screen_off_timeout_ms);
		power_screen_off();
	}

	// 4a-ter-pre. the panel a warning woke, once it has been read
	low_battery_wake_expire(now, input_idle);

	// 4a-bis. the shutdown timer, once it has run out.
	//
	//     Before the suspend, not after it: on a tick where both are ready,
	//     suspending first would leave rtc_alarm_arm_for_auto_off() with a
	//     deadline already past, so it would arm nothing, that sleep would carry
	//     no alarm and the shutdown would slip by a whole period.
	if (g_auto_off_enabled && g_auto_off_ms > 0 && off_idle_wall >= g_auto_off_ms) {
		char why[64];
		snprintf(why, sizeof(why), "%u minutes idle", g_auto_off_ms / 60000u);
		power_auto_off_now(why);
	}

	// 4a-ter. the battery's last few percent. Before the radios and before the
	//         sleep: at one percent this does not return.
	battery_guard_tick();

	// 4a-bis-1. the panel, when a Bluetooth stream is what it is being held for:
	//           up while something plays, back down once nothing does. Both
	//           halves happen behind a dark screen, so neither is visible --
	//           what they buy is that the power-up does not land on the stream,
	//           and the milliwatts are only spent while it lasts.
	panel_hold_tick(now);

	// 4a-bis-1b. Both the Wi-Fi polling mitigation and AFH need to see an
	// incoming receiver link as well as outgoing headphone audio. Keep the
	// output-only bluetooth_audio_active() contract for routing callers.
	bool a2dp_link = bluetooth_a2dp_link_active();
	// Prefer reliable incoming audio when Wi-Fi is only idly associated. The
	// Wi-Fi worker disassociates without powering down the shared chip, and
	// restores only its own association when the receiver mode closes. Keep
	// Wi-Fi for actual network services and user-requested operations.
	wifi_set_receiver_priority(btreceiver_is_active(),
		config_get_int("bluetooth", "receiver_wifi_priority", 1) != 0 && !wifi_in_use());
	wifi_set_bluetooth_streaming(a2dp_link);
	bt_afh_follow_wifi(now, a2dp_link);

	// 4a-bis-2. the radios, a minute after the screen goes dark
	park_radios_if_idle(now);

	// 4a-bis-3. the real sleep, a minute after the screen goes dark. Stopped and
	//           off the network, the SoC halts the way the stock binary makes it
	//           halt.
	suspend_if_idle(now, audio_busy);

	// 4b. enforce the percentage limit: through the MP2731 control node or the
	//     V1 PMIC's charge-enable bit. Reassert PMIC voltage/current options too.
	apply_charge_limit();
	axpcharge_tick();

}

void power_notify_activity(void) {
	pthread_mutex_lock(&g_lock);
	g_last_button_activity_ms = lv_tick_get();
	pthread_mutex_unlock(&g_lock);
}

// On the UI thread: the press is taken now rather than at the timer's next
// tick, up to POWER_TICK_MS away.
static void power_button_now(void *unused) {
	(void)unused;
	if (g_power_timer) {
		lv_timer_ready(g_power_timer);
	}
}

void power_notify_power_button(void) {
	pthread_mutex_lock(&g_lock);
	g_power_button_pending = true;
	pthread_mutex_unlock(&g_lock);
	gui_post(power_button_now, NULL);
}

// --- Runtime configuration ---
void power_set_brightness(long value) {
	long max = brightness_max();
	if (value > max) {
		value = max;
	}
	if (value < BRIGHTNESS_MIN) {
		value = BRIGHTNESS_MIN;
	}
	g_cfg.brightness = value;
	if (g_screen_on) {
		backlight_write(value); // instant (no fade) for a live settings adjustment
	}
}

long power_get_brightness(void) { return g_cfg.brightness; }
long power_get_max_brightness(void) { return brightness_max(); }

void power_hold_screen_on(bool hold) {
	g_screen_on_hold = hold;
	if (!hold) {
		// The hold was released after minutes of untouched screen (a library
		// scan, the power menu): without resetting the idle clocks here the
		// screen-off timer would fire on the very next tick, blanking the
		// panel the moment the long job announces it has finished.
		power_notify_activity();
		if (g_disp) {
			lv_display_trigger_activity(g_disp);
		}
	}
}

// Double-tap-to-wake: the touch controller's gesture mode, the same sysfs
// switch the stock player writes (echo on/off > .../gesture_sw, decompile
// FUN_00481fc0). With it on, blanking the panel leaves the controller
// listening for a double tap, which it reports as a power-key press -- the
// button threads then wake the screen exactly as the real power key would.
#define GESTURE_WAKE_NODE "/sys/devices/i2c-1/1-0014/gesture_sw"

bool power_double_tap_wake_enabled(void) { return g_double_tap_wake; }

bool power_double_tap_wake_supported(void) {
	static int answer = -1;
	if (answer < 0) {
		const sysinfo_model_t *model = sysinfo_model();
		answer = model ? model->tap_wake : access(GESTURE_WAKE_NODE, F_OK) == 0;
	}
	return answer != 0;
}

void power_set_double_tap_wake(bool enabled) {
	if (!power_double_tap_wake_supported()) {
		g_double_tap_wake = false;
		return;
	}
	g_double_tap_wake = enabled;
	FILE *f = fopen(GESTURE_WAKE_NODE, "w");
	if (!f) {
		printf("power: gesture node %s not writable\n", GESTURE_WAKE_NODE);
		return; // host build, or an unexpected firmware: nothing to switch
	}
	fputs(enabled ? "on" : "off", f);
	fclose(f);
	printf("power: double-tap wake %s\n", enabled ? "on" : "off");
}

void power_set_screen_off_enabled(bool enabled) { g_cfg.screen_off_enabled = enabled; }
void power_set_screen_off_timeout(uint32_t ms) { g_cfg.screen_off_timeout_ms = ms; }

void power_get_config(power_config_t *out) {
	if (out) {
		*out = g_cfg;
	}
}

void power_init(const power_config_t *cfg, lv_display_t *disp) {
	g_cfg = *cfg;
	g_disp = disp;
	g_refr_timer = disp ? lv_display_get_refr_timer(disp) : NULL;
	g_screen_on = true;

	// discover the panel's maximum backlight level
	g_max_brightness = g_cfg.max_brightness_path ? read_long_from_file(g_cfg.max_brightness_path) : -1;

	// How dark a wake holds the backlight: a true zero by default (see
	// WAKE_HOLD_LEVEL_DEFAULT). [screen] wake_hold_level in device_config.ini
	// overrides it, for a board whose driver misbehaves with the PWM stopped:
	// 1 restores the older floor-level hold.
	g_wake_hold_level = config_get_int("screen", "wake_hold_level", WAKE_HOLD_LEVEL_DEFAULT);
	if (g_wake_hold_level < 0) {
		g_wake_hold_level = 0;
	}
	if (g_wake_hold_level >= BRIGHTNESS_ON_FLOOR) {
		g_wake_hold_level = BRIGHTNESS_ON_FLOOR - 1; // never a level the panel is meant to be seen at
	}

	// if no explicit on-brightness was configured, adopt whatever the panel is
	// currently set to (falling back to max). Never adopt a too-dim value: a
	// prior run may have exited with the screen off, leaving the panel at MIN --
	// adopting that would make the screen appear black once turned "on".
	if (g_cfg.brightness < BRIGHTNESS_MIN) {
		long cur = g_cfg.brightness_path ? read_long_from_file(g_cfg.brightness_path) : -1;
		g_cfg.brightness = cur >= BRIGHTNESS_ON_FLOOR ? cur : brightness_max();
	}
	// A level saved under an older, lower floor is raised to today's, so no
	// device starts up dimmer than the sliders can be set to.
	if (g_cfg.brightness < power_get_min_brightness()) {
		g_cfg.brightness = power_get_min_brightness();
	}
	if (g_cfg.brightness > brightness_max()) {
		g_cfg.brightness = brightness_max();
	}
	// The two cases that need this line, in one place. An ordinary boot may be
	// coming up over a panel a previous run left blanked, so the panel is
	// unblanked unconditionally. A boot out of the charging screen is the other
	// case: the panel was blanked at some point during this process, but the
	// charging screen has since put it back up in the order this file documents
	// (frame on the glass, then the light) with the charge frame still on the
	// fb pages -- re-writing UNBLANK here would reset the glass to white behind
	// a lit backlight, before the interface's first frame has been drawn.
	if (g_cfg.panel_up) {
		g_panel_blanked = false;
	} else {
		screen_power(true); // make sure the panel is unblanked (in case a prior run left it off)
	}
	backlight_write(g_cfg.brightness);


	uint32_t now = lv_tick_get();
	g_last_button_activity_ms = now;
	g_last_playing_ms = now;
	g_ignore_button_until = now;

	g_last_active_boot_ms = boottime_ms(); // the wall-clock idle marker starts now

	// Suspend to RAM: on by default, 60 seconds after the screen goes dark,
	// matching the stock binary's standby.
	// [power] standby_mem = 0 disables it; standby_mem_seconds sets the wait.
	g_mem_enabled = g_cfg.power_state_path && config_get_int("power", "standby_mem", 1) != 0;
	long mem_secs = config_get_int("power", "standby_mem_seconds", 60);
	g_mem_instant_wakes_max = (int)config_get_int("power", "standby_mem_max_instant", 2);
	if (g_mem_instant_wakes_max < 1) {
		g_mem_instant_wakes_max = 1;
	}
	if (mem_secs < 15) {
		mem_secs = 15; // any lower risks the device sleeping under the fingers
	}
	g_mem_after_ms = (uint32_t)mem_secs * 1000u;

	// The panel's power state follows a Bluetooth stream while the screen is
	// dark; see the note over panel_hold_wanted(). On by default, and the only
	// thing here that costs battery rather than saving it, so it is a switch:
	// [screen] panel_hold = 0 gets the old behaviour (and the stutter back).
	g_panel_hold_enabled = config_get_int("screen", "panel_hold", 1) != 0;

	// The radios go down on their own clock, not the Standby toggle's: they are
	// worth switching off whether or not the SoC is going to sleep.
	long park_secs = config_get_int("power", "radio_park_seconds", RADIO_PARK_AFTER_MS_DEFAULT / 1000);
	if (park_secs < 15) {
		park_secs = 15; // any lower and a pocket checked twice re-associates for nothing
	}
	g_radio_park_after_ms = (uint32_t)park_secs * 1000u;

	// A fresh discharge to guard: whatever was warned or ordered before this
	// process started belonged to the session that ended.
	g_battery_guard = (batteryguard_t){0};
	g_low_battery_woke_at = 0;

	// The charge history survives a shutdown, but begins a new powered-on
	// session here. Its BOOTTIME accounting includes suspend and excludes every
	// second during which the player is actually switched off.
	batteryhistory_init();

	g_power_timer = lv_timer_create(power_timer_cb, POWER_TICK_MS, NULL);

	printf("power: initialized (max_brightness=%ld, on=%ld, wake_hold=%ld, screen_off=%s/%ums, mem=%s/%lus)\n",
		   g_max_brightness, g_cfg.brightness, g_wake_hold_level, g_cfg.screen_off_enabled ? "on" : "off",
		   g_cfg.screen_off_timeout_ms, g_mem_enabled ? "TEST" : "no", (unsigned long)mem_secs);
}

bool power_radios_parked(void) { return g_wifi_parked || g_bt_parked; }
