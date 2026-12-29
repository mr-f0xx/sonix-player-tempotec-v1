// test_usbaudio_takeover.c -- a USB card is asked what it is on a thread.
//
// usbaudio_poll() runs on the GUI thread. A device that is on the bus and does
// not answer costs the kernel's timeout at every question, so the poll must
// come back at once, the sound must stay where it is until the answers are in,
// and answers about a card that has gone must not be used for the next one.
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static char root[] = "/tmp/sonix-takeover-XXXXXX";
static const char *at(const char *name) {
	static _Thread_local char ring[8][256];
	static _Thread_local unsigned n;
	char *out = ring[n++ % 8];
	snprintf(out, sizeof(ring[0]), "%s/%s", root, name);
	return out;
}
#define SOUND_CLASS at("sound")
#define USB_AUDIO_BUS at("usb")
#define TYPEC_PORT_TYPE "/nonexistent/typec"
#define TYPEC_PARTNER "/nonexistent/partner"
#define TCS1421_CFG "/nonexistent/tcs"
#define DWC2_OTG_ID "/nonexistent/id"
#include "../src/system/audio/usbaudio.c"

// The card: one control, 0..100 at 1 dB a step, `delay_ms` per transfer.
static atomic_int delay_ms, write_error, writes;
static atomic_long level = 100;
static _Thread_local long asked;
static pthread_t gui;
static atomic_int gui_transfers;
static void transfer(void) {
	if (pthread_equal(pthread_self(), gui)) gui_transfers++;
	usleep((useconds_t)delay_ms * 1000);
}
int snd_ctl_open(snd_ctl_t **ctl, const char *name, int mode) { (void)name; (void)mode; *ctl = (void *)1; return 0; }
int snd_ctl_close(snd_ctl_t *ctl) { (void)ctl; return 0; }
int snd_ctl_elem_list() { return 0; }
int snd_ctl_elem_list_alloc_space() { return 0; }
void snd_ctl_elem_list_free_space() {}
unsigned int snd_ctl_elem_list_get_count() { return 1; }
void snd_ctl_elem_list_get_id() {}
int snd_ctl_elem_info() { return 0; }
int snd_ctl_elem_info_get_type() { return SND_CTL_ELEM_TYPE_INTEGER; }
int snd_ctl_elem_info_is_writable() { return 1; }
int snd_ctl_elem_info_is_tlv_readable() { return 1; }
unsigned int snd_ctl_elem_info_get_count() { return 2; }
long snd_ctl_elem_info_get_min() { return 0; }
long snd_ctl_elem_info_get_max() { return 100; }
const char *snd_ctl_elem_info_get_name() { return "PCM Playback Volume"; }
void snd_ctl_elem_info_set_id() {}
void snd_ctl_elem_id_set_interface() {}
void snd_ctl_elem_id_set_name() {}
int snd_ctl_elem_tlv_read() { return 0; }
int snd_ctl_elem_read() { transfer(); return 0; }
int snd_ctl_elem_write() {
	transfer();
	writes++;
	if (write_error) return -write_error;
	level = asked;
	return 0;
}
void snd_ctl_elem_value_set_id() {}
void snd_ctl_elem_value_set_integer(void *v, unsigned int i, long value) { (void)v; (void)i; asked = value; }
long snd_ctl_elem_value_get_integer() { return level; }
int snd_tlv_get_dB_range(const unsigned int *t, long lo, long hi, long *min, long *max) {
	(void)t; *min = (lo - 100) * 100; *max = (hi - 100) * 100; return 0;
}
int snd_tlv_convert_from_dB(const unsigned int *t, long lo, long hi, long db, long *v, int up) {
	(void)t; (void)up; *v = 100 + db / 100; if (*v < lo) *v = lo; if (*v > hi) *v = hi; return 0;
}
int snd_tlv_convert_to_dB(const unsigned int *t, long lo, long hi, long v, long *db) {
	(void)t; (void)lo; (void)hi; *db = (v - 100) * 100; return 0;
}

