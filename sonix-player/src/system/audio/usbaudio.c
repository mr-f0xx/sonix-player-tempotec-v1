#include "usbaudio.h"

#include "src/system/audio/audio.h"
#include "src/system/audio/alsa-controls.h"
#include "src/system/audio/swvolume.h"
#include "src/system/audio/usbhostmode.h"
#include "src/system/audio/usbhostprobe.h"
#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/bluetooth/bluetooth.h"
#include "src/system/device/usb.h"
#include "src/gui/shell/gui.h"

#include <alsa/asoundlib.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#ifndef TYPEC_PORT_TYPE
#define TYPEC_PORT_TYPE "/sys/class/typec/port0/port_type"
#endif
#ifndef TYPEC_PARTNER
#define TYPEC_PARTNER "/sys/class/typec/port0-partner"
#endif
#ifndef SOUND_CLASS
#define SOUND_CLASS "/sys/class/sound"
#endif
#ifndef USB_AUDIO_BUS
#define USB_AUDIO_BUS "/sys/bus/usb/devices"
#endif

// The R1 has no Type-C class. Its CC controller is a TCS1421 set by two GPIOs,
// and the platform driver takes the mode by name through one attribute and
// reads the current one back: "Sink", "Source", "StrongDRP" or "NormalDRP".
// NormalDRP is what the driver starts in, and what the stock player uses as
// long as its "USB working mode" is left alone; it writes Sink for DAC mode.
#ifndef TCS1421_CFG
#define TCS1421_CFG "/sys/devices/platform/tcs1421/tcs1421_cfg"
#endif
#define TCS1421_DUAL "NormalDRP"
#define TCS1421_SINK "Sink"

// Some firmware exposes the OTG ID here, with 0 meaning host. The stock V1
// 1.3 kernel instead uses dwc2_new and does not expose this old node. Absence
// is *unknown*, not a device/sink role or evidence of an empty connector.
#ifndef DWC2_OTG_ID
#define DWC2_OTG_ID "/sys/devices/platform/jz-dwc2/dwc2/otg_id"
#endif

// How long something may sit on the port without turning into a sound card
// before it is taken for a host. Enumerating a USB audio device takes well
// under a second; three is generous and still short enough that a phone
// connects a beat late rather than not at all.
#define HANDOVER_SECS 3

// A bus-powered dongle can need longer before its first enumeration. Give a
// silent bus more time only when a host-side signal is actually available.
// Silence alone does not identify a DAC, establish the role, or prove that a
// previous sink write interrupted it. An enumerated non-audio device keeps the
// short wait above.
#define POWERUP_SECS 10

// And how long the port must stay empty before dual role is offered again.
// Changing port_type while something is attached makes the kernel drop the
// connection and negotiate afresh, so the partner disappears for a moment after
// each write; without this delay the two states chase each other.
#define RELEASE_SECS 3

// On the R1, how long after writing Sink the ID line is given to follow before
// it is believed. A host end reading after that is an ID line that does not
// mean what this file thinks it means.
#define ID_SETTLE_SECS 3

// The compatibility setting. Under [usb] beside the port's other keys, because
// it describes the card rather than the music: a DAC that presents one fixed
// format gets everything converted to it, and one that follows the track is
// left alone.
#define COMPAT_SECTION "usb"
#define COMPAT_KEY "compat_48k"

static atomic_int active_card = -1;		// the USB card in use, -1 when none
// Cleared by the first poll. A card already on the port at boot was not
// just plugged in, and the player's own start-up is not a moment to be
// told about it.
static bool first_poll = true;
// A compatibility change made anywhere -- the settings row, or audio.c's
// fallback on the playback thread -- is published here and written to the
// config by the poll, which runs on the GUI thread. The config's entries and
// its file belong to that thread: config_save() rewrites every entry, and a
// reader on the playback thread walking that array while it is written is a
// torn string. -1 means nothing pending, 0 and 1 the value.
static atomic_int compat_pending = -1;
static atomic_bool compat_save_pending;

static char usb_bus[32];			// the bus device that card is on, "1-1"
static char active_name[64];			// its id, for the interface
static char volume_control[64];			// the control the level is written to
static long volume_min, volume_max;
static unsigned int volume_count = 1; // how many channels that control carries
// The control's dB scale, read from its TLV; volume_has_db is false when the
// device publishes none, and it is dropped again below when what the device
// publishes cannot be a volume control's scale at all.
//
// 256 words and not 64: a scale can be a DB_RANGE holding one sub-scale per
// region of the control's range, and a device with finely stepped volume
// publishes dozens of them. A buffer cut short mid-entry leaves the TLV
// describing nothing, and the conversions below then answer with whatever the
// bytes past the end happened to hold.
static unsigned int volume_tlv[256];
static bool volume_has_db;

// Which of the two controls the port has. Decided at the first question and
// kept: both are platform devices, there from boot or not at all.
typedef enum { PORT_NONE, PORT_TYPEC, PORT_TCS1421 } port_kind_t;

static port_kind_t port_kind(void) {
	static int kind = -1;
	if (kind < 0) {
		if (access(TYPEC_PORT_TYPE, F_OK) == 0) {
			kind = PORT_TYPEC;
		} else if (access(TCS1421_CFG, W_OK) == 0) {
			kind = PORT_TCS1421;
			fprintf(stderr, "usbaudio: the port is a TCS1421 (%s)\n", TCS1421_CFG);
		} else {
			kind = PORT_NONE;
		}
	}
	return (port_kind_t)kind;
}

// The TCS1421's mode, "" when it cannot be read.
static void tcs1421_mode(char *out, size_t out_size) {
	out[0] = '\0';
	FILE *f = fopen(TCS1421_CFG, "r");
	if (!f) {
		return;
	}
	if (fgets(out, (int)out_size, f)) {
		out[strcspn(out, "\r\n")] = '\0';
	}
	fclose(f);
}

// When the TCS1421 was last set to Sink, for the ID line's check.
static time_t sink_written_at;

// Set when the ID line has been caught reading "host" with the port held as a
// sink, which a sink cannot be. From then on it is not trusted, and the R1 does
// what the stock player does: the port stays dual.
static bool otg_id_untrusted;

// Whether the port is set to dual role right now. The Type-C attribute lists
// the types it supports and brackets the one in force, so "[dual] source sink"
// is dual and "dual source [sink]" is not.
static bool port_is_dual(void) {
	if (port_kind() == PORT_TCS1421) {
		char mode[32];
		tcs1421_mode(mode, sizeof(mode));
		return strcmp(mode, TCS1421_DUAL) == 0;
	}

	FILE *f = fopen(TYPEC_PORT_TYPE, "r");
	if (!f) {
		return false;
	}
	char line[96] = {0};
	bool dual = fgets(line, sizeof(line), f) && strstr(line, "[dual]") != NULL;
	fclose(f);
	return dual;
}

// Whether the host side of the controller has enumerated anything: a device
// under /sys/bus/usb/devices other than the root hub ("1-1", "1-1.2"; the
// interfaces, "1-1:1.0", carry a colon). Only possible with this player as the
// host end, so it says the same thing as the ID line, from the bus itself.
//
// On the R1 this is what finds a phone. The ID line cannot be relied on there:
// read the wrong way round once, it is dropped for the rest of the session
// (see partner_present()), and a phone that has won the host role from then on
// is charged and never shown the card.
static bool host_bus_has_device(void) {
	DIR *dir = opendir(USB_AUDIO_BUS);
	if (!dir) {
		return false;
	}
	bool found = false;
	struct dirent *de;
	while (!found && (de = readdir(dir)) != NULL) {
		const char *name = de->d_name;
		if (name[0] < '0' || name[0] > '9' || !strchr(name, '-') || strchr(name, ':')) {
			continue;
		}
		found = true;
	}
	closedir(dir);
	return found;
}

