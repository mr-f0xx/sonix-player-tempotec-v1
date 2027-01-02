#define _GNU_SOURCE 1

#include "usbdac.h"

#include "src/system/audio/audio.h"
#include "src/system/audio/alsa-controls.h"
#include "src/system/audio/eq.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/device/power.h"
#include "src/system/device/system.h"
#include "src/system/device/usb.h"

#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

// The gadget lives at the same path as the mass-storage one, and that is not a
// coincidence to be worked around: the stock firmware calls its UAC gadget
// `android0` too, because a USB controller takes exactly one gadget and the
// two modes are alternatives. So entering DAC mode empties that gadget's
// configuration and puts the audio function in it; leaving puts the disk back.
// Overridable only so the build/teardown can be exercised against a fake
// configfs tree in a test -- see /tmp/dactest. Nothing in the player sets it.
#ifndef GADGET
#define GADGET "/sys/kernel/config/usb_gadget/android0"
#endif
#define UAC_FUNC GADGET "/functions/uac_sa.a"
#define UAC_NODE "/dev/uac_sa"
#ifndef UAC_UDC_CLASS
#define UAC_UDC_CLASS "/sys/class/udc"
#endif
#ifndef UAC_CLASS_PRIMARY
#define UAC_CLASS_PRIMARY "/sys/class/uac_sa/uac_sa"
#endif
#ifndef UAC_CLASS_FALLBACK
#define UAC_CLASS_FALLBACK "/sys/class/android_usb/f_uac_sa"
#endif

// Stock TempoTec V1 USB DAC identity (/usr/resource/config.json: vid=0x22E1,
// dac_pid=0xF008). Kept distinct from mass storage (0x32BB:0x0101) so hosts do
// not reuse cached storage descriptors, and written explicitly so a gadget
// rebuilt after ADB teardown never advertises 0x0000:0x0000.
#define DAC_ID_VENDOR "0x22E1"
#define DAC_ID_PRODUCT "0xF008"
#define DAC_MANUFACTURER "TempoTec"

// The ioctls the driver answers, with the numbers the stock player passes.
#define UAC_IOCTL_STATE 0	// int: 0 idle, >0 the host is streaming
#define UAC_IOCTL_FORMAT 1	// struct uac_format
#define UAC_IOCTL_CAPTURE 2 // int: 1 if this build can also record

struct uac_format {
	int format; // 1 = PCM, 2 = native DSD -- the comparison the stock player makes
	int rate;	// what the host asked for
	int flags;	// 32bit; the driver always hands over 32-bit words, whatever the host sent
};

// The node appears only once the function is bound and the host has looked at
// it. The stock player waits 499 times 10 ms; the same number here, since
// whatever it is waiting for takes just as long either way.
#define NODE_WAIT_TRIES 499
#define NODE_WAIT_US 10000

// How long to wait before asking again whether the host is streaming. Two
// different waits: 100 ms is right while nothing is playing, and far too long
// in the middle of a stream, where a buffer lasts 10 ms.
#define IDLE_POLL_US 100000	  // nothing playing: look again in a moment
#define GAP_POLL_US 2000	  // mid-stream: a gap between buffers, not an end

// A stream is not over because ioctl 0 said 0 once: it says 0 in the gaps
// between buffers, which on a 10 ms buffer is most of the time. The output is
// only let go after the host has been quiet for this long: far longer than any
// gap, far shorter than a person notices.
#define IDLE_CLOSE_MS 1500

// How deep the output buffer is, and therefore how far behind the computer the
// socket runs.
//
// Left to itself audio.c opens eight periods of 4096 frames -- 32768 frames,
// which is two thirds of a second at 48 kHz -- and the stream only starts once
// the whole buffer is full, so that depth IS the delay, start to finish. That
// sizing is for local playback, where the decoding thread can stall for most of
// a second while a big cover is read off the card. Nothing here can: the samples
// arrive from the host at the rate the host clocks them, ten milliseconds at a
// time, and the only thing between the cable and the DAC is one read and one
// write.
//
// Keep a proven floor for the TempoTec V1's built-in AIC. The stock
// soc_aic.ko computes its playback hrtimer interval as
// ((period_size * 1000) / rate) / frame_bytes ms; truncating below 1 ms can
// leave its callback forwarding a zero interval and hard-locking the kernel.
// Separately, the earlier 20 ms profile stalled the output on a real V1 and
// froze the player (issue #545). Four periods at 46 ms are about 368 frames
// even at the gadget's lowest 32 kHz rate, above the ~350-frame size observed
// to run reliably. The 46 ms floor also safely exceeds the AIC's 4 x 4096-byte
// minimum-period floor at 44.1/48 kHz, while staying below the standard 80 ms.
// [usb] dac_output_ms remains an explicit per-device override, clamped to this
// floor.
#define OUTPUT_MS_DEFAULT 80
#define OUTPUT_MS_MIN 46
#define OUTPUT_MS_MAX 500
#define OUTPUT_MS_LOW_LATENCY OUTPUT_MS_MIN

