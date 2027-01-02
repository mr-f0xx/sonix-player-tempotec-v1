// Regression test for issue #632: holding a volume or skip key must keep
// repeating for as long as the button is down (Sonix 1.8.1 reduced both to a
// single step). The production input thread is compiled in and driven with a
// virtual clock: clock_gettime() and poll() are wrapped at link time, so a
// hold of several seconds runs in milliseconds with no real sleeps.
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "src/gui/shell/gui.h"
#include "src/system/input/keymap.h"

// The plain-C LVGL stub has no lv_opa_t; system.c only includes GUI headers.
typedef unsigned char lv_opa_t;

int __real_clock_gettime(clockid_t which, struct timespec *ts);
int __real_poll(struct pollfd *fds, nfds_t nfds, int timeout);

static _Atomic uint64_t virt_ms = 1000000;

int __wrap_clock_gettime(clockid_t which, struct timespec *ts) {
	(void)which;
	uint64_t ms = atomic_load(&virt_ms);
	ts->tv_sec = (time_t)(ms / 1000);
	ts->tv_nsec = (long)((ms % 1000) * 1000000);
	return 0;
}

int __wrap_poll(struct pollfd *fds, nfds_t nfds, int timeout) {
	if (timeout < 0) {
		return __real_poll(fds, nfds, -1);
	}
	int ready = __real_poll(fds, nfds, 0);
	if (ready != 0) {
		return ready;
	}
	// Virtual time is moved by the test, one deadline at a time. Yield real
	// time so the input thread does not starve the test thread while waiting
	// for the next virtual deadline.
	usleep(100);
	return 0;
}

// ---- Observed actions from the production input thread ---------------------
static _Atomic int volume_steps;
static _Atomic int volume_total;
static _Atomic int scrub_steps;
static _Atomic int scrub_seconds;
static _Atomic int scrub_commits;
static _Atomic int scrub_committed;
static _Atomic int gui_keys[GUI_KEY_PLAYER + 1];
static _Atomic int power_menu_count;
static _Atomic int power_off_count;
static _Atomic int wake_count;
static _Atomic int power_activity_count;
static _Atomic int screenshot_count;
#define MAX_ACTION_TIMES 64
static uint32_t volume_ms[MAX_ACTION_TIMES];
static uint32_t scrub_ms[MAX_ACTION_TIMES];
static int volume_step_percent = 1;
static keymap_action_t test_keymap[KEYMAP_BTN_COUNT];