// Whether anything on the host bus is a USB audio device. Checked from the
// interfaces' own class numbers -- "1-1:1.0/bInterfaceClass" is 01 for Audio
// -- which sysfs holds from the moment the device is enumerated, long before
// snd-usb-audio has finished probing it into a sound card. The sound card is
// what find_usb_output() looks for; this is the same thing seen earlier, and the
// difference is seconds a slow probe can need and a handover must not be
// allowed to take away.
static bool bus_has_audio_device(void) {
	DIR *dir = opendir(USB_AUDIO_BUS);
	if (!dir) {
		return false;
	}
	bool found = false;
	struct dirent *de;
	while (!found && (de = readdir(dir)) != NULL) {
		if (!strchr(de->d_name, ':')) {
			continue; // the device's own entry says nothing of its classes
		}
		char path[PATH_MAX];
		char line[16];
		snprintf(path, sizeof(path), "%s/%s/bInterfaceClass", USB_AUDIO_BUS, de->d_name);
		FILE *f = fopen(path, "r");
		if (!f) {
			continue;
		}
		if (fgets(line, sizeof(line), f)) {
			found = strtol(line, NULL, 16) == 1; // USB_CLASS_AUDIO
		}
		fclose(f);
	}
	closedir(dir);
	return found;
}

// The R1's ID line: true while this player is the host end.
static bool otg_id_says_host(void) {
	FILE *f = fopen(DWC2_OTG_ID, "r");
	if (!f) {
		return false;
	}
	int c = fgetc(f);
	fclose(f);
	return c == '0';
}

// Whether something is on the port that may need the port handed over.
//
// On the R3 that is anything at all: the kernel creates the partner node when
// a cable brings something with it and takes it away when it goes, before any
// role or protocol is worked out.
//
// On the R1 it is narrower, because narrower is all it can see: this player
// being the host end. That is also the only case that needs anything done. A
// charger or a computer that powers the port has already made this player the
// sink; a Mac or a phone, dual-role like this port, may just as well have made
// it the source, and then nothing charges and nothing enumerates.
static bool partner_present(void) {
	if (port_kind() == PORT_TCS1421) {
		if (host_bus_has_device()) {
			return true;
		}
		if (otg_id_untrusted || !otg_id_says_host()) {
			return false;
		}
		// A sink cannot be the host end. Given a moment to follow the last
		// write, an ID line that says it is has been read the wrong way round,
		// and the port goes back to dual for good.
		if (!port_is_dual() && sink_written_at && time(NULL) - sink_written_at >= ID_SETTLE_SECS) {
			otg_id_untrusted = true;
			fprintf(stderr, "usbaudio: %s reads host with the port held as a sink; not trusted from now on\n",
					DWC2_OTG_ID);
			return false;
		}
		return true;
	}

	DIR *dir = opendir(TYPEC_PARTNER);
	if (!dir) {
		return false;
	}
	closedir(dir);
	return true;
}

// Whether the port is empty, so that dual role can be offered again. On the R3
// the partner node says it. On the R1 a cable that powers the port and leaves
// this player the sink is invisible to partner_present(), so the charger input
// is asked as well: no host end and nothing on VBUS is an empty port.
//
// Not in the first seconds after writing Sink either: the other end has to
// notice, become the source and raise VBUS, and the PMIC reports the input
// once a second. Counted as empty in that gap, the port would go straight back
// to dual under a Mac that was about to power it.
static bool port_empty(void) {
	if (port_kind() == PORT_TCS1421) {
		if (sink_written_at && time(NULL) - sink_written_at < RELEASE_SECS + ID_SETTLE_SECS) {
			return false;
		}
		return !partner_present() && !usb_vbus_present();
	}
	return !partner_present();
}

// Writes port_type, and says whether it took. `want` is "dual" or "sink".
static bool write_port_type(const char *want) {
	bool tcs = port_kind() == PORT_TCS1421;
	const char *path = tcs ? TCS1421_CFG : TYPEC_PORT_TYPE;
	const char *text = want;
	if (tcs) {
		text = strcmp(want, "sink") == 0 ? TCS1421_SINK : TCS1421_DUAL;
	}

	FILE *f = fopen(path, "w");
	if (!f) {
		static bool said;
		if (!said) {
			said = true;
			fprintf(stderr, "usbaudio: %s is not there; the port cannot take a peripheral\n", path);
		}
		return false;
	}
	bool ok = fputs(text, f) >= 0 && fputc('\n', f) != EOF;
	if (fclose(f) != 0) {
		ok = false;
	}
	if (ok && tcs && strcmp(want, "sink") == 0) {
		sink_written_at = time(NULL);
	}
	return ok;
}

// Hands the port back to the other end. See the state machine in
// arbitrate_port(): this is what a phone needs.
static void port_become_sink(void) {
	if (!port_is_dual()) {
		return;
	}
	bool ok = write_port_type("sink");
	fprintf(stderr, "usbaudio: something on the port is not a sound card; sink %s\n",
			ok ? "written, the other end can be the host" : "REFUSED");
}

// Allows the port to take a peripheral, and says whether it stuck.
//
// Written whenever the port is found not to be dual, not once at startup: the
// setting does not stay put, most likely because the gadget is bound and
// unbound as the cable comes and goes. Checking and rewriting costs one read a
// second and a write only when the answer is wrong.
bool usbaudio_ensure_dual(void) {
	if (usbhostprobe_active() || usb_dac_mode()) return false; // host trial or USB DAC mode owns the role
	if (port_is_dual()) {
		return true;
	}

	bool ok = write_port_type("dual");
	bool stuck = ok && port_is_dual();

	// Said when the answer changes, not once a second: if something out there
	// keeps putting the port back, this runs every poll and a line per second
	// would bury the log it is meant to explain.
	static int said = -1;
	int outcome = stuck ? 0 : (ok ? 1 : 2);
	if (outcome != said) {
		said = outcome;
		fprintf(stderr, "usbaudio: dual role %s\n",
				stuck ? "set" : (ok ? "written but did not stick" : "REFUSED by the driver"));
	}
	return stuck;
}

// At startup the port is offered dual role only when it is empty. Booting with
// a phone or a PC already on the cable and grabbing the host role from it is
// the same failure as doing it later, and here there is no reason to: whatever
// is on the port arrived before this player did.
bool usbaudio_init(void) {
	usbhostprobe_recover(); // also called before ADB starts; safe to repeat
	if (usbhostprobe_active() || usb_dac_mode()) return false;
	// On TCS1421, a PC or charger can make VBUS present without a readable
	// OTG-ID or a host-bus device. partner_present() alone misses that case
	// and would change the role under an already-connected source at boot.
	if (!port_empty()) {
		fprintf(stderr, "usbaudio: the port may already be in use at startup; leaving the role alone\n");
		return false;
	}
	return usbaudio_ensure_dual();
}

// Where card `n`'s device really is. Empty when it has none.
//
// realpath and not readlink: the link's own target is relative
// ("../../../1-1:1.0"), so looking for "/usb" in it never matches. Resolved,
// the same link comes out as /sys/devices/platform/jz-dwc2/usb1/1-1/1-1:1.0.
static void card_device_path(int n, char *out, size_t out_size) {
	char link[PATH_MAX];
	char resolved[PATH_MAX];

	out[0] = '\0';
	snprintf(link, sizeof(link), "%s/card%d/device", SOUND_CLASS, n);
	if (realpath(link, resolved)) {
		snprintf(out, out_size, "%s", resolved);
	}
}

// Whether card `n` hangs off the USB bus rather than off the board.
//
// Asked of the bus and not of the name: the built-in card is called whatever
// the machine driver calls it, and a USB device whatever its maker wrote in its
// descriptor. Two ways, because one of them is exact and the other always
// works: a USB device's `subsystem` link resolves to .../bus/usb, and failing
// that the device's own path runs through the controller's usbN directory.
static bool card_is_usb(int n) {
	char link[PATH_MAX];
	char resolved[PATH_MAX];

	snprintf(link, sizeof(link), "%s/card%d/device/subsystem", SOUND_CLASS, n);
	if (realpath(link, resolved)) {
		size_t len = strlen(resolved);
		if (len >= 4 && strcmp(resolved + len - 4, "/usb") == 0) {
			return true;
		}
	}

	card_device_path(n, resolved, sizeof(resolved));
	return strstr(resolved, "/usb") != NULL;
}