// Ten milliseconds of audio, sized the way the stock player sizes it:
// rate * 8 / 100 bytes, eight bytes per frame -- stereo, 32 bits a sample --
// rounded up to a multiple of eight so a frame is never split.
static int frame_buffer_bytes(int rate) {
	int bytes = (rate * 8) / 100;
	return (bytes + 7) & ~7;
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static usbdac_state_t state;
static unsigned serial;

static pthread_t audio_thread;
static bool thread_valid;
static pthread_t start_thread;
static bool start_thread_valid;
static volatile bool running;
static int node_fd = -1;

static void touch(void) {
	serial++;
}

// Read the latency preferences once, then keep the values used by the audio
// thread behind `lock`. In particular, the DAC page can change the profile
// while audio is arriving; the worker must not race config.c's mutable table.
static bool latency_settings_loaded;
static bool low_latency_enabled;
static bool output_ms_override_present;
static long output_ms_override;

static void latency_settings_load_locked(void) {
	if (latency_settings_loaded) {
		return;
	}
	low_latency_enabled = config_get_bool("usb", "dac_low_latency", false);
	const char *configured_ms = config_get("usb", "dac_output_ms", NULL);
	if (configured_ms && configured_ms[0]) {
		output_ms_override_present = true;
		output_ms_override = config_get_int("usb", "dac_output_ms", OUTPUT_MS_DEFAULT);
	}
	latency_settings_loaded = true;
}

bool usbdac_low_latency_enabled(void) {
	pthread_mutex_lock(&lock);
	latency_settings_load_locked();
	bool enabled = low_latency_enabled;
	pthread_mutex_unlock(&lock);
	return enabled;
}

void usbdac_set_low_latency(bool enabled) {
	pthread_mutex_lock(&lock);
	latency_settings_load_locked();
	bool changed = low_latency_enabled != enabled;
	if (changed) {
		low_latency_enabled = enabled;
		state.low_latency_fallback = false;
		touch();
	}
	pthread_mutex_unlock(&lock);

	if (!changed) {
		return;
	}

	config_set_bool("usb", "dac_low_latency", enabled);
	if (!config_save()) {
		fprintf(stderr, "usbdac: could not save low-latency preference\n");
	}
	fprintf(stderr, "usbdac: low-latency mode %s\n", enabled ? "enabled" : "disabled");
}

static int output_ms_for_mode(bool *low_latency_out) {
	pthread_mutex_lock(&lock);
	latency_settings_load_locked();
	bool low_latency = low_latency_enabled;
	long ms = output_ms_override_present ? output_ms_override
										 : (low_latency ? OUTPUT_MS_LOW_LATENCY : OUTPUT_MS_DEFAULT);
	pthread_mutex_unlock(&lock);
	if (low_latency_out) {
		*low_latency_out = low_latency;
	}
	return ms < OUTPUT_MS_MIN ? OUTPUT_MS_MIN : (ms > OUTPUT_MS_MAX ? OUTPUT_MS_MAX : (int)ms);
}

static void set_error(const char *fmt, ...) {
	va_list ap;
	pthread_mutex_lock(&lock);
	va_start(ap, fmt);
	vsnprintf(state.error, sizeof(state.error), fmt, ap);
	va_end(ap);
	touch();
	pthread_mutex_unlock(&lock);
	fprintf(stderr, "usbdac: %s\n", state.error);
}

// ---------------------------------------------------------------------------
// The gadget
// ---------------------------------------------------------------------------

static bool write_file(const char *path, const char *value) {
	int fd = open(path, O_WRONLY);
	if (fd < 0) {
		return false;
	}
	ssize_t n = write(fd, value, strlen(value));
	close(fd);
	return n >= 0;
}

// Like write_file(), but says when it could not. Used for the attributes whose
// absence is a symptom rather than a shrug -- a missing product string is why
// a host calls the device "Unknown", and a missing feedback endpoint is why a
// stream dies on the first second.
static void write_noted(const char *path, const char *value) {
	if (!write_file(path, value)) {
		fprintf(stderr, "usbdac: could not write %s (%s)\n", path, strerror(errno));
	}
}

static bool path_exists(const char *path) {
	struct stat st;
	return stat(path, &st) == 0;
}

// Everything the stock uac_device_config.sh does, minus its `mount -t configfs`
// (configfs is already mounted here, which is why that script refuses to run on
// this firmware) and plus the one step that is easy to miss: soft_disconnect.
//
// A USB host does not re-read the descriptors of a device that never went
// away. Swapping the gadget behind a cable that stays plugged in leaves the
// computer believing it still has the disk it enumerated a minute ago, and no
// audio device appears. Dropping and raising the data-line pull-up is the
// electrical equivalent of unplugging and replugging, and without it this mode
// looks completely dead from the other end.
static void force_reenumeration(void) {
	static const char *const PATHS[] = {
		"/sys/class/usb_gadget/android0/soft_disconnect",
		GADGET "/soft_disconnect",
		NULL,
	};
	for (int i = 0; PATHS[i]; i++) {
		if (!path_exists(PATHS[i])) {
			continue;
		}
		write_file(PATHS[i], "1");
		usleep(300 * 1000);
		write_file(PATHS[i], "0");
		printf("usbdac: re-enumeration forced via %s\n", PATHS[i]);
		return;
	}
	// No soft_disconnect: unbinding and rebinding the UDC is the next best
	// thing, and gadget_build() has already done exactly that.
	printf("usbdac: no soft_disconnect; relying on the UDC rebind\n");
}

// Removes the function symlinks from the configuration, leaving the plain
// attributes (MaxPower, bmAttributes, strings) alone.
//
// Only the symlinks go: `configs/c.1` also holds `strings`, which is a real
// directory and has to survive.
static void unlink_functions(void) {
	DIR *dir = opendir(GADGET "/configs/c.1");
	if (!dir) {
		return;
	}
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		char path[512];
		snprintf(path, sizeof(path), GADGET "/configs/c.1/%s", de->d_name);
		struct stat st;
		if (lstat(path, &st) == 0 && S_ISLNK(st.st_mode)) {
			unlink(path);
		}
	}
	closedir(dir);
}