static uint32_t stub_now_ms(void) {
	struct timespec ts;
	assert(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
	return (uint32_t)ts.tv_sec * 1000 + (uint32_t)(ts.tv_nsec / 1000000);
}

static void reset_observations(void) {
	atomic_store(&volume_steps, 0);
	atomic_store(&volume_total, 0);
	atomic_store(&scrub_steps, 0);
	atomic_store(&scrub_seconds, 0);
	atomic_store(&scrub_commits, 0);
	atomic_store(&scrub_committed, 0);
	for (int i = 0; i <= GUI_KEY_PLAYER; i++) {
		atomic_store(&gui_keys[i], 0);
	}
	atomic_store(&power_menu_count, 0);
	atomic_store(&power_off_count, 0);
	atomic_store(&wake_count, 0);
	atomic_store(&power_activity_count, 0);
	atomic_store(&screenshot_count, 0);
	memset(volume_ms, 0, sizeof(volume_ms));
	memset(scrub_ms, 0, sizeof(scrub_ms));
}

// ---- Production input thread ----------------------------------------------
#include "src/system/device/system.c"

// ---- Stubs for the rest of the player -------------------------------------
void device_state_change_volume_percent(int delta) {
	int n = atomic_fetch_add(&volume_steps, 1);
	atomic_fetch_add(&volume_total, delta);
	if (n < MAX_ACTION_TIMES) {
		volume_ms[n] = stub_now_ms();
	}
}

int device_state_get_volume_percent(void) { return atomic_load(&volume_total); }

void device_state_get(device_state_t *out) {
	memset(out, 0, sizeof(*out));
	out->live = false;
	out->progress_total_secs = 600.0;
}

void device_state_scrub_by(double delta) {
	int n = atomic_fetch_add(&scrub_steps, 1);
	atomic_fetch_add(&scrub_seconds, (int)delta);
	if (n < MAX_ACTION_TIMES) {
		scrub_ms[n] = stub_now_ms();
	}
}

void device_state_scrub_commit(void) {
	atomic_store(&scrub_committed, atomic_load(&scrub_seconds));
	atomic_fetch_add(&scrub_commits, 1);
}

void gui_notify_key(gui_key_t key) {
	if (key >= 0 && key <= GUI_KEY_PLAYER) {
		atomic_fetch_add(&gui_keys[key], 1);
	}
}

void gui_notify_volume(int percent) { (void)percent; }
void gui_notify_power_menu(void) { atomic_fetch_add(&power_menu_count, 1); }
void gui_notify_power_off(void) { atomic_fetch_add(&power_off_count, 1); }
void power_notify_power_button(void) { atomic_fetch_add(&wake_count, 1); }
void power_notify_activity(void) { atomic_fetch_add(&power_activity_count, 1); }
bool power_screen_is_on(void) { return true; }
bool power_double_tap_wake_enabled(void) { return false; }
bool power_headset_keys_settling(void) { return false; }
bool screenshot_enabled(void) { return false; }
void screenshot_request(void) { atomic_fetch_add(&screenshot_count, 1); }
bool videoplayer_is_active(void) { return false; }

const sysinfo_model_t *sysinfo_model(void) { return NULL; }

int volumestep_delta(bool up) { return up ? volume_step_percent : -volume_step_percent; }

keymap_action_t keymap_get(keymap_button_t button) {
	return button >= 0 && button < KEYMAP_BTN_COUNT ? test_keymap[button] : KEYMAP_ACTION_NONE;
}

bool keymap_double_enabled(void) { return false; }
keymap_button_t keymap_double_button(void) { return KEYMAP_BTN_COUNT; }
keymap_action_t keymap_double_action(void) { return KEYMAP_ACTION_NONE; }

void hook_clicks_press(hook_clicks_t *h, uint32_t now_ms) { (void)h; (void)now_ms; }
void hook_clicks_cancel(hook_clicks_t *h) { (void)h; }
int hook_clicks_timeout(const hook_clicks_t *h, uint32_t now_ms) { (void)h; (void)now_ms; return -1; }
bool hook_clicks_expired(const hook_clicks_t *h, uint32_t now_ms) { (void)h; (void)now_ms; return false; }
hook_gesture_t hook_clicks_take(hook_clicks_t *h) { (void)h; return HOOK_GESTURE_NONE; }

audio_status_t audio_get_status(void) { return 0; }
int audio_init() { return 0; }
void audio_stop_and_wait(int timeout_ms) { (void)timeout_ms; }
void audiobookdb_close(void) { }
bool audiobookdb_open(const char *db_path) { (void)db_path; return 0; }
bool audiobookdb_reopen_if_replaced(void) { return 0; }
bool bluetooth_get_enabled(void) { return 0; }
void bootpic_set_root(const char *card_root) { (void)card_root; }
void btlog_card_attach(const char *sd_root) { (void)sd_root; }
void btlog_card_release(void) { }
bool btplayer_command_is_duplicate(void) { return 0; }
void cover_cache_reopen_if_replaced(void) { }
void cover_set_cache_dir(const char *sd_root) { (void)sd_root; }
void device_state_note_storage_gone(void) { }
void dlna_set_root(const char *sd_root) { (void)sd_root; }
void eq_presets_set_dir(const char *sd_root) { (void)sd_root; }
void gbdb_set_root(const char *sd_root) { (void)sd_root; }
void geniusdb_close(void) { }
bool geniusdb_open(const char *path) { (void)path; return 0; }
void glassbg_set_root(const char *card_root) { (void)card_root; }
void jellyfincache_set_root(const char *sd_root) { (void)sd_root; }
void lastfm_reload_keys(void) { }
bool library_card_returned(const char *root) { (void)root; return 0; }
void library_close(void) { }
bool library_open(const char *db_path) { (void)db_path; return 0; }
bool library_reopen_if_replaced(void) { return 0; }
void logging_attach_sd(const char *sd_root) { (void)sd_root; }
void logging_flush(void) { }
void logging_resume_after_usb(void) { }
void logging_suspend_for_usb(void) { }
void mseb_presets_set_dir(const char *sd_root) { (void)sd_root; }
void networkmusic_release_card(void) { }
void peq_presets_set_dir(const char *sd_root) { (void)sd_root; }
void playlists_init(const char *sd_root) { (void)sd_root; }
void podcastbookmark_set_root(const char *sd_root) { (void)sd_root; }
void podcastcache_set_root(const char *sd_root) { (void)sd_root; }
void podcastcatcher_card_changed(void) { }
void podcastplayed_reload_if_replaced(void) { }
void podcastplayed_set_root(const char *sd_root) { (void)sd_root; }
void podcastsubs_reload_if_replaced(void) { }
void podcastsubs_set_root(const char *sd_root) { (void)sd_root; }
void qobuzcache_set_root(const char *sd_root) { (void)sd_root; }
void radio_store_close(void) { }
bool radio_store_open(const char *sd_root) { (void)sd_root; return 0; }
void radio_store_reopen_if_replaced(void) { }
char *read_file_content(const char *filename) { (void)filename; return 0; }
void screensaver_set_card_root(const char *root) { (void)root; }
void sonixlink_set_card_root(const char *path) { (void)path; }
void sonixlink_set_db_path(const char *path) { (void)path; }
void sonixlink_set_thumbs_path(const char *path) { (void)path; }
void soundcloudcache_set_root(const char *sd_root) { (void)sd_root; }
bool streamkeys_load_card(const char *card_root) { (void)card_root; return 0; }
int sysserver_mount(const char *device, const char *mount_point) { (void)device; (void)mount_point; return 0; }
int sysserver_umount(const char *mount_point) { (void)mount_point; return 0; }
void tapepads_finish(void) { }
void tapepads_release_card(void) { }
void taperecorder_finish(void) { }
void thread_be_background(const char *name) { (void)name; }
void tidalcache_set_root(const char *sd_root) { (void)sd_root; }
bool usb_storage_active(void) { return 0; }
bool usbhostmode_release(bool clear_setting) { (void)clear_setting; return 0; }
void videoplayer_seek(double delta_sec) { (void)delta_sec; }
void videoplayer_toggle_pause(void) { }
void waveform_set_cache_dir(const char *sd_root) { (void)sd_root; }
void wifitransfer_release_card(void) { }

// ---- Test harness ---------------------------------------------------------
static int key_pipe[2] = {-1, -1};

static int start_test_input(bool headset) {
	assert(pipe(key_pipe) == 0);
	start_input_thread_fd("test-keyboard", headset, key_pipe[0]);
	return key_pipe[1];
}

static void send_key(int fd, int code, int value) {
	struct input_event ev = {.type = EV_KEY, .code = (unsigned short)code, .value = value};
	assert(write(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev));
}

static void wait_until(bool (*pred)(void), const char *what) {
	for (int i = 0; i < 20000; i++) {
		if (pred()) {
			return;
		}
		usleep(100);
	}
	fprintf(stderr, "timed out waiting for %s\n", what);
	assert(!"test timed out");
}

static int want_volume_n, want_scrub_n;
static bool want_volume_1(void) { return atomic_load(&volume_steps) >= 1; }
static bool want_volume_i(void) { return atomic_load(&volume_steps) >= want_volume_n; }
static bool want_scrub_i(void) { return atomic_load(&scrub_steps) >= want_scrub_n; }
static bool gui_key_player_opened(void) { return atomic_load(&gui_keys[GUI_KEY_PLAYER]) >= 1; }
static int want_activity;
static bool activity_seen(void) { return atomic_load(&power_activity_count) >= want_activity; }
static void press_and_wait(int fd, int code) {
	want_activity = atomic_load(&power_activity_count) + 1;
	send_key(fd, code, 1);
	wait_until(activity_seen, "press processed");
}

static void advance_to(uint32_t ms) { atomic_store(&virt_ms, ms); }

// With nothing held the input thread's poll has no deadline; a short real
// sleep lets it consume the release without moving virtual time.
static void settle(void) { usleep(20000); }

// Drive a held volume key one repeat deadline at a time.
static void hold_volume(int fd, int code, int expected_steps, int expected_delta_sign) {
	uint32_t press = stub_now_ms();
	send_key(fd, code, 1);
	wait_until(want_volume_1, "initial volume step");
	assert(volume_ms[0] - press == 0);
	advance_to(press + VOLUME_REPEAT_DELAY_MS);
	for (int i = 2; i <= expected_steps; i++) {
		want_volume_n = i;
		wait_until(want_volume_i, "next volume repeat");
		if (i < expected_steps) {
			advance_to(volume_ms[i - 1] + VOLUME_REPEAT_PERIOD_MS);
		}
	}
	send_key(fd, code, 0);
	settle();
	int steps = atomic_load(&volume_steps);
	int total = atomic_load(&volume_total);
	// The 1.8.1 regression stopped after the first repeat step.
	assert(steps == expected_steps);
	assert(total == steps * volume_step_percent * expected_delta_sign);
	assert(atomic_load(&gui_keys[expected_delta_sign > 0 ? GUI_KEY_VOL_UP : GUI_KEY_VOL_DOWN]) == steps);
	for (int i = 1; i < steps; i++) {
		assert(volume_ms[i] - volume_ms[i - 1] == (i == 1 ? VOLUME_REPEAT_DELAY_MS : VOLUME_REPEAT_PERIOD_MS));
	}
	printf("  hold volume %s: %d steps, total %+d%%\n",
		   expected_delta_sign > 0 ? "up" : "down", steps, total);
}

// Drive a held skip key one seek deadline at a time.
static void hold_seek(int fd, int code, int expected_steps, double sign, gui_key_t short_key) {
	press_and_wait(fd, code);
	uint32_t press = stub_now_ms();
	advance_to(press + SEEK_HOLD_MS);
	for (int i = 1; i <= expected_steps; i++) {
		want_scrub_n = i;
		wait_until(want_scrub_i, "next seek step");
		if (i < expected_steps) {
			advance_to(scrub_ms[i - 1] + SEEK_REPEAT_MS);
		}
	}
	send_key(fd, code, 0);
	settle();
	int steps = atomic_load(&scrub_steps);
	double total = atomic_load(&scrub_seconds);
	assert(steps == expected_steps);
	assert(total == sign * steps * 5.0);
	assert(atomic_load(&scrub_commits) == 1);
	assert(atomic_load(&scrub_committed) == (int)total);
	assert(atomic_load(&gui_keys[short_key]) == 0); // a hold is not a skip
	for (int i = 1; i < steps; i++) {
		assert(scrub_ms[i] - scrub_ms[i - 1] == SEEK_REPEAT_MS);
	}
	printf("  hold seek %+.0f: %d steps, committed %+.0fs\n", sign, steps, total);
}

static void test_hold_volume(int code, int expected_delta_sign) {
	reset_observations();
	int fd = start_test_input(false);
	hold_volume(fd, code, 24, expected_delta_sign);
	close(fd);
}

// On V1 the kernel reports the skip keys swapped (keymap_button_for_code), so
// KEY_PREVIOUSSONG is the physical next button and its action is NEXT.
static void test_hold_seek(int code, double sign, gui_key_t short_key) {
	reset_observations();
	int fd = start_test_input(false);
	hold_seek(fd, code, 7, sign, short_key);
	close(fd);
}

static void test_short_skip_is_not_a_seek(void) {
	reset_observations();
	int fd = start_test_input(false);
	press_and_wait(fd, KEY_PREVIOUSSONG);
	advance_to(stub_now_ms() + SEEK_HOLD_MS - 100);
	send_key(fd, KEY_PREVIOUSSONG, 0);
	settle();
	assert(atomic_load(&scrub_steps) == 0);
	assert(atomic_load(&scrub_commits) == 0);
	assert(atomic_load(&gui_keys[GUI_KEY_NEXT]) == 1);
	assert(atomic_load(&gui_keys[GUI_KEY_PREV]) == 0);
	puts("  short press next: skips once, no seek");
	close(fd);
}

// Repeating follows the mapped action, not the physical key: a skip button
// mapped to volume down must repeat volume down while held.
static void test_remapped_volume_repeats(void) {
	reset_observations();
	test_keymap[KEYMAP_BTN_NEXT] = KEYMAP_ACTION_VOLUME_DOWN;
	int fd = start_test_input(false);
	hold_volume(fd, KEY_PREVIOUSSONG, 24, -1);
	test_keymap[KEYMAP_BTN_NEXT] = KEYMAP_ACTION_NEXT;
	assert(atomic_load(&scrub_steps) == 0);
	puts("  remapped skip key -> volume down: 24 steps");
	close(fd);
}

// The headset remote volume keys repeat through the same thread.
static void test_headset_volume_repeats(void) {
	reset_observations();
	int fd = start_test_input(true);
	hold_volume(fd, KEY_VOLUMEUP, 24, 1);
	puts("  headset hold volume up: 24 steps");
	close(fd);
}

// The 1.8.1 Play hold must still open Now Playing exactly once and not repeat.
static void test_play_hold_still_opens_player(void) {
	reset_observations();
	int fd = start_test_input(false);
	press_and_wait(fd, KEY_PLAYPAUSE);
	advance_to(stub_now_ms() + PLAY_HOLD_MS);
	wait_until(gui_key_player_opened, "Play hold opening Now Playing");
	send_key(fd, KEY_PLAYPAUSE, 0);
	settle();
	assert(atomic_load(&gui_keys[GUI_KEY_PLAYER]) == 1);
	assert(atomic_load(&gui_keys[GUI_KEY_PLAY_PAUSE]) == 1); // on press only
	assert(atomic_load(&volume_steps) == 0 && atomic_load(&scrub_steps) == 0);
	puts("  hold Play: opens Now Playing once, no repeat");
	close(fd);
}

int main(void) {
	for (int i = 0; i < KEYMAP_BTN_COUNT; i++) {
		test_keymap[i] = KEYMAP_ACTION_NONE;
	}
	test_keymap[KEYMAP_BTN_PLAY] = KEYMAP_ACTION_PLAY_PAUSE;
	test_keymap[KEYMAP_BTN_PREV] = KEYMAP_ACTION_PREV;
	test_keymap[KEYMAP_BTN_NEXT] = KEYMAP_ACTION_NEXT;
	test_keymap[KEYMAP_BTN_VOL_UP] = KEYMAP_ACTION_VOLUME_UP;
	test_keymap[KEYMAP_BTN_VOL_DOWN] = KEYMAP_ACTION_VOLUME_DOWN;

	test_hold_volume(KEY_VOLUMEUP, 1);
	test_hold_volume(KEY_VOLUMEDOWN, -1);
	test_hold_seek(KEY_PREVIOUSSONG, 1.0, GUI_KEY_NEXT);
	test_hold_seek(KEY_NEXTSONG, -1.0, GUI_KEY_PREV);
	test_short_skip_is_not_a_seek();
	test_remapped_volume_repeats();
	test_headset_volume_repeats();
	test_play_hold_still_opens_player();
	puts("PASS input hold: continuous volume and seek repeats");
	return 0;
}