// The lowest-numbered USB card with a playback PCM on device 0 (the device
// this router opens). For port ownership count any USB sound card, including
// a capture-only microphone; it must not take over the headphone output.
static int find_usb_output(bool *audio_present) {
	*audio_present = false;
	DIR *dir = opendir(SOUND_CLASS);
	if (!dir) {
		return -1;
	}

	int found = -1;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strncmp(de->d_name, "card", 4) != 0) {
			continue;
		}
		char *end = NULL;
		long n = strtol(de->d_name + 4, &end, 10);
		if (end == de->d_name + 4 || *end || n < 0 || n > INT_MAX || !card_is_usb((int)n)) {
			continue; // pcmC0D0p and the rest of the class
		}
		*audio_present = true;
		char playback[PATH_MAX];
		snprintf(playback, sizeof(playback), "%s/pcmC%ldD0p", SOUND_CLASS, n);
		if ((found < 0 || n < found) && access(playback, F_OK) == 0) found = (int)n;
	}
	closedir(dir);
	return found;
}

static void read_card_id(int card, char *out, size_t out_size) {
	char path[PATH_MAX];
	snprintf(path, sizeof(path), "%s/card%d/id", SOUND_CLASS, card);

	out[0] = '\0';
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	if (fgets(out, (int)out_size, f)) {
		out[strcspn(out, "\r\n")] = '\0';
	}
	fclose(f);
}

// The bus name of the device behind card `n` -- "1-1", the directory the
// kernel made for it under the controller -- or "" when it cannot be resolved.
//
// This is what tells one dongle from another. The card number does not: a
// dongle unplugged and another plugged in both land on the lowest free number,
// usually card 1, so the number stays the same across a swap and the interface
// goes on describing the old device by name until something else happens to
// change. Read off the card's own device link, which points along the bus:
// card1/device is ../../../1-1:1.0, and its parent is the device.
static void read_card_bus(int card, char *out, size_t out_size) {
	char link[PATH_MAX];
	char resolved[PATH_MAX];

	out[0] = '\0';
	// The card's own device node, which is the thing that does not exist when
	// there is no such card. Its target is what is resolved below, and a link
	// planted there (a test's, or a udev rule's) is followed like any other.
	snprintf(link, sizeof(link), "%s/card%d/device", SOUND_CLASS, card);
	if (access(link, F_OK) != 0 || !realpath(link, resolved)) {
		return;
	}
	// Resolved it is .../usb1/1-1/1-1:1.0: the last part is an interface and
	// its parent the device. A device link that does not end in one (a driver
	// that points the card straight at the device) already says it.
	//
	// Walked part by part rather than by editing the string in place: what is
	// wanted is the two last parts either way, and the loop says that plainly.
	const char *parts[4] = {NULL, NULL, NULL, NULL};
	const char *at = resolved;
	while (*at) {
		while (*at == '/') {
			at++;
		}
		if (!*at) {
			break;
		}
		parts[0] = parts[1];
		parts[1] = parts[2];
		parts[2] = parts[3];
		parts[3] = at;
		while (*at && *at != '/') {
			at++;
		}
	}
	if (!parts[2]) {
		return;
	}
	// The last part is the interface when it carries one ("1-1:1.0"), and the
	// device otherwise.
	const char *name = strchr(parts[3], ':') ? parts[2] : parts[3];
	size_t len = strcspn(name, "/");
	if (len >= out_size) {
		len = out_size - 1;
	}
	memcpy(out, name, len);
	out[len] = '\0';
}

// The device's own playback volume, whatever it decided to call it.
//
// USB audio devices name it themselves -- "PCM Playback Volume" is the usual
// one, but headsets ship "Speaker Playback Volume" and "Headphone Playback
// Volume" too -- so the control is found by shape rather than by name: an
// integer control whose name ends in "Playback Volume", the standard UAC one
// preferred when the device carries both. Its range and its channel count come
// with it, because a USB device's are its own and nothing like the CS43198's.
//
// Writable is part of the shape. A control that only reports a level is not a
// volume control for this purpose, and taking it for one would stand the
// software attenuation down in favour of something that cannot move.
static void find_volume_control(int card) {
	snd_ctl_t *ctl;
	snd_ctl_elem_list_t *list;
	char name[PATH_MAX];

	volume_control[0] = '\0';
	volume_min = volume_max = 0;
	volume_count = 1;
	volume_has_db = false;

	snprintf(name, sizeof(name), "hw:%d", card);
	if (snd_ctl_open(&ctl, name, 0) < 0) {
		return;
	}

	snd_ctl_elem_list_alloca(&list);
	if (snd_ctl_elem_list(ctl, list) < 0) {
		snd_ctl_close(ctl);
		return;
	}
	unsigned int count = snd_ctl_elem_list_get_count(list);
	if (snd_ctl_elem_list_alloc_space(list, count) < 0 || snd_ctl_elem_list(ctl, list) < 0) {
		snd_ctl_close(ctl);
		return;
	}

	static const char SUFFIX[] = "Playback Volume";
	static const char STANDARD[] = "PCM Playback Volume";
	// Two passes over the same list: the standard UAC name first -- "PCM
	// Playback Volume", the feature unit the audio actually passes through --
	// and any other name ending in "Playback Volume" only when there is no
	// standard one. A device can publish several (headsets ship Speaker and
	// Headphone both, and some DACs a second unit the stream never sees), and
	// whichever the list happened to carry first must not decide where the
	// level goes.
	for (int pass = 0; pass < 2 && !volume_control[0]; pass++) {
		for (unsigned int i = 0; i < count && !volume_control[0]; i++) {
			snd_ctl_elem_id_t *id;
			snd_ctl_elem_info_t *info;

			snd_ctl_elem_id_alloca(&id);
			snd_ctl_elem_info_alloca(&info);
			snd_ctl_elem_list_get_id(list, i, id);
			snd_ctl_elem_info_set_id(info, id);
			if (snd_ctl_elem_info(ctl, info) < 0 ||
				snd_ctl_elem_info_get_type(info) != SND_CTL_ELEM_TYPE_INTEGER ||
				!snd_ctl_elem_info_is_writable(info)) {
				continue;
			}

			const char *elem = snd_ctl_elem_info_get_name(info);
			size_t elen = strlen(elem);
			size_t slen = sizeof(SUFFIX) - 1;
			if (elen < slen || strcmp(elem + elen - slen, SUFFIX) != 0) {
				continue;
			}
			if (pass == 0 && strcmp(elem, STANDARD) != 0) {
				continue;
			}

			snprintf(volume_control, sizeof(volume_control), "%s", elem);
			volume_min = snd_ctl_elem_info_get_min(info);
			volume_max = snd_ctl_elem_info_get_max(info);
			volume_count = snd_ctl_elem_info_get_count(info);
			if (volume_count < 1 || volume_count > 8) {
				volume_count = 1;
			}
			long db_min = 0, db_max = 0;
			volume_has_db = snd_ctl_elem_info_is_tlv_readable(info) &&
							snd_ctl_elem_tlv_read(ctl, id, volume_tlv, sizeof(volume_tlv)) >= 0 &&
							snd_tlv_get_dB_range(volume_tlv, volume_min, volume_max, &db_min, &db_max) >= 0;

			// A scale that cannot be a volume control's is a descriptor bug, and
			// one that is met in the wild: dongles reporting -128..-127 dB over
			// 256 steps, or topping out tens of decibels under zero. Trusted, the
			// level math below walks off with it -- the control's top is then read
			// as deep attenuation and the software share is cancelled out against
			// it, so every index lands at full scale (or, the mirror image, the
			// control is driven to its minimum and the stream goes quiet with it).
			// The listener hears a volume control that has lost its meaning on a
			// good day and full blast at index 1 on a bad one.
			//
			// The bounds are deliberately loose -- they only reject what no real
			// control claims. A real scale tops out somewhere between -20 dB (a
			// control that can only attenuate) and +24 dB (a control with real
			// gain on tap), and spans at least 10 dB across its range.
			if (volume_has_db && (db_max < -2000 || db_max > 2400 || db_max - db_min < 1000)) {
				fprintf(stderr,
						"usbaudio: '%s' reports an implausible dB scale (%.2f..%.2f dB); ignoring the scale\n",
						elem, db_min / 100.0, db_max / 100.0);
				volume_has_db = false;
			}
		}
	}

	snd_ctl_elem_list_free_space(list);
	snd_ctl_close(ctl);

	if (volume_control[0]) {
		long db_min = 0, db_max = 0;
		if (volume_has_db) {
			snd_tlv_get_dB_range(volume_tlv, volume_min, volume_max, &db_min, &db_max);
		}
		fprintf(stderr, "usbaudio: volume goes to '%s' (%ld..%ld, %u ch, %s%.2f..%.2f dB)\n", volume_control,
				volume_min, volume_max, volume_count, volume_has_db ? "" : "no dB scale, ", db_min / 100.0,
				db_max / 100.0);
	} else {
		fprintf(stderr, "usbaudio: the device has no playback volume control\n");
	}
}