static bool read_first_line(const char *path, char *out, size_t out_size) {
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	bool ok = fgets(out, (int)out_size, f) != NULL;
	fclose(f);
	if (ok) {
		out[strcspn(out, "\r\n")] = '\0';
	}
	return ok;
}

// The last six digits of the chip id, the way the stock script does it, so two
// players on one desk are told apart by the host.
static const char *chip_serial(void) {
	static char serial[32];
	char line[128];
	if (read_first_line("/proc/jz/efuse/efuse_chip_id", line, sizeof(line))) {
		char *second = strchr(line, ' ');
		if (second) {
			snprintf(serial, sizeof(serial), "%.6s", second + 1);
			if (serial[0]) {
				return serial;
			}
		}
	}
	return "123456";
}

static bool first_udc(char *out, size_t out_size) {
	DIR *dir = opendir(UAC_UDC_CLASS);
	if (!dir) {
		return false;
	}
	bool found = false;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (de->d_name[0] == '.') {
			continue;
		}
		snprintf(out, out_size, "%s", de->d_name);
		found = true;
		break;
	}
	closedir(dir);
	return found;
}

// Each step separately, with each failure named: a build that fails has to say
// which write failed and with what errno, because every one has a different
// cause.
static bool gadget_build(void) {
	char path[512];

	// Off the controller first: one controller takes one gadget, and a bound
	// configuration cannot be changed. Neither write is required to succeed --
	// the gadget may not exist, or may already be idle.
	write_file("/sys/kernel/config/usb_gadget/adb_demo/UDC", "\n");
	write_file(GADGET "/UDC", "\n");

	if (!path_exists(GADGET)) {
		if (mkdir(GADGET, 0755) != 0 && errno != EEXIST) {
			set_error(tr("usbdac_gadget_failed"), strerror(errno));
			return false;
		}
	}

	unlink_functions();

	// The test that matters: in configfs a function the kernel does not have
	// cannot be created, so this mkdir -- and only this mkdir -- says whether
	// this firmware can do USB audio at all.
	if (mkdir(UAC_FUNC, 0755) != 0 && errno != EEXIST) {
		set_error(tr("usbdac_no_uac"), strerror(errno));
		return false;
	}

	// The stream format. c_* is the host-to-device direction, the only one this
	// gadget declares.
	write_file(UAC_FUNC "/c_chmask", "0x03");
	write_file(UAC_FUNC "/c_ssize", "2");

	// The whole range the function advertises, not the single 48000 the stock
	// script writes -- the kernel's own uac_sa carries the string "32k~384khz"
	// and lets the host choose. If this build wants one value, fall back.
	if (!write_file(UAC_FUNC "/c_srate",
					"32000,44100,48000,88200,96000,176400,192000,352800,384000")) {
		write_file(UAC_FUNC "/c_srate", "48000");
	}

	// 239/2/1: misc, common class, interface association -- how a composite
	// audio device announces itself.
	write_file(GADGET "/bDeviceClass", "239");
	write_file(GADGET "/bDeviceSubClass", "2");
	write_file(GADGET "/bDeviceProtocol", "1");
	write_file(GADGET "/bcdUSB", "0x200");
	write_file(GADGET "/bcdDevice", "0x100");
	write_noted(GADGET "/idVendor", DAC_ID_VENDOR);
	write_noted(GADGET "/idProduct", DAC_ID_PRODUCT);

	// No IN stream. The kernel defaults p_chmask to 3, which would declare a
	// capture interface -- the device as a microphone -- that nothing here ever
	// feeds, and a host that opens a streaming interface which never delivers a
	// packet is entitled to give up on the whole device. The stock player can
	// afford the default because it pumps snd_pcm_readi() into that endpoint
	// from a second thread.
	write_file(UAC_FUNC "/p_chmask", "0");

	mkdir(GADGET "/strings/0x409", 0755);
	mkdir(GADGET "/configs/c.1", 0755);
	mkdir(GADGET "/configs/c.1/strings/0x409", 0755);
	write_file(GADGET "/configs/c.1/MaxPower", "10");
	write_file(GADGET "/configs/c.1/bmAttributes", "0xC0");
	write_file(GADGET "/configs/c.1/strings/0x409/configuration", "uac_sa");

	// The device's own name. Without these string descriptors a host has
	// nothing to call the device but "Unknown USB Audio Device".
	write_noted(GADGET "/strings/0x409/manufacturer", DAC_MANUFACTURER);
	write_noted(GADGET "/strings/0x409/product", usb_product());
	write_noted(GADGET "/strings/0x409/serialnumber", chip_serial());

	// What the kernel actually kept, so the log answers the next question
	// instead of raising it.
	static const char *const ATTRS[] = {"c_chmask", "c_ssize",		   "c_srate",		  "p_chmask",
										"p_ssize",  "p_srate",		   "dynamic_feedback", "dsd_native_enable",
										"string_assoc", NULL};
	for (int i = 0; ATTRS[i]; i++) {
		char value[128];
		snprintf(path, sizeof(path), UAC_FUNC "/%s", ATTRS[i]);
		if (read_first_line(path, value, sizeof(value))) {
			printf("usbdac:   %s = %s\n", ATTRS[i], value);
		}
	}

	snprintf(path, sizeof(path), GADGET "/configs/c.1/uac_sa.a");
	if (symlink(UAC_FUNC, path) != 0 && errno != EEXIST) {
		set_error(tr("usbdac_link_failed"), strerror(errno));
		return false;
	}

	char udc[256];
	if (!first_udc(udc, sizeof(udc))) {
		set_error(tr("usbdac_no_controller"));
		return false;
	}
	if (!write_file(GADGET "/UDC", udc)) {
		// This is where a malformed descriptor set shows up, and the errno is
		// the only clue: EBUSY means something else still holds the
		// controller, EINVAL means the gadget itself was refused.
		set_error(tr("usbdac_bind_failed"), udc, strerror(errno));
		return false;
	}
	printf("usbdac: gadget bound to %s\n", udc);

	// Only after the bind. On the V1 kernel f_uac_sa registers its attributes
	// under /sys/class/uac_sa/uac_sa/; older Android-gadget kernels use
	// /sys/class/android_usb/f_uac_sa/.
	//
	// dynamic_feedback is the one that matters. Asynchronous USB audio needs
	// the device to keep telling the host how fast its own clock is really
	// consuming, so the host can trim what it sends; without it the two clocks
	// drift and the host aborts within a second of pressing play. The stock
	// settings carry it as `dac_feedback` and default it on.
	const char *class_dir = NULL;
	const char *candidates[] = {UAC_CLASS_PRIMARY, UAC_CLASS_FALLBACK, NULL};
	for (int i = 0; candidates[i]; i++) {
		if (path_exists(candidates[i])) {
			class_dir = candidates[i];
			break;
		}
	}
	if (class_dir) {
		char attr[512];
		snprintf(attr, sizeof(attr), "%s/dynamic_feedback", class_dir);
		write_noted(attr, "1");

		// Log the rest of the directory too, so the values are on record.
		DIR *dir = opendir(class_dir);
		if (dir) {
			struct dirent *de;
			while ((de = readdir(dir)) != NULL) {
				if (de->d_name[0] == '.') {
					continue;
				}
				char value[128];
				snprintf(attr, sizeof(attr), "%s/%s", class_dir, de->d_name);
				if (read_first_line(attr, value, sizeof(value))) {
					printf("usbdac:   %s/%s = %s\n", class_dir, de->d_name, value);
				}
			}
			closedir(dir);
		}
	} else {
		fprintf(stderr, "usbdac: neither %s nor %s exists; no feedback endpoint to enable\n", UAC_CLASS_PRIMARY,
				UAC_CLASS_FALLBACK);
	}

	force_reenumeration();
	return true;
}