bool usb_vbus_present(void) { return false; }
bool usb_dac_mode(void) { return false; }
bool usbhostprobe_active(void) { return false; }
bool usbhostprobe_held(void) { return false; }
usbhost_probe_event_t usbhostprobe_poll(bool card, bool iface) { (void)card; (void)iface; return USBHOST_EVENT_NONE; }
void usbhostprobe_recover(void) {}
void usbhostmode_tick(void) {}
void usbhostmode_event(usbhost_probe_event_t e) { (void)e; }
bool bluetooth_audio_active(void) { return false; }
int get_volume_percent(void) { return 50; }
long alsa_volume_gain_db100(int percent) { return (percent - 100) * 50; }
void volume_profile_set_output(volume_output_t out) { assert(out == VOLUME_OUTPUT_USB); }
void swvolume_set_usb_gain(long db100, bool mute) { (void)db100; (void)mute; }
void swvolume_clear_usb_gain(void) {}
const char *config_get(const char *s, const char *k, const char *d) { (void)s; (void)k; return d; }
bool config_get_bool(const char *s, const char *k, bool d) { (void)s; (void)k; return d; }
long config_get_int(const char *s, const char *k, long d) { (void)s; (void)k; return d; }
void config_set_bool(const char *s, const char *k, bool v) { (void)s; (void)k; (void)v; }
bool config_save(void) { return true; }
const char *tr(const char *key) { return key; }
static char route[64] = "jack", popup[256];
void audio_set_output_device(const char *pcm) { snprintf(route, sizeof(route), "%s", pcm ? pcm : "jack"); }
void gui_notify_popup(const char *text) { snprintf(popup, sizeof(popup), "%s", text); }
void gui_notify_popup_long(const char *text) { gui_notify_popup(text); }

static void put(const char *name, const char *text) {
	FILE *f = fopen(at(name), "w"); assert(f && fputs(text, f) >= 0 && fclose(f) == 0);
}
static void plug(void) {
	assert(mkdir(at("usb/1-1"), 0700) == 0 && mkdir(at("usb/1-1/1-1:1.0"), 0700) == 0);
	assert(mkdir(at("sound/new"), 0700) == 0);
	put("sound/new/id", "DAC\n");
	assert(symlink(at("usb/1-1/1-1:1.0"), at("sound/new/device")) == 0);
	put("sound/pcmC1D0p", "");
	assert(rename(at("sound/new"), at("sound/card1")) == 0);
}
static void unplug(void) {
	assert(unlink(at("sound/card1/device")) == 0 && unlink(at("sound/card1/id")) == 0);
	assert(rmdir(at("sound/card1")) == 0 && unlink(at("sound/pcmC1D0p")) == 0);
	assert(rmdir(at("usb/1-1/1-1:1.0")) == 0 && rmdir(at("usb/1-1")) == 0);
}
static long poll_ms(void) { long t = monotonic_ms(); usbaudio_poll(); return monotonic_ms() - t; }
// Polls as the interface does until a card has the sound; the longest poll.
static long poll_until_active(int limit_ms) {
	long worst = 0, began = monotonic_ms();
	while (!usbaudio_active() && monotonic_ms() - began < limit_ms) {
		long t = poll_ms();
		if (t > worst) worst = t;
		usleep(20 * 1000);
	}
	assert(usbaudio_active());
	return worst;
}
static void gone(void) { unplug(); for (int i = 0; i < 4; i++) usbaudio_poll(); assert(!usbaudio_active()); }

int main(void) {
	gui = pthread_self();
	assert(mkdtemp(root) && mkdir(at("sound"), 0700) == 0 && mkdir(at("usb"), 0700) == 0);
	usbaudio_poll();

	// Switched off: on the bus, and every transfer times out.
	delay_ms = 300; write_error = ETIMEDOUT;
	plug();
	assert(poll_ms() < 100);
	assert(!usbaudio_active() && strcmp(route, "jack") == 0); // the sound stays put
	assert(poll_until_active(3000) < 100);
	assert(gui_transfers == 0 && writes == 1); // asked once, and believed
	assert(!usbaudio_has_volume_control());    // so the samples carry the level
	assert(strcmp(route, "plughw:1,0") == 0 && strcmp(popup, "usbaudio_silent") == 0);
	usbaudio_apply_volume(70);
	assert(gui_transfers == 0); // nor does the volume key wait for it
	gone();
	assert(strcmp(route, "jack") == 0);

	// Slow, but it answers: measured for as long as is reasonable, no longer.
	delay_ms = 40; write_error = 0;
	plug();
	assert(poll_until_active(4000) < 200); // two transfers for the level
	assert(usbaudio_has_volume_control() && usb_ctl_floor_db == LONG_MIN && level == 75);
	gone();

	// Gone before it has answered, and back: the first answers are dropped.
	delay_ms = 100; write_error = ETIMEDOUT;
	plug(); usbaudio_poll(); unplug(); usbaudio_poll();
	usleep(300 * 1000);
	delay_ms = 0; write_error = 0; popup[0] = '\0';
	plug();
	usbaudio_poll();
	assert(!usbaudio_active());
	poll_until_active(1000);
	assert(usbaudio_has_volume_control() && strstr(popup, "usbaudio_connected"));
	gone();

	// At start-up a healthy card has the sound before the wait is over.
	plug(); usbaudio_poll(); usbaudio_settle(500);
	assert(usbaudio_active());
	gone();
	assert(rmdir(at("sound")) == 0 && rmdir(at("usb")) == 0 && rmdir(root) == 0);
	puts("PASS USB takeover (silent, slow and vanished cards; the poll never waits)");
	return 0;
}