// The level on a device on the USB-C port.
//
// The index follows the jacks' own law (alsa_volume_gain_db100): the same
// number is about as loud on a dongle as on the 3.5 mm socket, and 0 is
// silence.
//
// How the level is split between the device and the samples:
//
//   * no volume control, or a scale that cannot be believed: all of it on the
//     samples (swvolume.c);
//   * by default and with a dB scale, the control takes the nearest step at or
//     above the target and the samples take the difference, so a coarse or
//     shallow control still moves smoothly all the way down;
//   * with [usb] hardware_volume = 0, the control is held at its 0 dB step (at
//     its top when it has no dB scale) and all of the level goes on the
//     samples, which is what a phone does.
//
// The default is the first of those two because the second one hisses. A
// dongle's own attenuator is inside the same chip as its output amplifier: turn
// the music down there and the amplifier's own noise floor comes down with it.
// Turn the *samples* down instead -- which is what pinning the control at 0 dB
// does -- and the music is quieter while the amplifier still runs at full gain,
// so what comes out of the jack has the music 20-odd dB closer to the hiss. The
// difference is not subtle on a sensitive pair of IEMs, and it was reported
// exactly as it behaves: a quiet hiss under the music on both dongles, worse on
// the louder one, absent on a phone (which turns the dongle down) and absent on
// the stock firmware (which does too).
//
// Nor is the control always the coarser of the two. "PCM Playback Volume" is
// 1 dB per step here, and the samples carry whatever fraction is left, so the
// level still moves in the player's own fine steps -- the split does not cost
// resolution, it only decides where the attenuation physically happens. What it
// does cost is that a descriptor can lie about its own scale, which is why the
// scale is still checked below and the whole strategy falls back to the samples
// when it cannot be believed or when a write does not take.
//
// Only part of the control's range is used, though, and that is the second
// lesson from the same hardware. A dongle's volume control usually goes mute
// long before the bottom of the range its descriptor declares: the ESR reports
// 0..148 over -74.00..0.00 dB, and everything past about -43 dB is silence, not
// quieter music. Handing it the whole level therefore gives a volume knob with
// a long dead stretch at the bottom -- reported as "nothing at all until 29%,
// and then it starts", which is exactly where -43 dB is on the player's own
// index law. So the control is taken as far down as it will actually go and no
// further: it is walked a decibel at a time, read back at every step, and the
// point where it stops following is where the level stops being its business
// and the samples take over. Nothing has to be heard to find it, and it is true
// of the device in front of us whatever its descriptor claims. Only a device
// whose control cannot be measured at all falls back on a fixed share.
//
// The value written is read back. A driver is allowed to round it; sitting at
// the top of its range after being asked for well below is a control that does
// nothing, and then it is given up and the samples take the whole level.
//
// ---------------------------------------------------------------------------
// The share used when the control cannot be measured: a third of its declared
// range, and no more than 30 dB. Enough that the amplifier is working well
// below full gain -- which is what the hiss fix is for -- and little enough
// that the level is still coming out of the samples long before any dongle's
// control gives up. Everything past it is smooth because the samples are, and
// the samples do not go mute.
#define USB_CTL_SHARE_DIV 3
#define USB_CTL_SHARE_MAX_DB 3000

// Where the control actually stops following, in hundredths of a dB below its
// own 0 dB step. Measured, not declared; see probe_control_floor().
static long usb_ctl_floor_db = LONG_MIN;

// How far a control is walked down while its floor is being found, how fine the
// steps are, and how many consecutive steps have to come back unfollowed before
// an edge is believed.
//
// The whole declared range, because that is the point: a device's mute point is
// somewhere in the part of it the descriptor is most optimistic about, and the
// ESR's is at -43 dB of a 74 dB span -- past any fixed guess this file could
// make. The walk stops early once the edge is found, and a control that never
// gives up costs at most a couple of hundred USB control transfers, once, as the
// device is taken over.
#define USB_CTL_PROBE_STEP_DB 100
#define USB_CTL_PROBE_STEPS 256
#define USB_CTL_PROBE_MISSES 3

// And how long the walk may take in all. A healthy device answers in a
// millisecond or two; one that takes fifty is asked for a guess instead of being
// kept off the output for a quarter of a minute.
#define USB_CTL_PROBE_MAX_MS 1500

static long control_share_db(void);

static long monotonic_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)(ts.tv_sec * 1000LL + ts.tv_nsec / 1000000);
}

// Set by the walk when a transfer timed out: the device is on the bus and says
// nothing. A DAC that is switched off, or has an empty battery, does this.
static bool device_silent;

// Walks the control down from its 0 dB step and reports where it stops
// following: the value read back either stops changing or jumps to the bottom
// of the range even though the request was nowhere near it.
//
// This is the only way to know. snd_usb_audio publishes whatever range the
// descriptor gave it, and a dongle is free to declare a generous one and mute
// the analogue output a third of the way down -- the ESR does exactly that. The
// walk is a handful of USB control transfers, once per card, before the stream
// is opened (usbaudio_poll() runs it as the device is taken over), so it costs
// nothing anybody can hear.
//
// Leaves usb_ctl_floor_db at LONG_MIN when the control never stops following,
// which is the good case: the share below is then the only limit and the whole
// of it is usable.
static void probe_control_floor(int card) {
	usb_ctl_floor_db = LONG_MIN;
	device_silent = false;
	if (!volume_control[0] || !volume_has_db || volume_max <= volume_min) {
		return;
	}
	const long began = monotonic_ms();

	snd_ctl_t *ctl;
	char name[32];
	snprintf(name, sizeof(name), "hw:%d", card);
	if (snd_ctl_open(&ctl, name, 0) < 0) {
		return;
	}

	snd_ctl_elem_id_t *id;
	snd_ctl_elem_value_t *elem;
	snd_ctl_elem_value_t *check;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_value_alloca(&elem);
	snd_ctl_elem_value_alloca(&check);
	snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_id_set_name(id, volume_control);
	snd_ctl_elem_value_set_id(elem, id);
	snd_ctl_elem_value_set_id(check, id);

	long top = volume_max;
	long last_followed_db = LONG_MIN;
	int misses = 0;
	long floor_db = LONG_MIN;

	// Down the range a decibel at a time, and no further than the range goes.
	for (int step = 1; step <= USB_CTL_PROBE_STEPS; step++) {
		if (monotonic_ms() - began > USB_CTL_PROBE_MAX_MS) {
			fprintf(stderr, "usbaudio: '%s' answers too slowly to be measured\n", volume_control);
			break; // floor_db is still "not measured"
		}
		long db = -(long)step * USB_CTL_PROBE_STEP_DB;
		long value = top;
		if (snd_tlv_convert_from_dB(volume_tlv, volume_min, volume_max, db, &value, 1) < 0) {
			break;
		}
		if (value < volume_min) {
			value = volume_min;
		}
		if (value > volume_max) {
			value = volume_max;
		}
		if (value == top) {
			continue; // this control has no step here yet
		}
		for (unsigned int c = 0; c < volume_count; c++) {
			snd_ctl_elem_value_set_integer(elem, c, value);
		}
		int wrote = snd_ctl_elem_write(ctl, elem);
		if (wrote < 0) {
			device_silent = wrote == -ETIMEDOUT;
			break;
		}

		long back = value;
		if (snd_ctl_elem_read(ctl, check) >= 0) {
			back = snd_ctl_elem_value_get_integer(check, 0);
		}
		// A read that does not follow, or one that has fallen all the way to
		// the bottom while far from it: both are the control giving up.
		bool followed = back == value;
		if (!followed) {
			if (++misses >= USB_CTL_PROBE_MISSES) {
				floor_db = last_followed_db;
				break;
			}
		} else {
			misses = 0;
			last_followed_db = db;
		}
		// The bottom of the range is the end of the walk whether or not an edge
		// was found: past it there is nothing left to ask for, and a control
		// that followed all the way down has no floor to speak of.
		if (value <= volume_min) {
			if (misses == 0) {
				floor_db = LONG_MIN;
			}
			break;
		}
	}

	if (device_silent) {
		// Every further question would wait out the kernel's timeout as well, and
		// the later ones are asked on the GUI thread. The samples take the level.
		snd_ctl_close(ctl);
		fprintf(stderr, "usbaudio: the device does not answer; '%s' is left alone\n", volume_control);
		volume_control[0] = '\0';
		return;
	}

	// Put it back before anything is played through it.
	for (unsigned int c = 0; c < volume_count; c++) {
		snd_ctl_elem_value_set_integer(elem, c, top);
	}
	snd_ctl_elem_write(ctl, elem);
	snd_ctl_close(ctl);

	usb_ctl_floor_db = floor_db;
	if (floor_db != LONG_MIN) {
		fprintf(stderr, "usbaudio: '%s' stops following below %.1f dB; past that the samples do the work\n",
				volume_control, floor_db / 100.0);
	} else {
		fprintf(stderr, "usbaudio: '%s' still follows its whole range; the top third of it is used\n",
				volume_control);
	}
}