static void gadget_teardown(void) {
	write_file(GADGET "/UDC", "\n");
	unlink_functions();
	rmdir(UAC_FUNC);
}

// ---------------------------------------------------------------------------
// Charging
// ---------------------------------------------------------------------------

static void apply_charging(void) {
	bool on = usbdac_charging_enabled();

	// power.c owns the charger. It stops charging through the driver's
	// step-charging bit, which leaves the input path feeding the system -- so
	// the player carries on running from the cable with the battery untouched,
	// which is the whole point here.
	power_set_charging_allowed(on);

	// Say so where the user looks: with the charger off the battery icon and
	// the LED must stop claiming a charge is happening.
	system_suppress_charging(!on);
	printf("usbdac: charging %s while in DAC mode\n", on ? "allowed" : "held off");
}

// The live answer, cached here rather than read back out of the config every
// time: config_set_bool() can fail silently when the table is full, and the
// setting must not depend on the write having succeeded. The config is where
// the choice is remembered across boots, not where it lives.
static int charging_cache = -1; // -1 = not read from config yet

void usbdac_set_charging(bool enabled) {
	charging_cache = enabled ? 1 : 0;
	config_set_bool("usb", "dac_charge_disable", !enabled);
	config_save();
	if (usbdac_is_active()) {
		apply_charging();
	}
}

bool usbdac_charging_enabled(void) {
	if (charging_cache < 0) {
		charging_cache = config_get_bool("usb", "dac_charge_disable", false) ? 0 : 1;
	}
	return charging_cache == 1;
}

// ---------------------------------------------------------------------------
// The audio thread
// ---------------------------------------------------------------------------

static bool wait_for_node(void) {
	for (int i = 0; i < NODE_WAIT_TRIES && running; i++) {
		if (access(UAC_NODE, F_OK) == 0) {
			return true;
		}
		usleep(NODE_WAIT_US);
	}
	return access(UAC_NODE, F_OK) == 0;
}

// DoP is an ordinary 24-bit PCM transport, so the USB gadget reports it as
// PCM even though those words are a DSD bitstream. Identify the marker sequence
// before any DSP sees it. The gadget advertises the two supported standard
// DoP carrier rates, for DSD64/128; checking 32 stereo frames makes an
// accidental PCM match vanishingly unlikely while keeping the probe cheap.
static bool dop_carrier_rate(int rate) {
	return rate == 176400 || rate == 352800;
}