// How much attenuation the control may be trusted with, as a negative number of
// hundredths of a dB, never positive and never zero.
//
// The measured floor when there is one, because every decibel the control takes
// is a decibel the amplifier's own noise floor comes down with -- that is what
// the whole split is for. The decibel of margin is so that rounding inside the
// driver can never land the request on the step that stopped following.
//
// Without a measurement -- a control with no dB scale, or a probe that could not
// open the card -- it falls back to the top third of the declared range, capped
// at USB_CTL_SHARE_MAX_DB. That is a guess, and a deliberately shallow one: too
// much on the samples costs hiss, too much on an unmeasurable control costs a
// dead stretch at the bottom of the knob, and the second is the worse of the
// two.
static long control_share_db(void) {
	if (usb_ctl_floor_db != LONG_MIN) {
		long share = usb_ctl_floor_db + 100;
		return share > -100 ? -100 : share;
	}

	long span = volume_max - volume_min;
	long share = 0;
	if (span > 0 && volume_has_db) {
		long db_span = 0;
		if (snd_tlv_convert_to_dB(volume_tlv, volume_min, volume_max, volume_min, &db_span) == 0 &&
			db_span < 0 && db_span > -60000) {
			share = db_span / USB_CTL_SHARE_DIV;
			if (share > -USB_CTL_SHARE_MAX_DB) {
				share = -USB_CTL_SHARE_MAX_DB;
			}
		}
	}
	return share > -100 ? -100 : share;
}

void usbaudio_apply_volume(int percent) {
	if (active_card < 0) {
		swvolume_clear_usb_gain();
		return;
	}
	if (percent < 0) {
		percent = 0;
	}
	if (percent > 100) {
		percent = 100;
	}
	bool mute = percent == 0;
	long target = mute ? 0 : alsa_volume_gain_db100(percent);

	if (!volume_control[0] || volume_max <= volume_min) {
		swvolume_set_usb_gain(target, mute);
		return;
	}

	// The device's own control by default -- see the note above about hiss --
	// and the samples instead when somebody asks for the older behaviour. Only
	// ever with a dB scale, because without one "the nearest step at or above
	// the target" has no meaning and the control can only go to its top.
	bool hardware = volume_has_db && config_get_int("usb", "hardware_volume", 1);
	long value = volume_max;
	long hw_db = 0;
	if (mute) {
		value = volume_min;
	} else if (volume_has_db) {
		// What the control is asked for, never past the share it is trusted
		// with: past that the samples take it smoothly instead of the level
		// stopping dead at the control's own mute point.
		long share = hardware ? control_share_db() : 0;
		long want = target > share ? target : share;
		if (!hardware) {
			want = 0;
		}
		if (snd_tlv_convert_from_dB(volume_tlv, volume_min, volume_max, want, &value, hardware ? 1 : -1) < 0) {
			value = volume_max;
		}
		if (value < volume_min) {
			value = volume_min;
		}
		if (value > volume_max) {
			value = volume_max;
		}
		if (snd_tlv_convert_to_dB(volume_tlv, volume_min, volume_max, value, &hw_db) < 0 ||
			hw_db <= SND_CTL_TLV_DB_GAIN_MUTE) {
			hw_db = 0;
		}
	}
	long rest = hardware ? target - hw_db : target;
	// ...and only hardware mode splits the level with the control at all.
	// By default the control sits at its 0 dB step and the samples take the
	// whole level, and what the device claims that step is worth must not
	// enter the arithmetic: a descriptor that lies would cancel the software
	// attenuation against a gain the device does not have, and the index
	// would stop meaning anything. Hardware mode is where the scale is
	// followed -- and then only after find_volume_control() has believed it.
	swvolume_set_usb_gain(rest < 0 ? rest : 0, mute);

	snd_ctl_t *ctl;
	char card[32];
	snprintf(card, sizeof(card), "hw:%d", active_card);
	if (snd_ctl_open(&ctl, card, 0) < 0) {
		return;
	}

	snd_ctl_elem_id_t *id;
	snd_ctl_elem_value_t *elem;
	snd_ctl_elem_id_alloca(&id);
	snd_ctl_elem_value_alloca(&elem);

	snd_ctl_elem_id_set_interface(id, SND_CTL_ELEM_IFACE_MIXER);
	snd_ctl_elem_id_set_name(id, volume_control);
	snd_ctl_elem_value_set_id(elem, id);
	// Every channel the control carries, and no more: writing two values to a
	// mono control is harmless but writing one to a stereo control leaves the
	// right ear where it was.
	for (unsigned int c = 0; c < volume_count; c++) {
		snd_ctl_elem_value_set_integer(elem, c, value);
	}

	int wrote = snd_ctl_elem_write(ctl, elem);
	long back = value;
	if (wrote >= 0) {
		snd_ctl_elem_value_t *check;
		snd_ctl_elem_value_alloca(&check);
		snd_ctl_elem_value_set_id(check, id);
		if (snd_ctl_elem_read(ctl, check) >= 0) {
			back = snd_ctl_elem_value_get_integer(check, 0);
		}
	}
	snd_ctl_close(ctl);

	// Asked for something below the top and still sitting at the top. The slack
	// is never zero: on a control with only a few steps, max - 0 would read as
	// "stuck" the moment the level really is the maximum.
	//
	// And it is a fraction of the range rather than a fixed number of steps,
	// because the size of a step is the device's business. A 0..50 control's
	// slack of two is 2 dB and cannot be reached by a write that was honoured
	// -- the driver rounds to a step, not by a fifth of the range. A 0..10
	// control's two is 20 dB, and a write asking for index 9 of 10 lands on 9,
	// which is inside the dead band: the control would be judged to have done
	// nothing at the exact moment it did what it was told, and a device with a
	// short scale -- a headset's, usually -- would be dropped back to the
	// samples and start hissing again. So the slack is capped well below one
	// step and the rounding case is left to the check below.
	long slack = (volume_max - volume_min) / 20;
	if (slack < 1) {
		slack = 1;
	}
	if (slack > (volume_max - volume_min) / 4) {
		slack = (volume_max - volume_min) / 4;
	}
	if (slack < 1) {
		slack = 1;
	}
	// Still at the top after being asked for something well below *and* not the
	// value that was asked for: a driver may round, and a rounded answer is an
	// answer. `value` is what was requested, `back` what the control reads now.
	bool stuck = value <= volume_max - slack && back >= volume_max - slack && back != value && value < back;
	if (wrote < 0 || stuck) {
		fprintf(stderr,
				"usbaudio: '%s' did not take %d%% (asked %ld, reads %ld); the level goes to the samples "
				"instead\n",
				volume_control, percent, value, back);
		volume_control[0] = '\0';
		swvolume_set_usb_gain(target, mute);
	}
}