static bool dop_markers_at_shift(const int32_t *frames, int shift) {
	uint8_t first_left = (uint8_t)((uint32_t)frames[0] >> shift);
	uint8_t first_right = (uint8_t)((uint32_t)frames[1] >> shift);
	if ((first_left != 0x05 && first_left != 0xFA) || (first_right != 0x05 && first_right != 0xFA)) {
		return false;
	}
	for (int i = 0; i < 32; i++) {
		uint8_t expected_left = (i & 1) ? (first_left == 0x05 ? 0xFA : 0x05) : first_left;
		uint8_t expected_right = (i & 1) ? (first_right == 0x05 ? 0xFA : 0x05) : first_right;
		if ((uint8_t)((uint32_t)frames[i * 2] >> shift) != expected_left ||
			(uint8_t)((uint32_t)frames[i * 2 + 1] >> shift) != expected_right) {
			return false;
		}
	}
	return true;
}

static int usb_dac_dop_marker_shift(const int32_t *frames, int frame_count) {
	if (!frames || frame_count < 32) {
		return 0;
	}
	// The gadget normalizes samples to 32-bit words, but UAC hosts may place
	// the 24-bit payload at either end of that word. A right-aligned 24-bit
	// sample has its marker at bit 23:16; S32_LE output expects the whole
	// 24-bit sample left-aligned, so the caller must move it before writing.
	if (dop_markers_at_shift(frames, 24)) {
		return 24;
	}
	if (dop_markers_at_shift(frames, 16)) {
		return 16;
	}
	return 0;
}

static void usb_dac_dop_left_align(int32_t *frames, int frame_count) {
	for (int i = 0; i < frame_count * 2; i++) {
		frames[i] = (int32_t)((uint32_t)frames[i] << 8);
	}
}

// Native DSD is the one stream kind the format ioctl itself announces: format
// 2, as the stock player compares it. Its third word is 32 like every other
// stream's -- the word carries the width the samples are handed over in, not
// the kind -- so a flags==1 test never fires on this driver and a native
// stream would be opened, and equalised, as PCM. The flags arm stays for a
// driver build that does report the one-bit kind there. DoP is not native and
// is not covered here: it arrives as format 1 at a carrier rate and is found
// by its markers in the samples themselves.
static bool usb_dac_native_dsd(const struct uac_format *fmt) {
	return fmt && (fmt->format == 2 || fmt->flags == 1);
}

// The USB host supplies PCM, so it needs the same software equaliser as a
// decoded track. Native DSD and marker-confirmed DoP are bitstreams, not PCM:
// passing those words through the filters would corrupt them, so they remain
// byte-for-byte untouched.
static void process_usb_dac_audio(int32_t *frames, int frame_count, int sample_rate, bool dsd) {
	if (!dsd) {
		eq_process_s32(frames, frame_count, 2, sample_rate);
	}
}

static void audio_thread_priority(bool low_latency) {
	if (low_latency) {
		// Match the local playback thread: the USB node must be drained before
		// its next ten-millisecond packet arrives. This is requested only for
		// the opt-in profile, so default DAC mode keeps its old scheduling.
		thread_be_realtime("usbdac", 10);
		return;
	}

	struct sched_param normal = {0};
	int err = pthread_setschedparam(pthread_self(), SCHED_OTHER, &normal);
	if (err != 0) {
		fprintf(stderr, "usbdac: could not restore normal audio-thread scheduling: %s\n", strerror(err));
	} else {
		fprintf(stderr, "thread: usbdac runs at normal priority\n");
	}
}

static bool open_output_pcm(int sample_rate, int bits, bool dsd, bool low_latency, int requested_buffer_ms,
							int *active_buffer_ms, bool *low_latency_fallback) {
	int active_ms = requested_buffer_ms;
	bool fallback = false;
	bool opened = audio_external_begin_latency(sample_rate, 2, dsd ? 32 : bits, active_ms);
	if (!opened && low_latency && requested_buffer_ms < OUTPUT_MS_DEFAULT) {
		// Some kernel/codec combinations cannot run with the smaller buffer.
		// Keep the stream useful: retry at the standard depth instead of
		// leaving this optional mode with no sound.
		fprintf(stderr, "usbdac: %d ms output buffer refused at %d Hz; retrying with %d ms\n", requested_buffer_ms,
				sample_rate, OUTPUT_MS_DEFAULT);
		active_ms = OUTPUT_MS_DEFAULT;
		opened = audio_external_begin_latency(sample_rate, 2, dsd ? 32 : bits, active_ms);
		fallback = opened;
	}
	if (active_buffer_ms) {
		*active_buffer_ms = active_ms;
	}
	if (low_latency_fallback) {
		*low_latency_fallback = fallback;
	}
	return opened;
}