// Who the port belongs to.
//
// Dual role is what lets headphones be seen at all -- as a sink this device
// offers Rd, headphones offer Rd, and two Rd's never notice each other -- so
// the port has to be dual while it is empty or there is nothing to detect.
//
// But a phone is dual-role too, and Android implements Try.SNK: left dual, the
// two agree that this device is the host, so it charges the phone and never
// offers it the card or the DAC.
//
// Neither role can be chosen in advance, because the thing that distinguishes
// the two cases only shows up after the port is already connected: headphones
// become a sound card, a phone does not. So the port stays dual while nothing
// is attached; when something attaches it has HANDOVER_SECS to turn into a
// sound card, and if it does not, the port goes sink and the other end gets to
// be the host. It goes back to dual once the port is empty again. The cost is
// that a phone connects a few seconds late rather than instantly.
//
// The R1 runs the same rules on its TCS1421. A computer's USB-C port is often
// dual-role as well, and against one the R1 can come out the host end: then
// the cable neither charges it nor shows anything to the computer.
static void read_attr_line(const char *path, char *out, size_t out_size);
static void log_port_state(const char *why);

// These are observations, not a way to identify an unenumerated accessory:
// an unreadable ID and VBUS do not establish either the power or data role.
static void tcs1421_trace(void) {
	char mode[32];
	tcs1421_mode(mode, sizeof(mode));
	int id = -1;
	FILE *f = fopen(DWC2_OTG_ID, "r");
	if (f) {
		int c = fgetc(f);
		id = (c == '0' || c == '1') ? c - '0' : -1;
		fclose(f);
	}
	int vbus = usb_vbus_present() ? 1 : 0;
	int bus = host_bus_has_device() ? 1 : 0;
	int audio = bus_has_audio_device() ? 1 : 0;

	static char said_mode[32];
	static int said_id = -2, said_vbus = -1, said_bus = -1, said_audio = -1;
	if (strcmp(mode, said_mode) == 0 && id == said_id && vbus == said_vbus && bus == said_bus && audio == said_audio) {
		return;
	}
	snprintf(said_mode, sizeof(said_mode), "%s", mode);
	said_id = id;
	said_vbus = vbus;
	said_bus = bus;
	said_audio = audio;
	fprintf(stderr, "usbaudio: port %s, otg_id %d%s, vbus %d, device on the host bus %d, audio interface %d\n",
			mode[0] ? mode : "?", id, otg_id_untrusted ? " (not trusted)" : "", vbus, bus, audio);
	if (id < 0) {
		static bool said_missing;
		if (!said_missing) {
			said_missing = true;
			fprintf(stderr, "usbaudio: %s is missing, unreadable or invalid; the USB data role is unknown\n", DWC2_OTG_ID);
		}
		if (vbus && !bus) {
			// This was the state in the V1 JCally report. Do not infer that a
			// DAC, a charger or a PC is attached and do not change role on it.
			log_port_state("VBUS changed, but no host device has enumerated");
		}
	}
}

// Evidence that this controller is hosting a USB device. The TCS1421 ID node
// is absent on some V1 kernels, but an enumerated peripheral on its host bus
// is still positive evidence even without that node. This is a *data-role*
// indication, not proof of who supplies VBUS.
static bool port_is_host_side(void) {
	if (port_kind() == PORT_TCS1421) {
		return host_bus_has_device() || (!otg_id_untrusted && otg_id_says_host());
	}
	FILE *f = fopen("/sys/class/typec/port0/power_role", "r");
	if (!f) {
		return false;
	}
	char line[48] = {0};
	bool source = fgets(line, sizeof(line), f) && strstr(line, "[source]") != NULL;
	fclose(f);
	return source;
}

// One line of the state of the port and of whatever is on the host bus, for
// the log: written when something attaches and when it is given up on, which is
// the pair of moments that says why a device was or was not taken.
static void read_attr_line(const char *path, char *out, size_t out_size) {
	out[0] = '\0';
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	if (fgets(out, (int)out_size, f)) {
		out[strcspn(out, "\r\n")] = '\0';
	}
	fclose(f);
}

static void log_port_state(const char *why) {
	char power_role[48], data_role[48], port_type[48], udc_state[48];
	read_attr_line("/sys/class/typec/port0/power_role", power_role, sizeof(power_role));
	read_attr_line("/sys/class/typec/port0/data_role", data_role, sizeof(data_role));
	read_attr_line(TYPEC_PORT_TYPE, port_type, sizeof(port_type));
	read_attr_line("/sys/class/udc/13500000.otg_new/state", udc_state, sizeof(udc_state));
	if (port_kind() == PORT_TCS1421) {
		tcs1421_mode(port_type, sizeof(port_type));
	}
	fprintf(stderr, "usbaudio: %s: port '%s', power_role '%s', data_role '%s', UDC state '%s', partner detected %s\n",
			why, port_type[0] ? port_type : "?", power_role[0] ? power_role : "?",
			data_role[0] ? data_role : "?", udc_state[0] ? udc_state : "?", partner_present() ? "yes" : "no");

	DIR *dir = opendir(USB_AUDIO_BUS);
	if (!dir) {
		fprintf(stderr, "usbaudio:   USB host bus directory is unavailable\n");
		return;
	}
	int count = 0;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		const char *name = de->d_name;
		if (name[0] < '0' || name[0] > '9' || !strchr(name, '-') || strchr(name, ':')) {
			continue;
		}
		char path[PATH_MAX], vid[16], pid[16], product[64], speed[16];
		snprintf(path, sizeof(path), "%s/%s/idVendor", USB_AUDIO_BUS, name);
		read_attr_line(path, vid, sizeof(vid));
		snprintf(path, sizeof(path), "%s/%s/idProduct", USB_AUDIO_BUS, name);
		read_attr_line(path, pid, sizeof(pid));
		snprintf(path, sizeof(path), "%s/%s/product", USB_AUDIO_BUS, name);
		read_attr_line(path, product, sizeof(product));
		snprintf(path, sizeof(path), "%s/%s/speed", USB_AUDIO_BUS, name);
		read_attr_line(path, speed, sizeof(speed));
		fprintf(stderr, "usbaudio:   bus device %s %s:%s '%s' %s Mb/s\n", name, vid, pid, product, speed);
		count++;
	}
	closedir(dir);
	if (count == 0) {
		fprintf(stderr, "usbaudio:   nothing has enumerated on the host bus\n");
	}
}

// True from the moment something attaches until it is a sound card, or has been
// given up on. usb.c asks (through usbaudio_handover_pending()) before it
// writes "sink" for its own reasons, so that rebuilding the storage gadget
// cannot take the host role away from a dongle that is still starting up.
static atomic_bool handover_pending;

bool usbaudio_handover_pending(void) { return atomic_load(&handover_pending); }