static void *audio_main(void *arg) {
	(void)arg;

	char *buffer = NULL;
	int buffer_size = 0;
	int open_rate = 0, open_bits = 0, open_buffer_ms = 0;
	bool output_open = false;
	bool realtime_priority = false;
	bool dop_latched = false; // DoP stays DSD even if a later packet has a bad marker
	int dop_marker_shift = 0; // 16 means right-aligned input; output must be left-aligned S32
	bool dop_enabled = false;

	int idle_us = 0;

	while (running) {
		bool low_latency = false;
		int requested_buffer_ms = output_ms_for_mode(&low_latency);
		if (!low_latency && realtime_priority) {
			audio_thread_priority(false);
			realtime_priority = false;
		}

		int host_state = 0;
		if (ioctl(node_fd, UAC_IOCTL_STATE, &host_state) != 0) {
			// The driver went away, or the host pulled the cable. Not fatal on
			// its own: look again in a moment.
			usleep(IDLE_POLL_US);
			continue;
		}

		if (host_state <= 0) {
			// Quiet. While the output is open this is almost always just the
			// gap between two buffers, so wait a short time and ask again --
			// and only give the DAC back once the quiet has lasted long enough
			// to mean the computer really has stopped.
			if (output_open) {
				idle_us += GAP_POLL_US;
				if (idle_us < IDLE_CLOSE_MS * 1000) {
					usleep(GAP_POLL_US);
					continue;
				}
				if (realtime_priority) {
					audio_thread_priority(false);
					realtime_priority = false;
				}
				if (dop_enabled) {
					set_dac_dop(0);
					dop_enabled = false;
				}
				audio_external_end();
				output_open = false;
				dop_latched = false;
				dop_marker_shift = 0;
				open_rate = open_bits = open_buffer_ms = 0;
				pthread_mutex_lock(&lock);
				state.streaming = false;
				state.low_latency_fallback = false;
				touch();
				pthread_mutex_unlock(&lock);
				printf("usbdac: host stopped; DAC released\n");
			}
			idle_us = 0;
			usleep(IDLE_POLL_US);
			continue;
		}

		idle_us = 0;

		struct uac_format fmt;
		memset(&fmt, 0, sizeof(fmt));
		if (ioctl(node_fd, UAC_IOCTL_FORMAT, &fmt) != 0) {
			usleep(IDLE_POLL_US);
			continue;
		}

		// The host decides. Native DSD is format 2 (see usb_dac_native_dsd());
		// everything else arrives as 32-bit stereo -- including DoP, which is
		// only told apart from PCM by the markers in its first packet, below.
		bool native_dsd = usb_dac_native_dsd(&fmt);
		int bits = native_dsd ? 1 : 32;
		bool dsd = native_dsd;

		if (fmt.rate <= 0) {
			usleep(IDLE_POLL_US);
			continue;
		}

		int want = frame_buffer_bytes(fmt.rate);
		if (want != buffer_size) {
			free(buffer);
			buffer = malloc((size_t)want);
			if (!buffer) {
				buffer_size = 0;
				set_error(tr("usbdac_no_memory"));
				break;
			}
			buffer_size = want;
		}

		ssize_t got = 0;
		bool have_packet = false;

		if (!output_open || fmt.rate != open_rate || bits != open_bits || requested_buffer_ms != open_buffer_ms) {
			dop_latched = false;
			dop_marker_shift = 0;

			// Read the first packet before opening anything, and let it say
			// whether this stream is DoP. That order is the whole fix for
			// issue #634: the sound card applies DOP_EN at hw_params, not
			// when the control is written -- the machine driver's hw_params
			// reads the dop_en its put stored, and with it still 0 it calls
			// cs43198_set_dsd_en(0) and puts the HBC3000 in PCM clock mode,
			// so dai_prepare loads the PCM register set ("cs43198_dai_prepare
			// pcm" in that reporter's log) and a later DOP_EN write changes
			// nothing until the next open. A DoP stream flagged only after
			// the open therefore reaches a codec still reading PCM: faint
			// audio under static, at any volume. The local playback path
			// has always set DOP_EN before opening a DSD track; the first
			// packet has to be in hand before the open here for the same
			// reason, and it is held in buffer and written first below, so
			// probing it costs no audio.
			got = read(node_fd, buffer, (size_t)buffer_size);
			if (got <= 0) {
				// Nothing queued yet: the driver answers 0 until a whole
				// packet is buffered. Nothing was consumed and nothing is
				// open yet, so asking again is the whole remedy.
				usleep(GAP_POLL_US);
				continue;
			}
			have_packet = true;
			if (!dsd && dop_carrier_rate(fmt.rate)) {
				dop_marker_shift = usb_dac_dop_marker_shift((const int32_t *)buffer, (int)(got / 8));
				if (dop_marker_shift) {
					dop_latched = true;
					fprintf(stderr, "usbdac: DoP markers detected at %d Hz (marker shift %d); preserving DSD frames\n",
						fmt.rate, dop_marker_shift);
				}
			}
			dsd = dsd || dop_latched;
			// Run PCM teardown and open at normal priority so we do not preempt
			// the kernel's aic_work kworker (stop_work / start_work) or the UI
			// while switching buffers live on a single core.
			if (realtime_priority) {
				audio_thread_priority(false);
				realtime_priority = false;
			}
			if (output_open) {
				if (dop_enabled) {
					set_dac_dop(0);
					dop_enabled = false;
				}
				audio_external_end();
				output_open = false;
			}

			if (dsd) {
				// Before the open, for the reason above: this write is what
				// the open's hw_params will read.
				set_dac_dop(1);
				dop_enabled = true;
			}

			// DSD is handed to the DAC as it comes; the chip does the rest.
			// A live change of the latency switch reopens the PCM on this next
			// input block, rather than waiting for the host to start a new stream.
			int active_buffer_ms = requested_buffer_ms;
			bool low_latency_fallback = false;
			output_open = open_output_pcm(fmt.rate, bits, dsd, low_latency, requested_buffer_ms, &active_buffer_ms,
										  &low_latency_fallback);
			if (!output_open) {
				// The DOP_EN written above was for this open's hw_params
				// only. Left set after a refused open, it would put the
				// next stream at a carrier rate or above into the DSD
				// clock mode whether it is DoP or PCM, so it comes off
				// again with the failure.
				if (dop_enabled) {
					set_dac_dop(0);
					dop_enabled = false;
				}
				// Say so, but keep reading: the gadget's OUT endpoint has to
				// go on being drained or the host sees a device that stopped
				// consuming and aborts the stream. Throwing the samples away
				// keeps the link alive.
				set_error(tr("usbdac_rate_refused"), fmt.rate);
			}
			open_rate = fmt.rate;
			open_bits = bits;
			open_buffer_ms = requested_buffer_ms;

			// fmt.format is logged because it is the only field left that could
			// carry the host's own bit depth. The driver always hands over
			// 32-bit words -- that is why the page says 32 whatever the Mac is
			// set to -- but if this number moves when the host setting changes,
			// it is the one to map.
			const char *buffer_note = low_latency_fallback ? " (standard-buffer fallback)"
										 : (low_latency && active_buffer_ms < OUTPUT_MS_DEFAULT ? " (low-latency)" : "");
			printf("usbdac: host is sending %d Hz, %s (format=%d flags=%d), output buffer %d ms%s\n", fmt.rate,
				   dsd ? "DSD" : "32 bit PCM", fmt.format, fmt.flags, active_buffer_ms, buffer_note);
			pthread_mutex_lock(&lock);
			state.streaming = true;
			state.sample_rate = fmt.rate;
			state.bits = bits;
			state.channels = 2;
			state.dsd = dsd;
			state.low_latency_fallback = low_latency_fallback;
			if (output_open) {
				state.error[0] = '\0';
			}
			touch();
			pthread_mutex_unlock(&lock);
		}

		if (output_open && low_latency && !realtime_priority) {
			audio_thread_priority(true);
			realtime_priority = true;
		}

		if (!have_packet) {
			got = read(node_fd, buffer, (size_t)buffer_size);
			if (got <= 0) {
				// End of a stream, or the host paused between tracks: back to
				// the state poll rather than treating it as a failure.
				usleep(2000);
				continue;
			}
		}

		// Eight bytes to a frame, and audio_external_write() counts frames.
		if (output_open) {
			int frame_count = (int)(got / 8);
			if (frame_count > 0) {
				if (!dsd && !dop_latched && dop_carrier_rate(fmt.rate)) {
					dop_marker_shift = usb_dac_dop_marker_shift((const int32_t *)buffer, frame_count);
					if (dop_marker_shift) {
						dop_latched = true;
						fprintf(stderr, "usbdac: DoP markers detected at %d Hz (marker shift %d); preserving DSD frames\n",
								fmt.rate, dop_marker_shift);
					}
				}
				if (dop_latched && dop_marker_shift == 16) {
					// Some UAC hosts pack 24-bit DoP into the low 24 bits of
					// S32. The onboard DAC consumes left-aligned S32 (the DSD
					// decoder emits marker@31:24), so normalize the entire
					// packet before it reaches either volume/DSP or ALSA.
					usb_dac_dop_left_align((int32_t *)buffer, frame_count);
				}
				dsd = dsd || dop_latched;
				if (dsd && !dop_enabled) {
					// DoP that only showed up after this output was already
					// opened as PCM -- a PCM track handing over to a DSD one
					// at the same carrier rate leaves no format change to
					// reopen on, so the markers are its only sign. Writing
					// DOP_EN now would change nothing (the card reads it at
					// hw_params, and this stream's are already done), so
					// close and reopen at the same format with the flag set
					// first, then write this packet. A stream detected in
					// the peek above never reaches here: it was flagged
					// before its open.
					if (realtime_priority) {
						audio_thread_priority(false);
						realtime_priority = false;
					}
					audio_external_end();
					output_open = false;
					set_dac_dop(1);
					dop_enabled = true;
					int active_buffer_ms = requested_buffer_ms;
					bool low_latency_fallback = false;
					output_open = open_output_pcm(fmt.rate, bits, dsd, low_latency, requested_buffer_ms,
						&active_buffer_ms, &low_latency_fallback);
					open_rate = fmt.rate;
					open_bits = bits;
					open_buffer_ms = requested_buffer_ms;
					if (!output_open) {
						// As in the reopen above: the flag was for this
						// open, and a refused open must not leave it set
						// for the next PCM stream's hw_params to read.
						set_dac_dop(0);
						dop_enabled = false;
						set_error(tr("usbdac_rate_refused"), fmt.rate);
					} else {
						pthread_mutex_lock(&lock);
						state.low_latency_fallback = low_latency_fallback;
						state.error[0] = '\0';
						touch();
						pthread_mutex_unlock(&lock);
					}
				}
				pthread_mutex_lock(&lock);
				if (state.dsd != dsd) {
					state.dsd = dsd;
					touch();
				}
				pthread_mutex_unlock(&lock);
				process_usb_dac_audio((int32_t *)buffer, frame_count, fmt.rate, dsd);
				if (dsd) {
					audio_external_write_bitperfect(buffer, frame_count);
				} else {
					audio_external_write(buffer, frame_count);
				}
			}
		}
	}

	if (realtime_priority) {
		audio_thread_priority(false);
	}
	if (output_open) {
		if (dop_enabled) {
			set_dac_dop(0);
			dop_enabled = false;
		}
		audio_external_end();
	}
	free(buffer);

	pthread_mutex_lock(&lock);
	state.streaming = false;
	state.low_latency_fallback = false;
	touch();
	pthread_mutex_unlock(&lock);
	printf("usbdac: audio thread finished\n");
	return NULL;
}