static void arbitrate_port(bool audio_present) {
	static time_t attached_at;	// when the current non-audio partner appeared
	static time_t empty_at;		// when the port last became empty
	time_t now = time(NULL);

	if (port_kind() == PORT_TCS1421) {
		tcs1421_trace();
	}

	if (usbhostprobe_active()) {
		// Its explicit Source/host request must not be replaced by NormalDRP
		// or sink while the trial or a failed restoration owns the port.
		handover_pending = true;
		attached_at = empty_at = 0;
		return;
	}

	if (usb_dac_mode()) {
		// USB DAC mode holds the port in Sink (UFP) so dual-role phones such as
		// iPhone assume Host/DFP role and enumerate the audio gadget. Do not
		// revert to NormalDRP/dual while waiting for a cable or streaming.
		handover_pending = false;
		attached_at = empty_at = 0;
		return;
	}

	if (audio_present) {
		attached_at = 0;
		empty_at = 0;
		// The card can be present even while Bluetooth owns the playback
		// route. Protect the host controller from gadget housekeeping then too.
		handover_pending = true;
		// A role write can tear down a working host device. Leave the
		// current mode alone until that audio card has actually gone away.
		return;
	}

	if (partner_present()) {
		empty_at = 0;
		// Only while this player is the one supplying the port's power: that is
		// the only case in which the other end can be a dongle waiting on it.
		handover_pending = port_is_host_side();
		// Something that is a USB audio device -- or is becoming one -- is
		// given as long as the probe takes. Its interfaces are on the bus
		// before snd-usb-audio has built the sound card, and on this hardware
		// a many-interface device can spend longer than HANDOVER_SECS being
		// probed; taken for a phone in that gap, the port goes sink and the
		// kernel drops the connection under it. Whether such a DAC is ever
		// seen would then be a matter of timing -- of luck. The three
		// seconds are for things that are plainly not sound cards.
		if (bus_has_audio_device()) {
			handover_pending = true;
			attached_at = 0;
			return;
		}
		if (attached_at == 0) {
			attached_at = now;
			log_port_state("something attached");
		} else {
			// A silent bus is given the longer wait -- see POWERUP_SECS -- but
			// only when this player is the one feeding the port. Against a
			// computer or a charger there is nothing powered up on the far end.
			time_t limit = (!host_bus_has_device() && port_is_host_side()) ? POWERUP_SECS : HANDOVER_SECS;
			if (now - attached_at >= limit) {
				log_port_state("giving the port to the other end");
				handover_pending = false;
				port_become_sink();
			}
		}
		return;
	}

	handover_pending = false;
	attached_at = 0;
	if (!port_empty()) {
		empty_at = 0;
		return;
	}
	if (empty_at == 0) {
		empty_at = now;
	}
	// Nothing on the port, and nothing on it for long enough that this is not
	// the gap left by a role write: it can be dual again, ready for the next
	// pair of headphones.
	if (now - empty_at >= RELEASE_SECS) {
		usbaudio_ensure_dual();
	}
}

// How many empty polls in a row it takes to believe a card really left. A
// dongle that re-enumerates out of its own power saving -- and some do, mid
// track -- drops its card from /sys/class/sound for a moment and puts it back
// with the same number. One empty poll must not reroute the sound to the jacks
// and back; holding the route for one more second costs nothing like what a
// flip costs.
#define CARD_GRACE_POLLS 2

// The attach and detach notices, defined below the poll that emits them.
static void announce_card(bool compat);
static void announce_card_gone(void);

// ---------------------------------------------------------------------------
// Taking a card over
//
// Before a card gets the sound it is asked what it is: which volume control it
// has, what range, and where that control really ends. Up to a few hundred USB
// transfers, each of which the kernel gives a second to be answered. That used to
// run on the GUI thread, and a DAC that is on the bus but switched off stopped
// the whole interface for as long as it kept silent -- at boot, before the first
// picture.
//
// So a thread asks, and the poll comes back for the answer. While it runs
// active_card is -1, which keeps everything else off the volume_* variables: they
// are the thread's until it says TAKEOVER_DONE. The sound stays where it was.
// ---------------------------------------------------------------------------

enum { TAKEOVER_IDLE, TAKEOVER_RUNNING, TAKEOVER_DONE };
static atomic_int takeover_state = TAKEOVER_IDLE;
static int takeover_card = -1;
static char takeover_bus[32];
static bool takeover_stale; // that card has gone since; its answers are nobody's
static bool takeover_quiet; // it was there when the player started: no notice

static void *takeover_main(void *arg) {
	(void)arg;
	find_volume_control(takeover_card);
	probe_control_floor(takeover_card);
	atomic_store(&takeover_state, TAKEOVER_DONE);
	return NULL;
}

// Whether the questions to `card` have been answered. Starts asking if they have
// not been.
static bool takeover_ready(int card, const char *bus, bool quiet) {
	int state = atomic_load(&takeover_state);
	if (state == TAKEOVER_RUNNING) {
		return false;
	}
	if (state == TAKEOVER_DONE) {
		atomic_store(&takeover_state, TAKEOVER_IDLE);
		if (!takeover_stale && takeover_card == card && strcmp(takeover_bus, bus) == 0) {
			return true;
		}
	}
	takeover_card = card;
	snprintf(takeover_bus, sizeof(takeover_bus), "%s", bus);
	takeover_stale = false;
	takeover_quiet = quiet;
	atomic_store(&takeover_state, TAKEOVER_RUNNING);

	pthread_t thread;
	if (pthread_create(&thread, NULL, takeover_main, NULL) == 0) {
		pthread_detach(thread);
		return false;
	}
	takeover_main(NULL);
	atomic_store(&takeover_state, TAKEOVER_IDLE);
	return true;
}

void usbaudio_settle(int ms) {
	for (int waited = 0; waited < ms && atomic_load(&takeover_state) == TAKEOVER_RUNNING; waited += 10) {
		usleep(10 * 1000);
	}
	if (atomic_load(&takeover_state) == TAKEOVER_DONE) {
		usbaudio_poll();
	}
}

void usbaudio_poll(void) {
	// A compatibility change made from the playback thread (audio.c's fallback)
	// is written to the config and its file here, on the thread they belong to.
	usbaudio_flush_compat();

	// Whether this is the poll the player just started on. Taken here and
	// cleared at once, so it survives the early returns below: a card that was
	// already on the port at boot must not be announced, and one plugged in a
	// second later must be.
	const bool initial = first_poll;
	first_poll = false;

	// Who owns the port comes first, and is asked whatever playback is doing:
	// the arbitration is about the socket, not about where the sound goes.
	static int empty_polls;

	// The external USB DAC setting before anything else on the port: it decides
	// whether the controller is a host at all, which everything below reads.
	// Two of its four outcomes are impossible to reach from here without it --
	// a setting switched off while the role is held, and a reservation taken
	// away by ADB, DAC mode or a storage export.
	usbhostmode_tick();

	bool audio_present;
	int card = find_usb_output(&audio_present);
	if (usbhostprobe_active()) {
		usbhost_probe_event_t event = usbhostprobe_poll(audio_present, bus_has_audio_device());
		// The held role is quiet by design: a DAC that is plugged in, unplugged
		// and plugged in again is the same setting doing its job, and a popup
		// for each of those would be reading the log out loud. Only the two
		// answers that leave the port in a state somebody has to know about are
		// said out loud -- a role that would not go back, and the one-off note
		// that the first card was found.
		if (usbhostprobe_held()) {
			if (event == USBHOST_EVENT_CARD) {
				log_port_state("external USB DAC: audio card appeared");
			} else if (event == USBHOST_EVENT_RESTORE_FAILED) {
				log_port_state("external USB DAC: role restore failed");
				gui_notify_popup_long("usbhost_restore_failed");
			}
			usbhostmode_event(event);
		} else if (event == USBHOST_EVENT_CARD) {
			log_port_state("external host trial: audio card appeared");
			gui_notify_popup("usbhost_card_found");
		} else if (event == USBHOST_EVENT_TIMEOUT) {
			log_port_state("external host trial timed out");
			gui_notify_popup("usbhost_not_found");
		} else if (event == USBHOST_EVENT_RESTORE_FAILED) {
			// The one the setting cares about too: the port is still forced.
			log_port_state("external host trial: role restore failed");
			gui_notify_popup_long("usbhost_restore_failed");
			usbhostmode_event(event);
		} else if (event == USBHOST_EVENT_RESTORED) {
			gui_notify_popup("usbhost_restored");
		}
	}
	if (card >= 0) {
		empty_polls = 0;
	} else if (active_card >= 0 && empty_polls < CARD_GRACE_POLLS) {
		// Still routed, and the gap is young: keep the card in play for this
		// poll -- for the arbitration and for the route -- and see it go only
		// if it stays gone.
		empty_polls++;
		card = active_card;
	}
	arbitrate_port(audio_present || card >= 0);

	// A different device on the same card number is a different output: one
	// dongle out, another in. The number is the lowest free one either way, so
	// it stays put across a swap, and everything below is keyed on it. Read
	// the bus name the card hangs off and route again when that has moved --
	// otherwise the second dongle is driven through the first one's device
	// name, level and control, which is a stream that opens and plays to
	// something that is no longer there.
	char bus[32] = "";
	if (card < 0) {
		takeover_stale = true;
	}
	if (card >= 0) {
		read_card_bus(card, bus, sizeof(bus));
		if (usb_bus[0] && bus[0] && strcmp(bus, usb_bus) != 0) {
			fprintf(stderr, "usbaudio: card%d now hangs off %s, not %s; the device was replaced\n", card, bus,
					usb_bus);
			active_card = -1; // route it again, and take its own name and level
		}
		if (bus[0]) {
			snprintf(usb_bus, sizeof(usb_bus), "%s", bus);
		}
	}

	// Bluetooth wins outright over where playback goes. Both would be pointing
	// it somewhere, and the one the listener is wearing is the one that was
	// chosen deliberately; fighting over audio_set_output_device() from two
	// pollers is how the sound ends up somewhere nobody asked for.
	if (bluetooth_audio_active()) {
		return;
	}

	if (card == active_card) {
		return;
	}

	if (card >= 0) {
		if (active_card >= 0) {
			// The card has a new number: the old one's answers are not its.
			active_card = -1;
		}
		if (!takeover_ready(card, bus, initial)) {
			return;
		}
	}

	active_card = card;
	if (card >= 0) {
		char pcm[64];
		// plughw and not hw: what comes out of the decoder is whatever the file
		// held, and a USB headset takes the two or three formats it was built
		// for. The plug layer converts; hw would simply refuse to open.
		snprintf(pcm, sizeof(pcm), "plughw:%d,0", card);
		char where[PATH_MAX];
		read_card_id(card, active_name, sizeof(active_name));
		card_device_path(card, where, sizeof(where));
		fprintf(stderr, "usbaudio: card%d '%s' at %s; playback goes to %s\n", card, active_name, where, pcm);

		// The level before the route, and not after it: between the two calls
		// the sound is already leaving over the port, and a device fresh off
		// the bus sits at whatever its own default is -- which for a dongle is
		// the top of its range. The other order puts a full-scale burst into a
		// pair of headphones somebody is wearing.
		// The USB-C level, and not the one the jack was left at: the routing watch
		// changes the profile too, but up to a second after the sound has moved.
		//
		// Where the control ends was found by takeover_main(); its declared range
		// is the descriptor's opinion, and a dongle's analogue output commonly
		// goes mute well above the bottom of it.
		volume_profile_set_output(VOLUME_OUTPUT_USB);
		usbaudio_apply_volume(get_volume_percent());
		audio_set_output_device(pcm);

		// Said out loud, once, on the way in. Held-role and trial attach
		// notices are the probe's own and are already on this branch above;
		// this one is the ordinary dual-role attach, which had none. Not for a
		// card that was already there when the player started.
		if (device_silent) {
			// The one thing worth knowing, and worth it at start-up too.
			gui_notify_popup_long("usbaudio_silent");
		} else if (!takeover_quiet) {
			announce_card(usbaudio_compat_mode());
		}
	} else {
		active_name[0] = '\0';
		usb_bus[0] = '\0';
		volume_control[0] = '\0';
		// The next dongle is a different device with a different scale: measure
		// it rather than inheriting this one's.
		usb_ctl_floor_db = LONG_MIN;
		swvolume_clear_usb_gain();
		fprintf(stderr, "usbaudio: no USB playback device; playback goes back to the jacks\n");
		audio_set_output_device(NULL);
		if (!initial) {
			announce_card_gone();
		}
	}
}