// The slow half of usbdac_start(), off the UI thread: storage_restore() shells
// out to umount and mount, and wait_for_node() waits up to five seconds for
// /dev/uac_sa to appear. Inline, that would freeze the interface for the whole
// of it.
static void *start_main(void *arg) {
	(void)arg;

	// One PCM takes one writer, and in DAC mode the player is not playing
	// anything of its own.
	audio_stop();

	// Tell usb.c to keep off the controller first: its watcher thread reacts to
	// the cable being in by rebuilding the mass-storage gadget, which would
	// land straight on top of this one.
	if (!usb_set_dac_mode(true)) {
		set_error(tr("usbdac_usb_busy"));
		goto failed;
	}

	if (!gadget_build()) {
		usb_set_dac_mode(false);
		goto failed;
	}

	apply_charging();

	running = true;
	if (!wait_for_node()) {
		set_error(tr("usbdac_device_missing"));
		running = false;
		gadget_teardown();
		usb_set_dac_mode(false);
		goto failed;
	}

	node_fd = open(UAC_NODE, O_RDWR);
	if (node_fd < 0) {
		set_error(tr("usbdac_open_failed"), UAC_NODE, strerror(errno));
		running = false;
		gadget_teardown();
		usb_set_dac_mode(false);
		goto failed;
	}

	if (pthread_create(&audio_thread, NULL, audio_main, NULL) != 0) {
		set_error(tr("usbdac_thread_failed"));
		running = false;
		close(node_fd);
		node_fd = -1;
		gadget_teardown();
		usb_set_dac_mode(false);
		goto failed;
	}
	thread_valid = true;

	pthread_mutex_lock(&lock);
	state.starting = false;
	state.active = true;
	touch();
	pthread_mutex_unlock(&lock);
	printf("usbdac: DAC mode on\n");
	return NULL;

failed:
	pthread_mutex_lock(&lock);
	state.starting = false;
	state.active = false;
	touch();
	pthread_mutex_unlock(&lock);
	return NULL;
}