bool usbaudio_active(void) { return active_card >= 0; }

bool usbaudio_has_volume_control(void) { return active_card >= 0 && volume_control[0] && volume_max > volume_min; }

void usbaudio_card_name(char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	snprintf(out, out_size, "%s", active_name);
}

// ---------------------------------------------------------------------------
// Compatibility mode
// ---------------------------------------------------------------------------

bool usbaudio_compat_mode(void) {
	// A change that has been made but not yet written is the answer, because it
	// is the one the playback thread has to act on: audio.c asks this on the
	// track it is about to open, and waiting for the GUI thread's next poll
	// would be exactly one track late.
	int pending = atomic_load(&compat_pending);
	if (pending >= 0) {
		return pending != 0;
	}
	return config_get_bool(COMPAT_SECTION, COMPAT_KEY, false);
}

void usbaudio_set_compat_mode(bool on) {
	if (on == usbaudio_compat_mode()) {
		return;
	}
	// Nothing is written here. audio.c's fallback calls this from the playback
	// thread, and the config's entry array -- let alone its file -- is the GUI
	// thread's: a writer there and a reader here is a torn string or a torn
	// section name, and the file itself is rewritten whole. So the value is
	// published in an atomic, everyone reads it at once, and usbaudio_poll()
	// makes it durable on the thread that owns it.
	atomic_store(&compat_pending, on ? 1 : 0);
	fprintf(stderr, "usbaudio: compatibility mode %s (the port runs at %d Hz / %d bit while a card is attached)\n",
			on ? "on" : "off", USBAUDIO_COMPAT_RATE, USBAUDIO_COMPAT_BITS);
}

// The settings row's own switch. Same published value, written through on the
// spot: the call is already on the GUI thread and the page is about to be left.
void usbaudio_set_compat_mode_saved(bool on) {
	usbaudio_set_compat_mode(on);
	usbaudio_flush_compat();
}

// Writes a published-but-unsaved change to the config and its file. Called from
// usbaudio_poll(), which is the GUI thread, and from the settings row.
void usbaudio_flush_compat(void) {
	int pending = atomic_exchange(&compat_pending, -1);
	if (pending >= 0) {
		config_set_bool(COMPAT_SECTION, COMPAT_KEY, pending != 0);
		atomic_store(&compat_save_pending, true);
	}
	// A save that is already owed -- a row switched back and forth, or a
	// change made from the playback thread in the same poll -- is the same
	// file write, so the two are flushed together.
	if (atomic_exchange(&compat_save_pending, false)) {
		config_save();
	}
}

bool usbaudio_compat_active(void) { return active_card >= 0 && usbaudio_compat_mode(); }

// ---------------------------------------------------------------------------
// What the port just did
//
// The poll already knows the moment a card appears and the moment it goes; the
// only thing it did not do was say so. A DAC on the Type-C port is a cable
// somebody has just plugged in, and the interface's answer to that used to be a
// glyph quietly changing colour in the status bar -- which is the one place
// nobody is looking when their hands are on a cable.
//
// So the two endings are announced: a card taken over ("USB audio out: <name>",
// and a word about compatibility mode while it is off, since that is the
// moment a picky DAC is discovered rather than the moment a track fails), and
// the port going back to the jacks. Both go through gui_notify_popup(), which
// posts to the GUI thread from wherever this is called -- usbaudio_poll() runs
// on it, but the volume path may not.
//
// Only real changes: the poll runs four times a second and returns early when
// nothing has moved, and the messages are emitted from the branch that only
// runs when the route actually changed. A dongle re-enumerating under its own
// power saving is two of those, four seconds apart at the outside, and the
// second one is worth seeing: it is the player saying the sound is back.
// ---------------------------------------------------------------------------

// "USB audio out: <card name>" -- the card's own id ("USB Audio DAC",
// "Headset", "FiiO K3"...), which is what tells two dongles apart. The prefix
// is the tag in the language files, the name is appended here so the popup keeps
// taking a finished sentence.
#define USB_TOAST_MAX 192

static void announce_card(bool compat) {
	char name[64];
	usbaudio_card_name(name, sizeof(name));

	// The tag is a whole sentence with the name on the end of it, so a card
	// with no id still reads as one: "USB audio out." rather than a sentence
	// with a hole in it.
	char text[USB_TOAST_MAX];
	if (name[0]) {
		snprintf(text, sizeof(text), "%s %s", tr("usbaudio_connected"), name);
	} else {
		snprintf(text, sizeof(text), "%s", tr("usbaudio_connected_plain"));
	}

	// The one moment the compatibility hint is any use. Saying it on every
	// attach would be nagging the owners of DACs that work perfectly; saying
	// it only when a stream has already failed is too late to be read before
	// the track has stopped.
	if (!compat) {
		size_t used = strlen(text);
		snprintf(text + used, sizeof(text) - used, " %s", tr("usbaudio_compat_hint"));
	}
	gui_notify_popup(text);
}

static void announce_card_gone(void) {
	gui_notify_popup("usbaudio_disconnected");
}