bool usbdac_start(void) {
	if (usbdac_is_active() || start_thread_valid) {
		return true;
	}

	pthread_mutex_lock(&lock);
	memset(&state, 0, sizeof(state));
	state.starting = true;
	touch();
	pthread_mutex_unlock(&lock);

	if (pthread_create(&start_thread, NULL, start_main, NULL) != 0) {
		set_error(tr("usbdac_cannot_start_dac_mode"));
		pthread_mutex_lock(&lock);
		state.starting = false;
		touch();
		pthread_mutex_unlock(&lock);
		return false;
	}
	start_thread_valid = true;
	return true; // "accepted", not "finished" -- watch the state
}

void usbdac_stop(void) {
	// A start still in flight has to be waited for, or its thread would come
	// back and switch the mode on again behind this.
	if (start_thread_valid) {
		pthread_join(start_thread, NULL);
		start_thread_valid = false;
	}
	if (!usbdac_is_active() && !thread_valid) {
		return;
	}

	running = false;

	// Closing the node under the thread is what brings it back if it is
	// sitting in read(). A char device gives no shutdown() to lean on the way
	// a socket does, so this relies on the driver returning from the pending
	// read when its file is closed -- which it does, and in the worst case the
	// loop is never blocked for longer than one 10 ms buffer anyway.
	if (node_fd >= 0) {
		close(node_fd);
		node_fd = -1;
	}
	if (thread_valid) {
		pthread_join(audio_thread, NULL);
		thread_valid = false;
	}

	// Leaving DAC mode gives the charger back, and the indication with it.
	power_set_charging_allowed(true);
	system_suppress_charging(false);

	gadget_teardown();

	// Give the controller back. usb.c rebuilds and rebinds the mass-storage
	// gadget itself, so the computer sees the card again instead of nothing.
	usb_set_dac_mode(false);

	pthread_mutex_lock(&lock);
	memset(&state, 0, sizeof(state));
	touch();
	pthread_mutex_unlock(&lock);
	printf("usbdac: DAC mode off\n");
}

bool usbdac_is_active(void) {
	pthread_mutex_lock(&lock);
	bool on = state.active;
	pthread_mutex_unlock(&lock);
	return on;
}

void usbdac_get_state(usbdac_state_t *out) {
	if (!out) {
		return;
	}
	pthread_mutex_lock(&lock);
	*out = state;
	pthread_mutex_unlock(&lock);
}

unsigned usbdac_serial(void) {
	return serial;
}
