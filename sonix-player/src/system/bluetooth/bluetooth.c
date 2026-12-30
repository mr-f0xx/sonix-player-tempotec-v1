#include "bluetooth.h"

#include "src/system/core/respath.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <strings.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "src/system/bluetooth/airpods.h"
#include "src/system/audio/audio.h"
#include "src/system/bluetooth/btlog.h"
#include "src/system/bluetooth/btreceiver.h"
#include "src/system/bluetooth/btstack.h"
#include "src/system/bluetooth/btvolume.h"
#include "src/system/core/config.h"
#include "src/system/device/power.h"
#include "src/system/device/sysserver.h" // only for the notification socket now
#include "src/system/remote/sonixlink_bt.h"
#include "src/system/core/utils.h"

// The pieces of the firmware this player uses, and nothing else. The bluez-tools
// (bt-adapter, bt-device, bt-agent), hciconfig, bluealsa-cli and the
// bt_init/bt_resume/bt_suspend scripts are not used: everything they do is done
// here and in btstack.c, over D-Bus and over the HCI ioctls.
#define BT_TRANSPORT_BIN "/usr/bin/brcm_patchram_plus"
#define BT_TRANSPORT_TTY "/dev/ttyS0"
#define BT_FIRMWARE_DIR "/lib/firmware/bt_bcm"
#define BT_FIRMWARE_AW "BCM4343A1_001.002.009.0122.0538.hcd" // chipvendor 0x81
#define BT_FIRMWARE_AP "BCM4343A1_001.002.009.1010.1030.hcd" // anything else
#define BT_CHIPVENDOR "/sys/devices/platform/md_ingenic,mmc.0/mmc_host/mmc0/mmc0:0001/mmc0:0001:2/chipvendor"
#define BT_RFKILL_CLASS "/sys/class/rfkill"

#define BLUETOOTHD_BIN "/usr/libexec/bluetooth/bluetoothd"
#define BLUEALSA_BIN "/usr/bin/bluealsa"

#define DBUS_DAEMON_BIN "/usr/bin/dbus-daemon"
#define DBUS_SYSTEM_CONF "/usr/share/dbus-1/system.conf"
#define DBUS_UUIDGEN_BIN "/usr/bin/dbus-uuidgen"
#define DBUS_MACHINE_ID "/var/lib/dbus/machine-id"

// The address the firmware generated once and wrote down. It is the device's
// Bluetooth identity: change it and every pair of headphones on the shelf sees
// a device it has never met, and the link keys they hold stop matching.
#define BT_MAC_FILE "/usr/data/bt_macaddr.txt"

// What the address is derived from when that file is not there. The Wi-Fi
// radio has one of its own, given to this unit at the factory, and it is the
// only thing on the board that is already unique to it.
#define BT_WIFI_MAC_FILE "/sys/class/net/wlan0/address"

// Where the two daemons keep their state, and why nothing here has to create
// it. /var is part of the read-only squashfs on this firmware -- no remount in
// inittab, no bind mount anywhere -- so /var/lib/bluetooth cannot work. The
// firmware's bluetoothd is patched to store pairings, link keys and trusted
// flags under /usr/data/bluetooth, on the writable ubifs partition, and its
// bluealsa keeps per-device volume in /usr/data/bluealsa. Both daemons create
// those directories themselves.
//
// The bluealsa built for this player is pointed at the same /usr/data/bluealsa
// (see firmware/build/build-daemon.sh): upstream would compute
// /usr/var/lib/bluealsa, which on a read-only rootfs cannot be created at all.

// The name the firmware announces, when it has been given one.
#define BT_NAME_FILE RESOURCE_DIR "/bt_name"

// The paired-list poll. It is a backstop, not the mechanism: bluez says what
// changed over D-Bus the moment it happens, and btstack rings the change
// callback, so this only catches anything a lost signal would have missed.
#define BT_POLL_MS 15000

// The same with the screen off. Connections and commands do not come through
// here -- they arrive as jobs and wake the thread immediately.
#define BT_POLL_STANDBY_MS 120000

// With Bluetooth off there is nothing to poll at all.
#define BT_IDLE_WAIT_MS 300000

// How long each step of the bring-up is given before it is called failed. Every
// one of them is a wait on a condition, never a sleep: the numbers here are
// deadlines, not delays, and a healthy device passes them in a fraction of the
// time.
#define WAIT_TRANSPORT_MS 12000	 // the chip's firmware over a 3 Mbaud UART
#define WAIT_BLUETOOTHD_MS 8000	 // to claim org.bluez and find the controller
#define WAIT_BLUEALSA_MS 6000	 // to claim org.bluealsa
#define WAIT_STOCK_BRINGUP_MS 20000 // if the firmware's own is still in flight

// How long a daemon is given to take its SIGTERM before it is killed.
#define STOP_GRACE_MS 1500

typedef enum {
	JOB_NONE = 0,
	JOB_POWER, // arg_int: 1 on, 0 park off, -1 deliberate off
	JOB_BOOT_CLEANUP, // retire a stock stack, serialized with JOB_POWER
	JOB_SCAN,
	JOB_SCAN_STOP,
	JOB_REFRESH,
	JOB_PAIR,
	JOB_CONNECT,
	JOB_DISCONNECT,
	JOB_FORGET,
	JOB_CODECS,		  // re-read what the connected sink offers
	JOB_LDAC_QUALITY, // restart bluealsa so it reads the new --ldac-quality
	JOB_RECEIVER_PROFILE, // restart bluealsa with or without the A2DP sink
	JOB_DISCOVERABLE, // arg_int: 1 visible to everyone, 0 not
	// The name the adapter answers with. Carried in g_local_name rather than in
	// the job: a name is longer than `text` holds.
	JOB_SET_NAME,
	JOB_SET_CODEC, // text: the codec to switch to
	JOB_VOLUME,	   // arg_int: percent, for AVRCP absolute volume
	JOB_RX_INFO,   // re-read what a device streaming to this one is sending
	JOB_RX_CODEC,  // text: the codec to move the incoming stream onto
	JOB_RX_INVITE, // the sender delivers nothing: ask it for a stream again
	JOB_RX_VOLUME_MODE, // re-apply the receive PCM SoftVolume setting
	JOB_MEDIA,	   // text: an AVRCP member to send to that device
} job_type_t;

// `text` is a codec name for JOB_SET_CODEC and an AVRCP member for JOB_MEDIA.
// "Previous" is the longest of the four and fits with room to spare.
typedef struct {
	job_type_t type;
	char mac[BT_MAC_MAX];
	char text[BT_CODEC_MAX];
	int arg_int;
} job_t;

#define JOB_QUEUE_LEN 12

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static bool worker_running;

static job_t queue[JOB_QUEUE_LEN];
static int queue_head, queue_count;

static bool g_enabled;
static bool g_busy;
static bool g_scanning;
static unsigned g_scan_generation; // a finished scan must not cancel a newer request
static bool g_discoverable; // what the Bluetooth list page asked for, last
// Source MAC explicitly tapped by the user in TX mode before switching to the
// receiver page; tried ahead of any other bonded phones and ignores backoff.
static char g_preferred_source[BT_MAC_MAX];
static int g_seen_count;   // device objects bluez held at the last refresh
static int g_hidden_count; // ...of which nameless and not audio gear
static bt_state_t g_state = BT_STATE_OFF;
static uint32_t g_serial;

static bt_device_t g_paired[BT_MAX_DEVICES];
static int g_paired_count;
static bt_device_t g_found[BT_MAX_DEVICES];
static int g_found_count;

static bt_op_t g_op = BT_OP_IDLE;
static char g_op_name[BT_NAME_MAX];

static char g_local_name[BT_NAME_MAX] = "HiBy Music";

// Names the user gives paired devices are local display aliases, keyed by MAC:
// changing one never asks the remote device to rename itself. The small cache
// keeps config-file lookups out of the receiver's polling path; it holds every
// device the two UI lists can show at once.
#define BT_ALIAS_CACHE_LEN (BT_MAX_DEVICES * 2)
#define BT_ALIAS_KEY_SIZE 32

typedef struct {
	bool used;
	char key[BT_ALIAS_KEY_SIZE];
	char name[BT_NAME_MAX];
} bt_device_alias_cache_t;

static pthread_mutex_t alias_lock = PTHREAD_MUTEX_INITIALIZER;
static bt_device_alias_cache_t alias_cache[BT_ALIAS_CACHE_LEN];
static unsigned alias_cache_replace;

// A2DP. There is deliberately no on/off switch here, as in the stock player:
// connected headphones are the output, and a switch that could send the music
// back to the jack while they are still worn causes confusion, not choice.
static bool g_volume_sync;	  // the player's volume drives the headphones'
static bool g_rx_soft_volume = true; // the phone's volume scales the received stream
static bool g_a2dp_connected; // a bluealsa PCM exists: the only truthful source
static unsigned g_output_generation; // see bluetooth_output_generation()
static bool g_bluealsa_restarted;	 // worker only: the next sink is a new daemon's

// Whether bluealsa carries the A2DP sink endpoints: only while the receiver page
// is open. Under `lock`.
static bool g_receiver_profile;
static char g_a2dp_mac[BT_MAC_MAX];
// The rate the stream to the headphones runs at, as bluealsa last said; 0 when
// it has not. Read by the worker, which owns the D-Bus connection, so that the
// playback thread only has a number to look at. See bluetooth_sink_rate().
static unsigned g_sink_rate;

// The last answer bluez gave about the A2DP streams on the connected sink, and
// when. Read on this thread and never on the playback thread: the question
// costs a GetManagedObjects, and a blocking D-Bus call between two writes to
// the card is the very stall this is meant to explain.
static char g_a2dp_streams[192];
static void stream_stuck_reset(void);
static uint32_t g_a2dp_streams_at;
static bool g_a2dp_streams_wanted;
static char g_codecs[BT_MAX_CODECS][BT_CODEC_MAX];
static int g_codec_count;
static char g_codec_selected[BT_CODEC_MAX];
static int g_pending_volume = -1; // coalesces a held volume key into one write

// What bluealsa says the stream arriving from a device on the other side is
// carrying. Filled on the worker, read by the receiver page and by the capture
// loop, neither of which may block on D-Bus.
static bt_stream_t g_rx_stream;
static unsigned g_rx_serial; // moves every time the worker reads the line above
static unsigned g_rx_requested, g_rx_answered;

// The codecs the sending device offers, read on the worker with the rest of the
// receiver's state and read here from the cache. The receiver page's codec menu
// used to ask btstack directly, from the GUI thread, on a connection whose
// single waiting-reply slot belongs to the worker: a question asked there could
// take the worker's pending reply with it -- which is what "no reply" after a
// full call deadline looks like (Discoverable = false, 23:03:04).
static char g_rx_codecs[BT_MAX_CODECS][BT_CODEC_MAX];
static int g_rx_codec_count;
static char g_rx_codec_selected[BT_CODEC_MAX];

static bool post_job(const job_t *job);
static bool queue_has(job_type_t type);
static bool bluetooth_still_wanted(void);
static bool user_job_waiting(void);
static bool user_job_waiting_locked(void);

// ---------------------------------------------------------------------------
// small helpers
// ---------------------------------------------------------------------------

static bool slurp(const char *path, char *buf, size_t size) {
	buf[0] = '\0';
	FILE *f = fopen(path, "rb");
	if (!f) {
		return false;
	}
	size_t got = fread(buf, 1, size - 1, f);
	fclose(f);
	buf[got] = '\0';
	return got > 0;
}

static bool write_file(const char *path, const char *text) {
	int fd = open(path, O_WRONLY);
	if (fd < 0) {
		return false;
	}
	ssize_t written = write(fd, text, strlen(text));
	close(fd);
	return written == (ssize_t)strlen(text);
}

// The radio's power switch, found by name the way the V1 1.3 firmware's own
// scripts find it (bt_init: get_rfkill_index "bluetooth" "0"): the
// lowest-numbered rfkill whose name says bluetooth, in any case, and rfkill0
// -- where every earlier firmware wrote without looking -- when none does. By
// name and not by type: the hci0 switch the kernel adds once a controller is
// attached is of type bluetooth too, and switching that one parks the HCI
// device rather than the chip. CLASS_DIR is a parameter for the host tests.
static void rfkill_state_path(const char *class_dir, char *out, size_t size) {
	long best = -1;
	DIR *dir = opendir(class_dir);
	if (dir) {
		struct dirent *entry;
		while ((entry = readdir(dir)) != NULL) {
			const char *digits = entry->d_name + 6;
			if (strncmp(entry->d_name, "rfkill", 6) != 0 || !isdigit((unsigned char)*digits)) {
				continue;
			}
			char *end;
			long index = strtol(digits, &end, 10);
			if (*end != '\0' || index < 0 || (best >= 0 && index >= best)) {
				continue;
			}
			char path[320];
			char name[64];
			snprintf(path, sizeof(path), "%s/%s/name", class_dir, entry->d_name);
			if (!slurp(path, name, sizeof(name))) {
				continue;
			}
			for (char *c = name; *c; c++) {
				*c = (char)tolower((unsigned char)*c);
			}
			if (strstr(name, "bluetooth")) {
				best = index;
			}
		}
		closedir(dir);
	}
	snprintf(out, size, "%s/rfkill%ld/state", class_dir, best >= 0 ? best : 0L);
}

static void switch_radio(bool on) {
	char path[320];
	rfkill_state_path(BT_RFKILL_CLASS, path, sizeof(path));
	if (write_file(path, on ? "1" : "0")) {
		fprintf(stderr, "bluetooth: radio switch %s set %s\n", path, on ? "on" : "off");
	} else {
		fprintf(stderr, "bluetooth: could not set the radio switch %s %s\n", path, on ? "on" : "off");
	}
}

// Copies a fixed-width field into another. By length rather than with %s: the
// compiler cannot see that a char array inside a struct is terminated, and warns
// that the copy could run past it.
static void copy_field(char *dst, size_t dst_size, const char *src, size_t src_size) {
	size_t length = strnlen(src, src_size - 1);
	if (length >= dst_size) {
		length = dst_size - 1;
	}
	memcpy(dst, src, length);
	dst[length] = '\0';
}

// The address becomes part of an INI key, so accept only the shape BlueZ
// supplies and normalize case and separators before using it.
static bool device_alias_key(const char *mac, char *out, size_t size) {
	static const char prefix[] = "bt_alias_";
	if (!mac || !out || size < sizeof(prefix) + 17u || strnlen(mac, BT_MAC_MAX) != 17u) {
		return false;
	}

	char normalized[18];
	for (int i = 0; i < 17; i++) {
		unsigned char c = (unsigned char)mac[i];
		if (i % 3 == 2) {
			if (c != ':' && c != '-') {
				return false;
			}
			normalized[i] = '_';
		} else {
			if (!isxdigit(c)) {
				return false;
			}
			normalized[i] = (char)toupper(c);
		}
	}
	normalized[17] = '\0';
	snprintf(out, size, "%s%s", prefix, normalized);
	return true;
}

static bt_device_alias_cache_t *device_alias_cached_locked(const char *key) {
	for (int i = 0; i < BT_ALIAS_CACHE_LEN; i++) {
		if (alias_cache[i].used && strcmp(alias_cache[i].key, key) == 0) {
			return &alias_cache[i];
		}
	}
	return NULL;
}

static bt_device_alias_cache_t *device_alias_slot_locked(void) {
	for (int i = 0; i < BT_ALIAS_CACHE_LEN; i++) {
		if (!alias_cache[i].used) {
			return &alias_cache[i];
		}
	}
	unsigned index = alias_cache_replace++ % BT_ALIAS_CACHE_LEN;
	return &alias_cache[index];
}

static void device_alias_cache_put_locked(const char *key, const char *name) {
	bt_device_alias_cache_t *entry = device_alias_cached_locked(key);
	if (!entry) {
		entry = device_alias_slot_locked();
	}
	entry->used = true;
	snprintf(entry->key, sizeof(entry->key), "%s", key);
	snprintf(entry->name, sizeof(entry->name), "%s", name ? name : "");
}

// Called with alias_lock held. Empty names are cached too, so an unrenamed
// device does not cause a config scan on every Bluetooth-list refresh.
static bt_device_alias_cache_t *device_alias_load_locked(const char *key) {
	bt_device_alias_cache_t *entry = device_alias_cached_locked(key);
	if (entry) {
		return entry;
	}
	const char *saved = config_get("wireless", key, "");
	device_alias_cache_put_locked(key, saved);
	return device_alias_cached_locked(key);
}

static bool device_alias_copy(const char *mac, char *out, size_t size) {
	if (!out || size == 0) {
		return false;
	}
	out[0] = '\0';
	char key[BT_ALIAS_KEY_SIZE];
	if (!device_alias_key(mac, key, sizeof(key))) {
		return false;
	}

	pthread_mutex_lock(&alias_lock);
	bt_device_alias_cache_t *entry = device_alias_load_locked(key);
	bool found = entry && entry->name[0];
	if (found) {
		snprintf(out, size, "%s", entry->name);
	}
	pthread_mutex_unlock(&alias_lock);
	return found;
}

static void device_alias_apply(bt_device_t *device) {
	if (!device || !device->mac[0]) {
		return;
	}
	char alias[BT_NAME_MAX];
	if (device_alias_copy(device->mac, alias, sizeof(alias))) {
		snprintf(device->name, sizeof(device->name), "%s", alias);
	}
}

static void sleep_ms(int ms) {
	struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (long)(ms % 1000) * 1000000L};
	nanosleep(&ts, NULL);
}

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

// ---------------------------------------------------------------------------
// processes
// ---------------------------------------------------------------------------

// A process that has exited but not been collected yet keeps its /proc entry,
// name and all, while owning no memory and answering nothing. Counting one as
// running would say the stack is up when it is gone, and would make a daemon
// that took its SIGTERM look like one that refused it.
static bool process_is_zombie(const char *pid) {
	char path[320], line[512] = "";
	snprintf(path, sizeof(path), "/proc/%s/stat", pid);
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	size_t got = fread(line, 1, sizeof(line) - 1, f);
	fclose(f);
	line[got] = '\0';

	// The state is the field after the name, and the name is in brackets and
	// may itself contain one -- so the last bracket, not the first.
	const char *close = strrchr(line, ')');
	if (!close) {
		return false;
	}
	close++;
	while (*close == ' ') {
		close++;
	}
	return *close == 'Z';
}

// Whether /proc/<pid>/comm names this program.
//
// The kernel stores a command name in fifteen characters plus the terminator,
// so anything longer arrives cut: brcm_patchram_plus reads back as
// "brcm_patchram_p". A plain strcmp against the full name therefore never
// matches it, and a kill by that name would silently do nothing.
#define COMM_MAX 15

static bool comm_matches(const char *comm, const char *name) {
	size_t len = strlen(name);
	if (len > COMM_MAX) {
		len = COMM_MAX;
	}
	return strncmp(comm, name, len) == 0 && comm[len] == '\0';
}

// An older boot hook may launch `sh /usr/bin/bt_init` explicitly. In that case
// /proc/PID/comm says "sh", not "bt_init"; inspect only a shell's first command
// argument so that a script merely mentioning bt_init is not mistaken for it.
static bool shell_invokes_bt_init(const char *cmdline, size_t size) {
	const char *p = cmdline;
	const char *end = cmdline + size;
	const char *nul = memchr(p, '\0', (size_t)(end - p));
	if (!nul) {
		return false;
	}
	const char *base = strrchr(p, '/');
	bool busybox = strcmp(base ? base + 1 : p, "busybox") == 0;
	p = nul + 1; // skip the interpreter itself
	while (p < end) {
		nul = memchr(p, '\0', (size_t)(end - p));
		if (!nul) {
			return false; // a truncated argument cannot establish a match
		}
		if (busybox && strcmp(p, "sh") == 0) {
			busybox = false;
		} else if (*p != '-') {
			// A `sh -c` command may merely mention the script as part of a
			// longer command. Match a script argument, not arbitrary text.
			if (strpbrk(p, " \t\r\n")) {
				return false;
			}
			base = strrchr(p, '/');
			return strcmp(base ? base + 1 : p, "bt_init") == 0;
		}
		p = nul + 1;
	}
	return false;
}

static bool shell_running_bt_init(const char *pid, const char *comm) {
	if (strcmp(comm, "sh") != 0 && strcmp(comm, "ash") != 0 && strcmp(comm, "dash") != 0 &&
		strcmp(comm, "bash") != 0 && strcmp(comm, "busybox") != 0) {
		return false;
	}
	char path[320], cmdline[4096];
	snprintf(path, sizeof(path), "/proc/%s/cmdline", pid);
	FILE *f = fopen(path, "r");
	if (!f) {
		return false;
	}
	size_t got = fread(cmdline, 1, sizeof(cmdline), f);
	fclose(f);
	return shell_invokes_bt_init(cmdline, got);
}

// Walks /proc calling `visit` for every live process whose comm is `name`.
static void for_each_process(const char *name, void (*visit)(pid_t pid, void *user), void *user) {
	DIR *proc = opendir("/proc");
	if (!proc) {
		return;
	}
	struct dirent *de;
	while ((de = readdir(proc)) != NULL) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9') {
			continue;
		}
		char path[320], comm[64] = "";
		snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
		FILE *f = fopen(path, "r");
		if (!f) {
			continue;
		}
		if (fgets(comm, sizeof(comm), f)) {
			comm[strcspn(comm, "\r\n")] = '\0';
		}
		fclose(f);
		bool matches = comm_matches(comm, name);
		if (!matches && strcmp(name, "bt_init") == 0) {
			matches = shell_running_bt_init(de->d_name, comm);
		}
		if (!matches || process_is_zombie(de->d_name)) {
			continue;
		}
		visit((pid_t)strtol(de->d_name, NULL, 10), user);
	}
	closedir(proc);
}

static void count_one(pid_t pid, void *user) {
	(void)pid;
	(*(int *)user)++;
}

static bool process_running(const char *name) {
	int found = 0;
	for_each_process(name, count_one, &found);
	return found > 0;
}

// Kilobytes of resident memory held by the processes with this name. Only for
// the log line: it is what makes the saving checkable on the device instead of
// asserted here.
static void add_rss(pid_t pid, void *user) {
	char path[320];
	snprintf(path, sizeof(path), "/proc/%d/statm", (int)pid);
	FILE *f = fopen(path, "r");
	if (!f) {
		return;
	}
	long pages_total = 0, pages_resident = 0;
	if (fscanf(f, "%ld %ld", &pages_total, &pages_resident) == 2) {
		*(long *)user += pages_resident * (sysconf(_SC_PAGESIZE) / 1024);
	}
	fclose(f);
}

static long process_rss_kb(const char *name) {
	long total = 0;
	for_each_process(name, add_rss, &total);
	return total;
}

static void send_signal(pid_t pid, void *user) {
	int sig = *(int *)user;
	if (pid > 1) {
		kill(pid, sig);
	}
}

// SIGTERM every process with this name, wait for it to be gone, then SIGKILL
// whatever is left and wait again. Returns whether the name is gone when it
// finishes -- checked and not assumed, because a daemon left running with the
// interface convinced it had been stopped is exactly how Bluetooth ends up
// refusing to come back on.
//
// By name and not by a stored pid on purpose: bluetoothd re-execs itself and
// dbus can activate it, so a pid recorded at launch is not always the process
// that has to go.
static bool stop_process(const char *name) {
	if (!process_running(name)) {
		return true;
	}

	int sig = SIGTERM;
	for_each_process(name, send_signal, &sig);
	for (int waited = 0; waited < STOP_GRACE_MS && process_running(name); waited += 50) {
		sleep_ms(50);
	}
	if (!process_running(name)) {
		return true;
	}

	fprintf(stderr, "bluetooth: %s ignored SIGTERM, killing it\n", name);
	sig = SIGKILL;
	for_each_process(name, send_signal, &sig);
	// SIGKILL is not refused, but it is not instant either: a process blocked in
	// the kernel -- on the Bluetooth UART, for one -- dies when that call
	// returns and not before.
	for (int waited = 0; waited < 2000 && process_running(name); waited += 50) {
		sleep_ms(50);
	}
	return !process_running(name);
}

static long child_open_max(void) {
	long open_max = sysconf(_SC_OPEN_MAX);
	if (open_max < 64 || open_max > 4096) {
		open_max = 4096;
	}
	return open_max;
}

static void child_detach_from_player(long open_max, bool redirect_stdio) {
	if (chdir("/") != 0) {
		_exit(126);
	}
	int devnull = open("/dev/null", redirect_stdio ? O_RDWR : O_RDONLY);
	if (devnull >= 0) {
		dup2(devnull, STDIN_FILENO);
		if (redirect_stdio) {
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
		}
		if (devnull > STDERR_FILENO) {
			close(devnull);
		}
	}
	// Nothing of the player's: an inherited descriptor on the card (the on-card
	// log on stdout/stderr, or a remembered track opened on another thread)
	// keeps the mount busy across every USB export and shutdown unmount for as
	// long as the daemon runs.
	for (int fd = 3; fd < (int)open_max; fd++) {
		close(fd);
	}
}

// Starts a daemon and lets go of it. The double fork is what keeps it out of
// this process's children: the player must never have to reap a daemon it is
// not watching, and a daemon must never die because the player restarted.
//
// Standard descriptors go to /dev/null and every higher descriptor is closed:
// when card logging is on, descriptors 1 and 2 point at the microSD log, and
// other threads hold open card files without O_CLOEXEC. Inheriting any of them
// pins /mnt/sd_0 busy for the life of the Bluetooth stack. With the Bluetooth
// log enabled, bluetoothd and bluealsa send their diagnostics to syslog.
static bool spawn_daemon(const char *path, char *const argv[]) {
	long open_max = child_open_max();
	pid_t pid = fork();
	if (pid < 0) {
		fprintf(stderr, "bluetooth: fork for %s failed: %s\n", path, strerror(errno));
		return false;
	}
	if (pid == 0) {
		if (fork() != 0) {
			_exit(0); // the middle process leaves at once; init adopts the daemon
		}
		setsid();
		child_detach_from_player(open_max, true);
		execv(path, argv);
		_exit(127);
	}

	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
		// only reaping the middle process, which exits immediately
	}
	return true;
}

// bluez reads SIGUSR2 as "turn every debug line on", for good: there is no
// signal that turns them off again, so the next bluetoothd started without -d
// is what does.
void bluetooth_daemon_debug_on(void) {
	int sig = SIGUSR2;
	for_each_process("bluetoothd", send_signal, &sig);
}

// The one place a helper is still run and waited for. Only ever with a fixed
// argument list of this file's own making -- dbus-uuidgen and modprobe -- never
// with anything that came off the air.
static int run_and_wait(const char *path, char *const argv[], int timeout_ms) {
	long open_max = child_open_max();
	pid_t pid = fork();
	if (pid < 0) {
		return -1;
	}
	if (pid == 0) {
		child_detach_from_player(open_max, true);
		execv(path, argv);
		_exit(127);
	}

	int status = 0;
	for (int waited = 0;; waited += 25) {
		pid_t answered = waitpid(pid, &status, WNOHANG);
		if (answered == pid) {
			return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
		}
		if (answered < 0 && errno != EINTR) {
			return -1;
		}
		if (waited >= timeout_ms) {
			kill(pid, SIGKILL);
			while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
			}
			return -1;
		}
		sleep_ms(25);
	}
}

// ---------------------------------------------------------------------------
// the HCI transport, without hciconfig
//
// `hciconfig hci0 up` is two ioctls on an HCI socket and nothing else, so it is
// done here instead of forked. The constants are kernel UAPI and have not moved
// since the interface existed; they are spelled out rather than pulled from
// <bluetooth/bluetooth.h> because this rootfs has the library but not its
// headers, and the cross build has neither.
// ---------------------------------------------------------------------------

#define BT_AF_BLUETOOTH 31
#define BT_PROTO_HCI 1
#define BT_HCIDEVUP _IOW('H', 201, int)
#define BT_HCIDEVDOWN _IOW('H', 202, int)
#define BT_HCI_DEVICE 0

static int hci_ioctl(unsigned long request) {
	int fd = socket(BT_AF_BLUETOOTH, SOCK_RAW, BT_PROTO_HCI);
	if (fd < 0) {
		return -1; // no Bluetooth in this kernel at all
	}
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	int rc = ioctl(fd, request, BT_HCI_DEVICE);
	int kept = errno;
	close(fd);
	errno = kept;
	return rc;
}

// True when hci0 is up, or was already. EALREADY is the answer on a controller
// that is running, and it is not an error.
static bool hci_up(void) {
	if (hci_ioctl(BT_HCIDEVUP) == 0) {
		return true;
	}
	return errno == EALREADY;
}

static void hci_down(void) { (void)hci_ioctl(BT_HCIDEVDOWN); }

// ---------------------------------------------------------------------------
// uinput
//
// The media keys on a pair of headphones are not audio: bluez receives them over
// AVRCP and re-presents them as an input device, which it creates through
// /dev/uinput. That node does not exist on this rootfs -- nothing here ever
// wanted one -- and without it bluez has nowhere to put the keys, so it drops
// them and the buttons do nothing at all.
//
// Run before bluetoothd starts, so the node is there when the first pair of
// headphones connects.
// ---------------------------------------------------------------------------

static void ensure_uinput(void) {
	if (access("/dev/uinput", F_OK) == 0) {
		return;
	}

	char *argv[3] = {(char *)"modprobe", (char *)"uinput", NULL};
	run_and_wait("/sbin/modprobe", argv, 4000);
	if (access("/dev/uinput", F_OK) == 0) {
		fprintf(stderr, "bluetooth: /dev/uinput arrived with the module\n");
		return;
	}

	// Built in rather than loadable: only the node is missing. /proc/misc names
	// the minor the driver was given, and the major of a misc device is 10.
	FILE *f = fopen("/proc/misc", "r");
	if (!f) {
		return;
	}
	int minor = -1;
	char line[128];
	while (fgets(line, sizeof(line), f)) {
		int n = 0;
		char name[64];
		if (sscanf(line, "%d %63s", &n, name) == 2 && strcmp(name, "uinput") == 0) {
			minor = n;
			break;
		}
	}
	fclose(f);

	if (minor < 0) {
		fprintf(stderr, "bluetooth: no uinput in /proc/misc -- the headphone buttons cannot arrive\n");
		return;
	}
	if (mknod("/dev/uinput", S_IFCHR | 0600, makedev(10, (unsigned)minor)) != 0) {
		fprintf(stderr, "bluetooth: /dev/uinput (10,%d) not created: %s\n", minor, strerror(errno));
		return;
	}
	fprintf(stderr, "bluetooth: /dev/uinput created (10,%d)\n", minor);
}

// ---------------------------------------------------------------------------
// bringing the stack up
//
// Every step tests whether it is already done, waits on the thing that says it
// finished, and says so in the log. Nothing here sleeps for a fixed time and
// nothing here goes through a shell: the device address and the firmware name
// are arguments to execv, not words in a command line.
// ---------------------------------------------------------------------------

static void ensure_dbus(void) {
	if (process_running("dbus-daemon")) {
		return;
	}
	// A stale pid file stops dbus-daemon from starting at all, and it is stale
	// exactly when nothing is running -- which is what was just established.
	unlink("/var/run/messagebus.pid");
	mkdir("/var/lib/dbus", 0755);

	char id[64];
	if (!slurp(DBUS_MACHINE_ID, id, sizeof(id))) {
		// Written once and kept. The firmware's scripts regenerate it on every
		// Bluetooth start, so two runs of the same device look like two different
		// machines to anything that recorded it.
		char *argv[3] = {(char *)"dbus-uuidgen", (char *)"--ensure=" DBUS_MACHINE_ID, NULL};
		run_and_wait(DBUS_UUIDGEN_BIN, argv, 4000);
	}

	char *argv[3] = {(char *)"dbus-daemon", (char *)"--config-file=" DBUS_SYSTEM_CONF, NULL};
	spawn_daemon(DBUS_DAEMON_BIN, argv);
	for (int waited = 0; waited < 3000 && !process_running("dbus-daemon"); waited += 50) {
		sleep_ms(50);
	}
	fprintf(stderr, "bluetooth: dbus-daemon %s\n", process_running("dbus-daemon") ? "started" : "did NOT start");
}

// Older firmware can start /usr/bin/bt_init in the background. hci0 appearing
// is NOT the end of that script: it can still start another bluetoothd or
// switch the adapter back off afterwards. Wait for the script itself before
// taking over, including before starting D-Bus. A deadline is a failure, not
// permission to run two owners against the same UART.
//
// These callbacks let the wait policy be exercised without hardware; the real
// operations below still run only on the Bluetooth worker.
typedef struct {
	bool (*running)(const char *name);
	bool (*ready)(void);
	bool (*keep_waiting)(void);
	void (*sleep)(int ms);
} bt_startup_checks_t;

typedef enum {
	BT_TRANSPORT_READY,
	BT_TRANSPORT_START,
	BT_TRANSPORT_BUSY,
	BT_TRANSPORT_CANCELLED,
} bt_transport_wait_t;

static bool wait_out_stock_bringup(const bt_startup_checks_t *checks, int timeout_ms) {
	bool announced = false;
	for (int waited = 0;; waited += 200) {
		if (!checks->keep_waiting()) {
			return false;
		}
		if (!checks->running("bt_init")) {
			return true;
		}
		if (!announced) {
			fprintf(stderr, "bluetooth: waiting for the stock bt_init to finish\n");
			announced = true;
		}
		if (waited >= timeout_ms) {
			fprintf(stderr, "bluetooth: stock bt_init is still running; not taking over\n");
			return false;
		}
		checks->sleep(200);
	}
}

// brcm_patchram_plus normally stays alive for the lifetime of the transport.
// If it is already present but hci0 is not ready, wait for it: starting a
// second copy on the same tty would corrupt both. Only start our own after the
// existing process has actually exited, not merely because a deadline expired.
static bt_transport_wait_t wait_existing_transport(const bt_startup_checks_t *checks, int timeout_ms) {
	for (int waited = 0;; waited += 100) {
		if (!checks->keep_waiting()) {
			return BT_TRANSPORT_CANCELLED;
		}
		if (checks->ready()) {
			return BT_TRANSPORT_READY;
		}
		if (!checks->running("brcm_patchram_plus")) {
			return BT_TRANSPORT_START;
		}
		if (waited >= timeout_ms) {
			return BT_TRANSPORT_BUSY;
		}
		checks->sleep(100);
	}
}

static bool bluetooth_not_wanted(void) { return !bluetooth_still_wanted(); }

static const bt_startup_checks_t startup_checks = {process_running, hci_up, bluetooth_still_wanted, sleep_ms};
static const bt_startup_checks_t cleanup_checks = {process_running, hci_up, bluetooth_not_wanted, sleep_ms};

static void firmware_name(char *out, size_t size) {
	char vendor[32];
	// 0x81 is the AW-NB372SM; anything else, and a card with no chipvendor node
	// at all, takes the AP6212 blob -- which is the same choice the firmware's
	// script makes.
	if (slurp(BT_CHIPVENDOR, vendor, sizeof(vendor)) && strncmp(vendor, "0x81", 4) != 0) {
		snprintf(out, size, BT_FIRMWARE_DIR "/" BT_FIRMWARE_AP);
	} else {
		snprintf(out, size, BT_FIRMWARE_DIR "/" BT_FIRMWARE_AW);
	}
}

// AA:BB:CC:DD:EE:FF and nothing else. A file of the right length holding
// something else is no more usable than an empty one.
static bool address_is_shaped(const char *text) {
	if (strlen(text) != 17) {
		return false;
	}
	for (int i = 0; i < 17; i++) {
		if (i % 3 == 2) {
			if (text[i] != ':') {
				return false;
			}
		} else if (!isxdigit((unsigned char)text[i])) {
			return false;
		}
	}
	return true;
}

static void format_address(const unsigned char *bytes, char *out, size_t size) {
	snprintf(out, size, "%02X:%02X:%02X:%02X:%02X:%02X", bytes[0], bytes[1], bytes[2], bytes[3], bytes[4], bytes[5]);
}

// How long the Wi-Fi interface is given to appear before the address is made
// out of nothing instead. It is the difference between an address this device
// will arrive at again after the next factory reset and one it will not, and it
// is paid once in the life of the device.
#define WAIT_WIFI_MAC_MS 3000

// Six bytes taken from the Wi-Fi radio's address, with the last one moved on so
// the two radios of this device are not the same station, and with the
// locally-administered bit set -- which is what says the address was not bought
// from the IEEE and keeps it clear of any real vendor's range.
//
// The Wi-Fi address and not a random one because it is the only number on this
// board that is already unique to this unit and outlives everything: it is not
// in /usr/data, so a factory reset cannot take it. Derived from it, the
// Bluetooth address comes out the same after every reset, and headphones paired
// before one still recognise the player after it.
static bool address_from_wifi(char *out, size_t size) {
	char raw[64];
	// The radios come up on their own threads and this one can win. Worth
	// waiting for: the alternative is not a later Wi-Fi address, it is a
	// permanent random one written down in its place.
	for (int waited = 0; !slurp(BT_WIFI_MAC_FILE, raw, sizeof(raw)); waited += 200) {
		if (waited >= WAIT_WIFI_MAC_MS) {
			fprintf(stderr, "bluetooth: no %s after %d ms\n", BT_WIFI_MAC_FILE, WAIT_WIFI_MAC_MS);
			return false;
		}
		sleep_ms(200);
	}
	raw[strcspn(raw, "\r\n")] = '\0';
	unsigned parts[6];
	if (sscanf(raw, "%2x:%2x:%2x:%2x:%2x:%2x", &parts[0], &parts[1], &parts[2], &parts[3], &parts[4], &parts[5]) != 6) {
		return false;
	}
	unsigned char bytes[6];
	for (int i = 0; i < 6; i++) {
		bytes[i] = (unsigned char)parts[i];
	}
	bytes[0] = (unsigned char)((bytes[0] | 0x02) & 0xFE);
	bytes[5] = (unsigned char)(bytes[5] + 1);
	format_address(bytes, out, size);
	return true;
}

static bool address_from_random(char *out, size_t size) {
	unsigned char bytes[6];
	FILE *f = fopen("/dev/urandom", "rb");
	if (!f) {
		return false;
	}
	size_t got = fread(bytes, 1, sizeof(bytes), f);
	fclose(f);
	if (got != sizeof(bytes)) {
		return false;
	}
	bytes[0] = (unsigned char)((bytes[0] | 0x02) & 0xFE);
	format_address(bytes, out, size);
	return true;
}

// The address to hand brcm_patchram_plus, made and written down when the device
// has none.
//
// /usr/data/bt_macaddr.txt is written once, at the factory or by the stock
// bring-up. This player loads the chip's firmware itself and never goes through
// that bring-up, so on a unit where the file was never written there is no
// address at all and the radio does not come up -- which everything downstream
// reports as a missing bluetoothd.
//
// Written down rather than made afresh at every boot, because an address that
// changes is worse than one that was invented: every pair of headphones the
// user has paired holds a link key against the previous one, and none of them
// would match again.
static bool device_address(char *out, size_t size) {
	char stored[64];
	if (slurp(BT_MAC_FILE, stored, sizeof(stored))) {
		stored[strcspn(stored, "\r\n")] = '\0';
		if (address_is_shaped(stored)) {
			snprintf(out, size, "%s", stored);
			return true;
		}
		fprintf(stderr, "bluetooth: the address in %s is not an address; making one\n", BT_MAC_FILE);
	} else {
		fprintf(stderr, "bluetooth: %s is not there; making an address for this device\n", BT_MAC_FILE);
	}

	if (!address_from_wifi(out, size) && !address_from_random(out, size)) {
		return false;
	}

	int fd = open(BT_MAC_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		// The radio still comes up; it is the next boot that will have to make
		// the address again, and the headphones paired in between will not know
		// this device when it does.
		fprintf(stderr, "bluetooth: %s could not be written; %s will not survive a reboot\n", BT_MAC_FILE, out);
		return true;
	}
	char line[32];
	int len = snprintf(line, sizeof(line), "%s\n", out);
	bool written = write(fd, line, (size_t)len) == len;
	close(fd);
	fprintf(stderr, "bluetooth: this device is %s%s\n", out, written ? ", written down" : " but it was not written down");
	return true;
}

static bool ensure_transport(void) {
	if (!bluetooth_still_wanted()) {
		return false;
	}
	if (hci_up()) {
		return true;
	}

	switch_radio(true);
	if (process_running("brcm_patchram_plus")) {
		fprintf(stderr, "bluetooth: waiting for the existing HCI transport\n");
	}
	bt_transport_wait_t transport = wait_existing_transport(&startup_checks, WAIT_STOCK_BRINGUP_MS);
	if (transport == BT_TRANSPORT_READY) {
		return true;
	}
	if (transport == BT_TRANSPORT_BUSY) {
		fprintf(stderr, "bluetooth: HCI transport is still busy; not starting another on the UART\n");
		return false;
	}
	if (transport == BT_TRANSPORT_CANCELLED) {
		return false;
	}

	char address[64];
	if (!device_address(address, sizeof(address))) {
		fprintf(stderr, "bluetooth: no address for this device; the firmware cannot be loaded\n");
		return false;
	}

	char firmware[192];
	firmware_name(firmware, sizeof(firmware));

	char *argv[] = {
		(char *)"brcm_patchram_plus",
		(char *)"--enable_hci",
		(char *)"--baudrate",
		(char *)"3000000",
		(char *)"--no2bytes",
		(char *)"--patchram",
		firmware,
		(char *)BT_TRANSPORT_TTY,
		(char *)"--tosleep=50000",
		(char *)"--use_baudrate_for_download",
		(char *)"--enable_lpm",
		(char *)"--bd_addr",
		address,
		NULL,
	};
	// An old init script could have started while the address was being read.
	// Do not put another process on the UART if it did.
	if (!bluetooth_still_wanted()) {
		return false;
	}
	if (process_running("bt_init") || process_running("brcm_patchram_plus")) {
		fprintf(stderr, "bluetooth: another bring-up started; leaving the UART alone\n");
		return false;
	}
	fprintf(stderr, "bluetooth: loading %s over %s\n", firmware, BT_TRANSPORT_TTY);
	if (!spawn_daemon(BT_TRANSPORT_BIN, argv)) {
		return false;
	}

	uint32_t began = now_ms();
	for (int waited = 0; waited < WAIT_TRANSPORT_MS; waited += 100) {
		if (!bluetooth_still_wanted()) {
			return false;
		}
		if (hci_up()) {
			fprintf(stderr, "bluetooth: hci0 up after %u ms\n", now_ms() - began);
			return true;
		}
		sleep_ms(100);
	}
	fprintf(stderr, "bluetooth: hci0 did not arrive in %d ms\n", WAIT_TRANSPORT_MS);
	return false;
}

static bool ensure_bluetoothd(void) {
	// The firmware's agent has to go before this player's can be the default
	// one: bluez keeps exactly one, and whichever registered first answers every
	// pairing.
	if (process_running("bt-agent")) {
		fprintf(stderr, "bluetooth: stopping bt-agent; the player is the agent now\n");
		stop_process("bt-agent");
	}

	if (!btstack_service_ready("org.bluez") && !process_running("bluetoothd")) {
		// -E is the experimental interface and -C the SDP compatibility one. Both
		// are what the firmware starts it with.
		//
		// -d only with the Bluetooth log on (btlog.h): every debug line of
		// bluez, from the profile state machine to the AVDTP negotiation. What
		// bluetoothd says reaches that log through syslog, which it always
		// writes to and the log listens on -- so nothing changes about where
		// its output goes, and with the log off it goes nowhere, as on the
		// firmware.
		char *argv[5] = {(char *)"bluetoothd", (char *)"-E", (char *)"-C", NULL, NULL};
		if (btlog_enabled()) {
			argv[3] = (char *)"-d";
		}
		spawn_daemon(BLUETOOTHD_BIN, argv);
	}

	if (!btstack_wait_service("org.bluez", WAIT_BLUETOOTHD_MS)) {
		fprintf(stderr, "bluetooth: bluetoothd did not claim org.bluez\n");
		return false;
	}
	// The name on the bus is not the same as a controller bluez can drive: the
	// Adapter1 interface appears on /org/bluez/hci0 only once it has one.
	if (!btstack_wait_adapter(WAIT_BLUETOOTHD_MS)) {
		fprintf(stderr, "bluetooth: org.bluez is there but hci0 has no Adapter1\n");
		return false;
	}
	return true;
}

// Whether the bluealsa on this firmware understands an option, read from its own
// help text.
//
// /usr/bin/bluealsa is a file in the firmware, not part of this build, and the
// two that can be there do not take the same arguments: --io-rt-priority arrived
// after 4.1.1 and the stock daemon does not know it. getopt answers an unknown
// long option with a usage message and an exit, so passing one blind would not
// degrade the sound -- it would leave the device with no Bluetooth audio at all.
// One `bluealsa -h`, once per bring-up, buys the right to ask.
static const char *bluealsa_help(void) {
	static char help[8192];
	static bool asked;

	if (!asked) {
		asked = true;
		int fds[2];
		if (pipe(fds) != 0) {
			return false;
		}
		long open_max = child_open_max();
		pid_t pid = fork();
		if (pid < 0) {
			close(fds[0]);
			close(fds[1]);
			return false;
		}
		if (pid == 0) {
			dup2(fds[1], STDOUT_FILENO);
			dup2(fds[1], STDERR_FILENO);
			close(fds[0]);
			close(fds[1]);
			child_detach_from_player(open_max, false);
			char *argv[3] = {(char *)"bluealsa", (char *)"-h", NULL};
			execv(BLUEALSA_BIN, argv);
			_exit(127);
		}
		close(fds[1]);

		size_t used = 0;
		ssize_t got;
		while (used + 1 < sizeof(help) && (got = read(fds[0], help + used, sizeof(help) - 1 - used)) > 0) {
			used += (size_t)got;
		}
		help[used] = '\0';
		close(fds[0]);

		int status = 0;
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
		}
	}

	return help;
}

static bool bluealsa_knows_option(const char *option) {
	const char *help = bluealsa_help();
	return help[0] && strstr(help, option) != NULL;
}

// What this bluealsa can encode and what it can decode, read out of its own
// help text once per bring-up.
//
// It is the one fact none of this code can infer: which codecs are in the
// binary is a property of a file that ships with the firmware, not of this
// build. And the two lists need not be the same -- encoding a codec and
// decoding it are different libraries:
//
//   Available BT audio codecs:
//     a2dp-source:	SBC, AAC, aptX, aptX-HD, LDAC
//     a2dp-sink:	SBC, AAC, aptX, aptX-HD, LDAC
//
// What the help does not say is that being in the binary is not the same as
// being offered. See the -c arguments in ensure_bluealsa().
//
// The shape is matched outright -- the header, then a line per profile, "name:"
// and a comma separated list -- because searching for a section by name alone
// lands on the list of PROFILES, which says nothing about codecs.
static char local_source_codecs[BT_MAX_CODECS][BT_CODEC_MAX];
static int local_source_count;
static char local_sink_codecs[BT_MAX_CODECS][BT_CODEC_MAX];
static int local_sink_count;

// "  a2dp-source:\tSBC, AAC, aptX" -> the names, one per row.
static int parse_codec_line(const char *line, int length, char out[][BT_CODEC_MAX], int max) {
	const char *colon = memchr(line, ':', (size_t)length);
	if (!colon) {
		return 0;
	}
	const char *at = colon + 1;
	const char *end = line + length;
	int count = 0;

	while (at < end && count < max) {
		while (at < end && (*at == ' ' || *at == '\t' || *at == ',')) {
			at++;
		}
		int used = 0;
		while (at < end && *at != ',' && *at != ' ' && *at != '\t' && used + 1 < BT_CODEC_MAX) {
			out[count][used++] = *at++;
		}
		out[count][used] = '\0';
		if (used > 0) {
			count++;
		}
		while (at < end && *at != ',') {
			at++;
		}
	}
	return count;
}

static void read_local_codecs(void) {
	const char *help = bluealsa_help();
	if (!help[0]) {
		fprintf(stderr, "bluetooth: bluealsa did not answer -h; its codecs are unknown\n");
		return;
	}

	const char *at = strstr(help, "Available BT audio codecs:");
	if (!at) {
		fprintf(stderr, "bluetooth: this bluealsa does not list its codecs\n");
		return;
	}
	at = strchr(at, '\n');

	while (at) {
		at++;
		const char *end = strchr(at, '\n');
		int length = end ? (int)(end - at) : (int)strlen(at);
		const char *trimmed = at;
		while (length > 0 && (*trimmed == ' ' || *trimmed == '\t')) {
			trimmed++;
			length--;
		}
		if (length <= 0) {
			break; // the blank line that ends the section
		}

		if (strncmp(trimmed, "a2dp-source", 11) == 0) {
			local_source_count = parse_codec_line(trimmed, length, local_source_codecs, BT_MAX_CODECS);
		} else if (strncmp(trimmed, "a2dp-sink", 9) == 0) {
			local_sink_count = parse_codec_line(trimmed, length, local_sink_codecs, BT_MAX_CODECS);
		}
		at = end;
	}

	for (int i = 0; i < 2; i++) {
		bool source = i == 0;
		int count = source ? local_source_count : local_sink_count;
		char line[160] = "";
		size_t used = 0;
		for (int j = 0; j < count; j++) {
			const char *name = source ? local_source_codecs[j] : local_sink_codecs[j];
			int written = snprintf(line + used, sizeof(line) - used, "%s%s", used ? ", " : "", name);
			if (written < 0 || (size_t)written >= sizeof(line) - used) {
				break;
			}
			used += (size_t)written;
		}
		fprintf(stderr, "bluetooth: can %s %s\n", source ? "send" : "receive", used ? line : "nothing");
	}
}

// Being compiled in is not the same as being offered.
//
// bluez-alsa enables SBC and AAC and leaves every other A2DP codec off, and only
// the enabled ones are registered with bluez as endpoints. The other side sees
// the endpoints, never the binary: a phone with LDAC is offered AAC and SBC and
// nothing else while -h happily lists aptX, aptX-HD and LDAC. The help says
// what the binary contains; -c says what to put on the air.
//
// So every codec the help lists is asked for by name, minus the two that are
// already on -- SBC cannot be switched off at all, and asking for it is refused.
// An unknown name makes the daemon exit before it starts, which is why the names
// come from the daemon's own output and are not written here.
//
// The two lists overlap, so a name that is both encoded and decoded is asked for
// once: -c takes a codec, not a direction.
static int codecs_to_ask_for(char out[][BT_CODEC_MAX], int max) {
	int count = 0;
	for (int side = 0; side < 2; side++) {
		int listed = side == 0 ? local_source_count : local_sink_count;
		for (int i = 0; i < listed && count < max; i++) {
			const char *name = side == 0 ? local_source_codecs[i] : local_sink_codecs[i];
			if (strcasecmp(name, "SBC") == 0 || strcasecmp(name, "AAC") == 0) {
				continue;
			}
			bool seen = false;
			for (int j = 0; j < count && !seen; j++) {
				seen = strcasecmp(out[j], name) == 0;
			}
			if (!seen) {
				snprintf(out[count++], BT_CODEC_MAX, "%s", name);
			}
		}
	}
	return count;
}

bool bluetooth_receiver_profile(void) {
	pthread_mutex_lock(&lock);
	bool wanted = g_receiver_profile;
	pthread_mutex_unlock(&lock);
	return wanted;
}

static bool receiver_profile_wanted(void) { return bluetooth_receiver_profile(); }

// A scan is also a pairing window: answer the car's inquiry while looking
// for one. Keep the page/SonixLink request separate so ending a scan restores
// that owner rather than clearing it.
// RX is discoverable once its A2DP sink is up. Otherwise visibility follows
// the active scan or the page's explicit request (e.g. SonixLink).
static bool effective_discoverable(void) {
	pthread_mutex_lock(&lock);
	bool visible = g_receiver_profile || g_discoverable || g_scanning;
	pthread_mutex_unlock(&lock);
	return visible;
}

typedef struct {
	bool has_source;
	bool has_sink;
	bool car; // started with the car options, see "car mode" below
} bluealsa_profiles_t;

static void bluealsa_cmdline_scan(const char *args, size_t len, bluealsa_profiles_t *out) {
	if (!args || !out) {
		return;
	}
	for (size_t at = 0; at < len; at += strlen(args + at) + 1) {
		if (strcmp(args + at, "a2dp-source") == 0) {
			out->has_source = true;
		} else if (strcmp(args + at, "a2dp-sink") == 0) {
			out->has_sink = true;
		} else if (strcmp(args + at, "--a2dp-force-audio-cd") == 0 || strcmp(args + at, "--codec=-AAC") == 0 ||
				   strcmp(args + at, "-AAC") == 0) {
			out->car = true;
		}
	}
}

static void profiles_in_cmdline(pid_t pid, void *user) {
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/cmdline", (int)pid);
	char args[1024];
	FILE *f = fopen(path, "rb");
	if (!f) {
		return;
	}
	size_t got = fread(args, 1, sizeof(args) - 1, f);
	fclose(f);
	args[got] = '\0';
	bluealsa_cmdline_scan(args, got, (bluealsa_profiles_t *)user);
}

// Whether the running bluealsa matches the active direction: a2dp-sink alone in
// receiver (RX) mode, or a2dp-source alone in transmitter (TX) mode, matching
// stock V1's /usr/bin/bluealsa_profile.
static bool bluealsa_matches_profile(bool want_sink) {
	bluealsa_profiles_t found = {0};
	for_each_process("bluealsa", profiles_in_cmdline, &found);
	return want_sink ? (found.has_sink && !found.has_source) : (found.has_source && !found.has_sink);
}

// ---------------------------------------------------------------------------
// car mode
//
// Issue 265: two Tesla Model Y, both paired, both showing the track and obeying
// the wheel buttons, and both silent while the music carried on through the
// jack. The Bluetooth log has the same sequence all seven times a stream was
// made:
//
//   - the car makes the link and opens the A2DP signalling channel itself,
//     about 250 ms later, and then asks for nothing;
//   - bluez waits thirty seconds for it (this firmware's bluetoothd; upstream
//     waits one), and then configures the stream on its own;
//   - bluez takes the first local endpoint whose codec the car also lists,
//     which is AAC, and bluealsa answers the car's "AAC, 8 to 96 kHz" with the
//     highest rate both ends name: MPEG-2 AAC LC at 96000 Hz;
//   - the car accepts the configuration, the open and the start, takes more
//     than 120,000 media packets over 23 minutes with its volume at 61 of 127,
//     and plays none of them.
//
// Nothing else in the logs was ever sent AAC above 48 kHz (the Buds2 Pro take
// 48 kHz and play), and no phone sends it either: 44.1 or 48 kHz is all a car
// has ever been tested with. That is the reasoning, and it is reasoning: the
// logs prove what was sent and that it was accepted, not why it was silent.
//
// The configuration cannot be changed once it is made. Both attempts to do it
// in place (08:21:02 and 08:22:34 on Nov 9) ended with the car refusing the
// new media channel with "security block" and dropping the link. And bluez
// takes no advice about which endpoint to use. What can be decided from here is
// which endpoints exist when bluez looks, and that is a daemon option: so for a
// car, bluealsa is started again in time with the plainest A2DP there is --
// SBC only, 44.1 kHz only.
//
//   [bluetooth]
//   car_mode = auto    for a device whose class says hands-free or car audio
//            = on      for every device
//            = off     never
//   car_codec = sbc    SBC at 44.1 kHz
//             = aac    AAC stays on offer, at 44.1 kHz as a phone sends it
//
// "In time" is the three seconds invite_sinks() already waits after a link,
// which is inside bluez's thirty: the restart takes about 0.6 s, the signalling
// channel the car opened is not affected by it, and what bluez finds when its
// timer runs out is the new daemon's endpoints. Not earlier than that: the car
// opens its channel a quarter of a second after the link, and while bluealsa
// is away there is nothing listening for it.
// ---------------------------------------------------------------------------

#define COD_MINOR_HANDSFREE 0x02
#define COD_MINOR_CAR_AUDIO 0x08
#define CAR_MODE_SETTLE_MS 1500	 // a new daemon's endpoints reach bluez after its bus name
#define CAR_MODE_LINGER_MS 20000 // a car that drops the link is usually back at once

typedef enum { CAR_MODE_OFF, CAR_MODE_AUTO, CAR_MODE_ON } car_mode_t;

// What the daemon is started with, plainest first. The daemon is a file in the
// firmware and whether it takes an option is partly found out by trying: one
// that does not come up is started again a stage further down.
enum { CAR_STAGE_SBC = 0, CAR_STAGE_CD = 1, CAR_STAGE_NONE = 2 };

static char g_car_mac[BT_MAC_MAX]; // worker only: the car bluealsa is in car mode for
static uint32_t g_car_gone_since;  // worker only: when that car was first seen unlinked
static int g_car_stage_floor;	   // worker only: stages this daemon turned out not to take

static car_mode_t car_mode_setting(void) {
	const char *value = config_get("bluetooth", "car_mode", "auto");
	if (strcasecmp(value, "off") == 0 || strcmp(value, "0") == 0) {
		return CAR_MODE_OFF;
	}
	if (strcasecmp(value, "on") == 0 || strcmp(value, "1") == 0) {
		return CAR_MODE_ON;
	}
	return CAR_MODE_AUTO;
}

// Major class Audio/Video with the minor class a car announces: "hands-free"
// (both Teslas, 0x240408) or "car audio". Headphones, earbuds and speakers
// have minor classes of their own and are not touched.
static bool cod_is_car(unsigned cod) {
	unsigned minor = (cod >> 2) & 0x3f;
	return ((cod >> 8) & 0x1f) == 0x04 && (minor == COD_MINOR_HANDSFREE || minor == COD_MINOR_CAR_AUDIO);
}

// The stage the setting asks for, whether or not a car is there.
static int car_stage_configured(void) {
	int stage = strcasecmp(config_get("bluetooth", "car_codec", "sbc"), "aac") == 0 ? CAR_STAGE_CD : CAR_STAGE_SBC;
	return stage < g_car_stage_floor ? g_car_stage_floor : stage;
}

// The stage bluealsa should be running at now.
static int car_stage(void) {
	car_mode_t mode = car_mode_setting();
	if (receiver_profile_wanted() || mode == CAR_MODE_OFF || (mode == CAR_MODE_AUTO && !g_car_mac[0])) {
		return CAR_STAGE_NONE;
	}
	return car_stage_configured();
}

// The arguments a stage adds, three at most; returns how many.
//
// --a2dp-force-audio-cd makes 44.1 kHz the rate of every codec when the other
// end has it, which every A2DP sink must. A "-" in front of a codec name takes
// that codec off the list (bluez-alsa 4.1.1, main.c) and is what removes the
// AAC endpoints bluez would otherwise pick first.
static int car_options(int stage, const char *out[3]) {
	int count = 0;
	if (stage >= CAR_STAGE_NONE) {
		return 0;
	}
	if (bluealsa_knows_option("--a2dp-force-audio-cd")) {
		out[count++] = "--a2dp-force-audio-cd";
	}
	if (stage == CAR_STAGE_SBC) {
		if (bluealsa_knows_option("--codec=")) {
			out[count++] = "--codec=-AAC";
		} else {
			out[count++] = "-c";
			out[count++] = "-AAC";
		}
	}
	return count;
}

static bool car_mode_possible(void) {
	const char *options[3];
	return car_options(car_stage_configured(), options) > 0;
}

static bool car_mode_applies(const btstack_device_t *dev) {
	return car_mode_setting() == CAR_MODE_AUTO && cod_is_car(dev->cod) && !dev->audio_source && car_mode_possible();
}

static bool bluealsa_has_car_options(void) {
	bluealsa_profiles_t found = {0};
	for_each_process("bluealsa", profiles_in_cmdline, &found);
	return found.car;
}

// Waits for bluealsa's name on the bus and gives up as soon as the process has
// gone: a daemon that does not know one of its arguments says so and exits at
// once, and six seconds of waiting for it are six of the thirty there are.
static bool wait_bluealsa_or_exit(int timeout_ms) {
	for (int waited = 0; waited < timeout_ms; waited += 500) {
		if (btstack_wait_service("org.bluealsa", 500)) {
			return true;
		}
		if (!process_running("bluealsa")) {
			return false;
		}
	}
	return false;
}

static bool ensure_bluealsa(void) {
	// Before the daemon, not after: the help text comes from running the binary
	// with -h, not from the bus, and the -c arguments below are built out of it.
	static bool codecs_read;
	if (!codecs_read) {
		codecs_read = true;
		read_local_codecs();
	}

	// A daemon left from before -- the stock bring-up, or a run of this player
	// with the receiver open -- may carry the other profile.
	bool want_sink = receiver_profile_wanted();
	if (process_running("bluealsa") && !bluealsa_matches_profile(want_sink)) {
		fprintf(stderr, "bluetooth: bluealsa profile does not match %s mode; starting it again\n",
				want_sink ? "RX (a2dp-sink)" : "TX (a2dp-source)");
		stop_process("bluealsa");
		sleep_ms(300);
	}

	// The same for car mode: a daemon left from a run that ended with a car
	// linked would give every pair of headphones SBC at 44.1 kHz, and one left
	// from before a car was seen would give the car what it does not play.
	if (want_sink) {
		g_car_mac[0] = '\0';
	}
	int stage = car_stage();
	const char *car_args[3];
	int car_count = car_options(stage, car_args);
	bool started_for_car = false;
	if (process_running("bluealsa") && bluealsa_has_car_options() != (car_count > 0)) {
		fprintf(stderr, "bluetooth: bluealsa is running %s the car options; starting it again\n",
				car_count > 0 ? "without" : "with");
		stop_process("bluealsa");
		sleep_ms(300);
	}

	if (!process_running("bluealsa")) {
		// The source half of A2DP always, the sink half only while the receiver
		// page is open, as on the stock firmware.
		//
		// As a source the stream is encoded here and the level goes to the
		// headphones over AVRCP. As a sink a phone or a computer encodes and this
		// device decodes, which is Bluetooth receiver mode.
		//
		// bluez builds the local SDP record and the class of device out of the
		// endpoints bluealsa registers. With the sink endpoints the class says
		// "Rendering" and the record lists an Audio Sink, and some speakers (an
		// LG FJ5) then refuse the A2DP channel from this device with "security
		// block". Without them a MacBook finds no profile in common and cannot
		// stream here, which only matters with the receiver open.
		//
		// --keep-alive holds the A2DP transport for a few seconds after the last
		// PCM client closes, instead of releasing it at once. It is off by default
		// because of the silence at a track change: the reopen then finds the
		// Bluetooth socket still valid and reuses it, and a reuse sends no AVDTP
		// START, so nothing tells the sink to start rendering again -- the writes
		// go through, the encoder keeps up, the queue drains at exactly the right
		// rate, and the headphones throw away every packet. Selecting a codec by
		// hand brings the sound back because it forces the configuration to be
		// made again from scratch.
		//
		// At 0 the transport is released and re-acquired around every track
		// change, and the acquire is what sends the START. The cost is a pause
		// while that happens.
		//
		//   [bluetooth]
		//   keep_alive_secs = 5   hold it
		//
		int keep_alive = (int)config_get_int("bluetooth", "keep_alive_secs", 0);
		char keepalive[32];
		snprintf(keepalive, sizeof(keepalive), "--keep-alive=%d", keep_alive < 0 ? 0 : keep_alive);
		//
		// --io-rt-priority puts bluealsa's encoder threads on SCHED_FIFO. The
		// encoding does not happen in this process, it happens in bluealsa, one
		// thread per stream, and by default that thread has the same claim on the
		// one core as LVGL does.
		//
		// It stays a setting because the ordering between encoder and decoder is
		// a question a listen answers better than an argument does:
		//
		//   [bluetooth]
		//   io_rt_priority = 0    no option at all
		//                  = 8    below this player's playback thread (SCHED_RR 10)
		//                  = 12   above it
		//
		// The encoder is the side with the hard deadline -- a packet every few
		// milliseconds or the sink hears a gap -- while the decoder has 750 ms of
		// buffer as slack, which is the argument for 12. A consumer that outranks
		// its producer on a single core is the argument for 8.
		char rtprio[32] = {0};
		int wanted = (int)config_get_int("bluetooth", "io_rt_priority", 12);
		bool rt = wanted > 0 && bluealsa_knows_option("--io-rt-priority");
		if (rt) {
			snprintf(rtprio, sizeof(rtprio), "--io-rt-priority=%d", wanted);
			fprintf(stderr, "bluetooth: encoder threads at SCHED_FIFO %d\n", wanted);
		} else if (wanted > 0) {
			fprintf(stderr, "bluetooth: this bluealsa has no --io-rt-priority; the encoder stays at normal "
							"priority\n");
		}
		// LDAC's bit rate. A daemon option and not a per-link one: it is read
		// here and nowhere else, which is why changing it restarts the daemon.
		// Adaptive is the default because it is the one that survives a bad
		// link -- 990 kbps into a pocket is 990 kbps of dropouts.
		char ldac[48] = {0};
		const char *quality = bluetooth_ldac_quality();
		if (strcmp(quality, "abr") == 0) {
			if (bluealsa_knows_option("--ldac-abr")) {
				snprintf(ldac, sizeof(ldac), "--ldac-abr");
			}
		} else if (bluealsa_knows_option("--ldac-quality")) {
			snprintf(ldac, sizeof(ldac), "--ldac-quality=%s", quality);
		}
		if (ldac[0]) {
			fprintf(stderr, "bluetooth: LDAC %s\n", ldac);
		} else if (strcmp(quality, "abr") == 0) {
			// Nothing was said about LDAC's bit rate at all. Silent here means
			// the encoder runs at whatever this build defaults to, which is
			// exactly what a "LDAC is noisy" report needs to see first (issue
			// 623): adaptive, 990 or 660 fixed -- the log has to say which.
			fprintf(stderr, "bluetooth: LDAC quality: no --ldac-abr and no --ldac-quality on this build; the encoder's own default applies\n");
		} else {
			fprintf(stderr, "bluetooth: LDAC quality %s: this bluealsa has no --ldac-quality; the encoder's own default applies\n", quality);
		}

		char codecs[BT_MAX_CODECS][BT_CODEC_MAX];
		int codec_count = codecs_to_ask_for(codecs, BT_MAX_CODECS);

		// A car gets none of the extra codecs: the point of car mode is that
		// only one configuration is left for bluez to choose.
		if (car_count > 0) {
			codec_count = 0;
			started_for_car = true;
		}

		char *argv[14 + BT_MAX_CODECS * 2];
		int at = 0;
		argv[at++] = (char *)"bluealsa";
		argv[at++] = (char *)"-p";
		argv[at++] = (char *)(want_sink ? "a2dp-sink" : "a2dp-source");
		fprintf(stderr, "bluetooth: bluealsa with A2DP %s only\n", want_sink ? "sink (RX)" : "source (TX)");
		argv[at++] = (char *)"--a2dp-volume";
		argv[at++] = keepalive;
		if (rt) {
			argv[at++] = rtprio;
		}
		if (ldac[0]) {
			argv[at++] = ldac;
		}
		for (int i = 0; i < codec_count; i++) {
			argv[at++] = (char *)"-c";
			argv[at++] = codecs[i];
		}
		for (int i = 0; i < car_count; i++) {
			argv[at++] = (char *)car_args[i];
		}
		if (car_count > 0) {
			fprintf(stderr, "bluetooth: car mode: %s at 44.1 kHz and no other codec%s%s\n",
					stage == CAR_STAGE_SBC ? "SBC" : "SBC and AAC", g_car_mac[0] ? ", for " : "", g_car_mac);
		}
		// With the Bluetooth log on, bluealsa's complaints go to syslog so they
		// land in that log, stamped and in order with bluez's; otherwise they
		// stay on stderr, which is the player's log.
		if (btlog_enabled() && bluealsa_knows_option("--syslog")) {
			argv[at++] = (char *)"--syslog";
		}
		argv[at] = NULL;
		if (codec_count) {
			char line[160] = "";
			size_t used = 0;
			for (int i = 0; i < codec_count; i++) {
				int written = snprintf(line + used, sizeof(line) - used, "%s%s", used ? ", " : "", codecs[i]);
				if (written < 0 || (size_t)written >= sizeof(line) - used) {
					break;
				}
				used += (size_t)written;
			}
			fprintf(stderr, "bluetooth: offering %s on top of SBC and AAC\n", line);
		}
		fprintf(stderr, "bluetooth: the A2DP transport stays up %d s after the last client\n", keep_alive);
		spawn_daemon(BLUEALSA_BIN, argv);
	}
	if (!(started_for_car ? wait_bluealsa_or_exit(WAIT_BLUEALSA_MS)
						  : btstack_wait_service("org.bluealsa", WAIT_BLUEALSA_MS))) {
		if (started_for_car) {
			// Not a reason to be left with no Bluetooth audio at all: the next
			// stage down asks for less, and the last one is the daemon as it
			// is started for everything else.
			g_car_stage_floor = stage + 1;
			fprintf(stderr, "bluetooth: bluealsa did not come up with the car options; %s\n",
					g_car_stage_floor < CAR_STAGE_NONE ? "trying with fewer"
													   : "car mode is not possible with this daemon");
			stop_process("bluealsa");
			sleep_ms(300);
			return ensure_bluealsa();
		}
		fprintf(stderr, "bluetooth: bluealsa did not claim org.bluealsa\n");
		return false;
	}

	// Which daemon actually answered. /usr/bin/bluealsa is a file in the
	// firmware and not part of this build, so the version is a fact to read,
	// not one to assume: the stock 4.1.1 and the 4.3.1 built for this player
	// behave differently on drain and on poll.
	char version[32];
	if (btstack_bluealsa_version(version, sizeof(version))) {
		fprintf(stderr, "bluetooth: bluealsa v%s on the bus\n", version);
	}
	return true;
}

static void read_local_name(void) {
	// What the user chose wins over the firmware's file, which is on a
	// read-only filesystem and is the factory name.
	const char *chosen = config_get("wireless", "bt_name", "");
	if (chosen && chosen[0]) {
		pthread_mutex_lock(&lock);
		snprintf(g_local_name, sizeof(g_local_name), "%s", chosen);
		pthread_mutex_unlock(&lock);
		return;
	}

	char buf[BT_NAME_MAX];
	if (!slurp(BT_NAME_FILE, buf, sizeof(buf))) {
		return;
	}
	buf[strcspn(buf, "\r\n")] = '\0';
	if (buf[0]) {
		pthread_mutex_lock(&lock);
		snprintf(g_local_name, sizeof(g_local_name), "%s", buf);
		pthread_mutex_unlock(&lock);
	}
}

bool bluetooth_available(void) {
	// A device with Bluetooth has the radio switch, or a controller already
	// attached, or the loader that attaches one. A device without has none.
	return access("/sys/class/rfkill/rfkill0", F_OK) == 0 || access("/sys/class/bluetooth", F_OK) == 0 ||
		   access(BT_TRANSPORT_BIN, F_OK) == 0;
}

// ---------------------------------------------------------------------------
// jobs and state
// ---------------------------------------------------------------------------

static void set_op(bt_op_t op, const char *name) {
	pthread_mutex_lock(&lock);
	g_op = op;
	if (name) {
		snprintf(g_op_name, sizeof(g_op_name), "%s", name);
	}
	pthread_mutex_unlock(&lock);
}

static void do_read_codecs(void);

static void read_sink_rate(const char *mac) {
	btstack_stream_t info;
	unsigned rate = (mac && mac[0] && btstack_stream_info(mac, false, &info)) ? info.rate : 0;
	pthread_mutex_lock(&lock);
	g_sink_rate = rate;
	pthread_mutex_unlock(&lock);
}
static void do_auto_codec(const char *mac);

// The device the automatic codec choice has already been made for. Cleared when
// the audio goes, so plugging the same headphones back in asks again.
static char codec_auto_done[BT_MAC_MAX]; // worker only

// Points the playback thread at the right ALSA device: the bluealsa PCM of
// whatever is connected while there is an A2DP sink, the jack otherwise. Called
// whenever either of those two things can have changed. The name is picked up at
// the next PCM open; nothing here interrupts a running stream.
//
// "The jack otherwise" is the jack, and not whatever else happens to be
// plugged in. This function has two callers and neither of them knows about the
// USB-C port: one is a device connecting or dropping off the A2DP link, the
// other is the radio being taken down -- by the idle park, by the switch, or by
// the shutdown path. Handing the player NULL in both cases means the next PCM
// open is `default`, which is the CS43198, and it does that whether or not a
// dongle is on the USB-C port being driven by usbaudio.c.
//
// That is a sound that moves under a running stream. The player reopens on
// route changes and on the next track, so the music comes back out of the jack
// while the DAC out on the cable is still the thing the user plugged in and the
// interface still draws the USB-C glyph for it. On the V1 it is the answer to
// "why did the dongle go quiet after a minute and a half": the screen blanks
// thirty seconds after the last touch, Bluetooth is parked a minute after
// *that*, and the teardown calls this -- about ninety seconds after somebody
// last pressed a button with a track playing. usbaudio.c's poll then saw
// active_card still set and did nothing, which is why it looked like a dead
// dongle rather than a re-route.
//
// So a card on the USB-C port is left alone. It is not this function's to give
// away: usbaudio.c owns that route and clears it when the port empties. Only a
// route that is not a bluealsa one is a route that has to move -- a jack, or
// the default, both of which this call does own.
static void apply_output_routing(void) {
	char current[160];
	audio_get_output_device(current, sizeof(current));
	bool on_usb_card = strncmp(current, "plughw:", 7) == 0 || strncmp(current, "hw:", 3) == 0;

	char pcm[128];
	bluetooth_output_pcm(pcm, (int)sizeof(pcm));
	if (!pcm[0] && on_usb_card) {
		// Nothing to play over the air, and the sound is already leaving by a
		// route this does not own.
		return;
	}
	audio_set_output_device(pcm[0] ? pcm : NULL);
}

// True when `name` is only the device's own address dressed up -- bluez uses
// "AA-BB-CC-DD-EE-FF" as the alias of anything that never told it a name.
// Compared with the separators stripped, so ':' and '-' are the same thing.
static bool name_is_just_address(const char *name, const char *mac) {
	const char *a = name;
	const char *b = mac;

	if (!name[0]) {
		return true;
	}

	for (;;) {
		while (*a == ':' || *a == '-' || *a == ' ') {
			a++;
		}
		while (*b == ':' || *b == '-' || *b == ' ') {
			b++;
		}
		if (!*a || !*b) {
			return !*a && !*b;
		}
		if ((*a | 0x20) != (*b | 0x20)) {
			return false;
		}
		a++;
		b++;
	}
}

// The template the firmware keeps at /usr/data/alsa.conf, whose device address
// the stock player rewrites whenever a sink connects. Kept in step here for the
// same reason: it is the file the patched bluealsa reads its LDAC and UAT
// quality settings from.
#define BT_ALSA_CONF "/usr/data/alsa.conf"

// The stock bt_init creates this template on first boot. New firmware no longer
// runs that script, so supply the same defaults when the first sink connects.
// O_EXCL preserves an existing (possibly user-edited) config, including one
// created by older firmware. A failed write must not leave a partial template.
static bool ensure_alsa_conf_template(const char *path) {
	static const char defaults[] = "pcm.bt_alsa_sink {\n"
								 "    type plug\n"
								 "    slave {\n"
								 "        pcm {\n"
								 "            type bluealsa\n"
								 "            device XX:XX:XX:XX:XX:XX\n"
								 "            profile \"a2dp\"\n"
								 "            codec \"ldac\"\n"
								 "            ldac_eqmid \"LDAC_ABR\"\n"
								 "            uat_eqmid \"UAT_600\"\n"
								 "        }\n"
								 "    }\n"
								 "}\n";
	int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
	if (fd < 0) {
		if (errno == EEXIST) {
			return true;
		}
		fprintf(stderr, "bluetooth: could not create %s: %s\n", path, strerror(errno));
		return false;
	}

	size_t used = 0;
	while (used < sizeof(defaults) - 1) {
		ssize_t n = write(fd, defaults + used, sizeof(defaults) - 1 - used);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			break;
		}
		used += (size_t)n;
	}
	bool complete = used == sizeof(defaults) - 1;
	if (close(fd) != 0) {
		complete = false;
	}
	if (!complete) {
		unlink(path);
		fprintf(stderr, "bluetooth: could not finish %s\n", path);
		return false;
	}
	fprintf(stderr, "bluetooth: created the default %s\n", path);
	return true;
}

// Rewrites the template's device address, and one thing more: when the
// player's saved LDAC quality is adaptive, a `ldac_eqmid` line that says
// otherwise is written back to LDAC_ABR. The file is what the patched
// bluealsa reads its LDAC and UAT settings from, and a file left behind by
// the stock player may still say a fixed 990 or 660 against this player's
// default of adaptive -- which pins the encoder at that rate however the
// link fares, the one software way to get "LDAC noisy, aptX/SBC fine"
// (issue 623). A fixed choice stays with the daemon option alone: what
// spelling a fixed mode wants in this file is not known, and a guessed one
// could stop the daemon reading the setting at all.
static void rewrite_alsa_conf_file(const char *path, const char *mac, const char *quality) {
	char before[4096];
	if (!ensure_alsa_conf_template(path) || !slurp(path, before, sizeof(before))) {
		return;
	}
	if (strlen(before) == sizeof(before) - 1) {
		// slurp took the first 4095 bytes of a longer file: not all of it is
		// here, and writing back would throw the tail away. Leave it alone.
		return;
	}

	char after[4096];
	size_t used = 0;
	char *save = NULL;
	bool adaptive = strcmp(quality, "abr") == 0;

	for (char *line = strtok_r(before, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char rewritten[256];
		const char *emit = line;

		// The key with only whitespace in front of it: a line that merely
		// mentions ldac_eqmid later on is not the setting.
		const char *key = line;
		while (*key == ' ' || *key == '\t') {
			key++;
		}
		size_t indent = (size_t)(key - line);
		if (adaptive && strncmp(key, "ldac_eqmid", 10) == 0 && (key[10] == ' ' || key[10] == '\t')) {
			const char *value = key + 10;
			while (*value == ' ' || *value == '\t') {
				value++;
			}
			char word[32] = {0};
			size_t length = 0;
			while (value[length] && value[length] != ' ' && value[length] != '\t' && length < sizeof(word) - 1) {
				length++;
			}
			memcpy(word, value, length);
			// The template writes the value quoted ("LDAC_ABR"); an unquoted
			// one is taken as it stands.
			if (word[0] == '"' && length >= 2 && word[length - 1] == '"') {
				word[length - 1] = '\0';
				memmove(word, word + 1, length - 1);
			}
			if (strcasecmp(word, "LDAC_ABR") != 0) {
				snprintf(rewritten, sizeof(rewritten), "%.*sldac_eqmid \"LDAC_ABR\"", (int)indent, line);
				emit = rewritten;
				fprintf(stderr, "bluetooth: alsa.conf said ldac_eqmid %s; written back to \"LDAC_ABR\" for the saved quality\n", word);
			}
		} else if (strncmp(line, "pcm.", 4) == 0) {
			snprintf(rewritten, sizeof(rewritten), "pcm.bluealsa:DEV=%s {", mac);
			emit = rewritten;
		} else {
			const char *device = strstr(line, "device ");
			if (device) {
				int keep = (int)(device - line) + (int)strlen("device ");
				snprintf(rewritten, sizeof(rewritten), "%.*s%s", keep, line, mac);
				emit = rewritten;
			}
		}

		int written = snprintf(after + used, sizeof(after) - used, "%s\n", emit);
		if (written < 0 || (size_t)written >= sizeof(after) - used) {
			return; // would not fit: leave the file exactly as it was
		}
		used += (size_t)written;
	}

	FILE *f = fopen(path, "w");
	if (!f) {
		return;
	}
	fwrite(after, 1, used, f);
	fclose(f);
}

static void rewrite_alsa_conf(const char *mac) {
	rewrite_alsa_conf_file(BT_ALSA_CONF, mac, bluetooth_ldac_quality());
}

// One line on what the saved LDAC quality asks of the encoder: the fixed
// modes by their bit rate, adaptive by what it does. For the log, which has
// to be able to show which of them a noisy LDAC link was running (issue 623).
static const char *ldac_quality_blurb(const char *quality) {
	if (strcmp(quality, "high") == 0) {
		return "990 kbps fixed";
	}
	if (strcmp(quality, "standard") == 0) {
		return "660 kbps fixed";
	}
	if (strcmp(quality, "mobile") == 0) {
		return "330 kbps fixed";
	}
	return "adaptive, the encoder follows the link";
}

// The bluealsa PCM object is the truth for "is there anything to write to", and
// it is also allowed to blink. A track change closes the PCM and opens it again;
// without --keep-alive bluealsa releases the A2DP transport in between, and
// headphones that see the stream stop can drop the link and rebuild it a couple
// of seconds later. Following that blink instantly sends the music to the jack
// and back at every track change, which is worse than waiting for it.
//
// So the sink going is believed only when bluez agrees that the device is no
// longer connected, or when it has stayed gone this long.
#define A2DP_GRACE_MS 3000
static uint32_t a2dp_missing_since; // worker only

// Whether bluez still reports an ACL link to this address.
static bool device_still_connected(const char *mac) {
	bool connected = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count && !connected; i++) {
		connected = g_paired[i].connected && strcasecmp(g_paired[i].mac, mac) == 0;
	}
	pthread_mutex_unlock(&lock);
	return connected;
}

// Takes the audio state from bluealsa's PCM objects and moves the sound with it.
// The PCM exists exactly while there is something to write to, which is the
// distinction that matters: an ACL link can be up with no audio profile on it
// at all, and that is what "it says connected and plays nothing" is.
static void refresh_audio_state(void) {
	char mac[BT_MAC_MAX];
	bool sink = btstack_audio_sink(mac, sizeof(mac));

	if (sink) {
		a2dp_missing_since = 0;
		if (g_bluealsa_restarted) {
			g_bluealsa_restarted = false;
			// Before the player is told: it opens the stream again at once, at
			// the rate this reads. See below.
			read_sink_rate(mac);
			pthread_mutex_lock(&lock);
			g_output_generation++;
			pthread_mutex_unlock(&lock);
			fprintf(stderr, "bluetooth: the stream is back on the new bluealsa; the player opens it again\n");
		}
	} else {
		pthread_mutex_lock(&lock);
		bool had_sink = g_a2dp_connected;
		char last[BT_MAC_MAX];
		copy_field(last, sizeof(last), g_a2dp_mac, sizeof(g_a2dp_mac));
		pthread_mutex_unlock(&lock);

		if (had_sink && last[0] && device_still_connected(last)) {
			if (a2dp_missing_since == 0) {
				a2dp_missing_since = now_ms();
				fprintf(stderr, "bluetooth: the PCM on %s went away but the link is still up; waiting\n", last);
			}
			if ((uint32_t)(now_ms() - a2dp_missing_since) < A2DP_GRACE_MS) {
				return; // nothing has changed yet as far as anything else is concerned
			}
			fprintf(stderr, "bluetooth: the PCM on %s has been gone for %d ms; back to the jack\n", last,
					A2DP_GRACE_MS);
		}
		a2dp_missing_since = 0;
	}

	pthread_mutex_lock(&lock);
	bool changed = sink != g_a2dp_connected || (sink && strcasecmp(g_a2dp_mac, mac) != 0);
	g_a2dp_connected = sink;
	snprintf(g_a2dp_mac, sizeof(g_a2dp_mac), "%s", sink ? mac : "");
	if (sink) {
		g_state = BT_STATE_CONNECTED;
	}
	if (changed) {
		g_serial++;
	}
	pthread_mutex_unlock(&lock);

	if (!changed) {
		return;
	}
	fprintf(stderr, "bluetooth: audio %s%s\n", sink ? "on " : "back on the jack", sink ? mac : "");
	if (sink) {
		// First, because the patched bluealsa reads its LDAC and UAT quality
		// settings out of that file and the choice below can land on LDAC.
		rewrite_alsa_conf(mac);

		// Then the choice, while nothing is playing yet: making it is a
		// teardown and a rebuild of the transport.
		do_auto_codec(mac);

		// And what came of it. Without this line the player only ever logs its
		// own side -- "PCM open 96000 Hz S32_LE" -- and says nothing about the
		// codec, which is the first thing to know when the sound is wrong.
		char path[96];
		if (btstack_audio_info(mac, path, sizeof(path))) {
			fprintf(stderr, "bluetooth: bluealsa is encoding %s\n", path);
		}
		// The one configuration known to be accepted and not played (issue
		// 265, both cars). Car mode avoids it for a device whose class says
		// car; this is for the one whose class says something else.
		btstack_stream_t stream;
		if (btstack_stream_info(mac, false, &stream) && strcasecmp(stream.codec, "AAC") == 0 && stream.rate > 48000) {
			fprintf(stderr,
					"bluetooth: note: AAC at %u Hz. Phones send AAC at 44.1 or 48 kHz only, and two cars accepted "
					"this rate and stayed silent. If %s plays nothing, set [bluetooth] car_mode = on\n",
					stream.rate, mac);
		}
		// And, for LDAC, which bit rate the encoder is set to run at. SelectCodec
		// carries no quality -- the encoder's setting is whatever the daemon was
		// told at its start and reads out of alsa.conf -- so this line is the one
		// place a "LDAC has background noise" report shows the mode in force
		// (issue 623).
		if (strcasecmp(stream.codec, "LDAC") == 0) {
			const char *quality = bluetooth_ldac_quality();
			fprintf(stderr, "bluetooth: LDAC quality %s: %s\n", quality, ldac_quality_blurb(quality));
		}

		// The headphones' rate, before the output is pointed at them. The
		// routing below is what makes the player reopen the track, and it does
		// so from its own timer, possibly before do_read_codecs() at the end has
		// run: a rate still at 0 then means no conversion, and a track at
		// another rate makes bluealsa try to reconfigure the transport -- which
		// some headphones answer by taking bluetoothd down.
		read_sink_rate(mac);
	} else {
		codec_auto_done[0] = '\0'; // the next connection chooses again
		read_sink_rate(NULL);
	}
	apply_output_routing();
	do_read_codecs();
}

// Whether a device bluez has no name for is worth a row anyway.
//
// Nameless devices are normally not shown, and for most of them that is right:
// a scan in a flat picks up tracking tags and anonymous adverts by the dozen.
// Headphones are the case that rule gets wrong. bluez has no name for them
// until a remote name request comes back, and a pair that answers the inquiry
// and then goes quiet never sends one -- so a device that was found is never
// listed. It is worst immediately after forgetting one, because RemoveDevice
// throws away the cached name together with the pairing.
//
// The class of device comes with the inquiry result itself, before any name,
// and the A2DP sink UUID comes with the advert when it comes at all. Either
// says this is something to listen through rather than a tag on a keyring.
#define COD_MAJOR_PHONE 0x02
#define COD_MAJOR_AUDIO 0x04
#define A2DP_ROLE_WAIT_MS 3000

static unsigned cod_major(const btstack_device_t *dev) {
	return (dev->cod >> 8) & 0x1f;
}

// A phone normally advertises its A2DP Source UUID after SDP completes. Its
// class of device is available earlier, which lets pairing avoid asking it for
// the player's output profile before the receiver page has registered a Sink.
static bool advertises_a2dp_source(const btstack_device_t *dev) {
	return dev->audio_source || cod_major(dev) == COD_MAJOR_PHONE;
}

// Wait briefly for SDP's UUIDs after bonding. Phones identify themselves by
// class immediately; computers can take another moment to expose their A2DP
// Source UUID. A device with an A2DP Sink is still an output device and must
// keep using the headphone path.
static bool device_is_a2dp_source_only(const char *mac) {
	for (int waited = 0; waited <= A2DP_ROLE_WAIT_MS; waited += 200) {
		btstack_device_t devices[BT_MAX_DEVICES];
		int count = btstack_devices(devices, BT_MAX_DEVICES);
		for (int i = 0; i < count; i++) {
			if (strcasecmp(devices[i].address, mac) != 0) {
				continue;
			}
			if (devices[i].audio_sink) {
				return false;
			}
			if (devices[i].audio_source || cod_major(&devices[i]) == COD_MAJOR_PHONE) {
				return true;
			}
			if (cod_major(&devices[i]) == COD_MAJOR_AUDIO) {
				return false;
			}
		}
		if (waited < A2DP_ROLE_WAIT_MS) {
			sleep_ms(200);
		}
	}
	return false;
}

static bool anonymous_is_audio(const btstack_device_t *dev) {
	return dev->audio_sink || cod_major(dev) == COD_MAJOR_AUDIO;
}

// Re-reads everything bluez knows and splits it into the two lists the
// interface shows.
static void refresh_devices(void) {
	btstack_device_t devices[BT_MAX_DEVICES];
	int count = btstack_devices(devices, BT_MAX_DEVICES);

	bt_device_t paired[BT_MAX_DEVICES];
	bt_device_t found[BT_MAX_DEVICES];
	bt_device_t anonymous[BT_MAX_DEVICES];
	int paired_count = 0, found_count = 0, anonymous_count = 0, hidden = 0;
	bool any_connected = false;

	for (int i = 0; i < count; i++) {
		bt_device_t row;
		memset(&row, 0, sizeof(row));
		copy_field(row.mac, sizeof(row.mac), devices[i].address, sizeof(devices[i].address));
		copy_field(row.name, sizeof(row.name), devices[i].name, sizeof(devices[i].name));
		row.paired = devices[i].paired;
		row.connected = devices[i].connected;
		row.trusted = devices[i].trusted;
		row.rssi = devices[i].rssi;

		// bluez hands back the address as the alias when it has nothing better,
		// sometimes with dashes instead of colons, and that is the same as
		// having no name at all.
		if (name_is_just_address(row.name, row.mac)) {
			row.name[0] = '\0';
		}

		if (row.paired) {
			// A pairing initiated from the remote phone goes through our Agent1
			// without calling pair_and_connect(), so Trusted is still false.
			// Marking it trusted lets BlueZ accept subsequent A2DP/AVRCP
			// profile connections from that phone without stalling.
			if (!row.trusted && btstack_trust(row.mac, true)) {
				row.trusted = true;
			}
			// A paired device always gets a row, so one that never gave a name
			// falls back to its address -- unlike in the scan list, where a
			// nameless device is simply not shown.
			if (!row.name[0]) {
				snprintf(row.name, sizeof(row.name), "%s", row.mac);
			}
			any_connected = any_connected || row.connected;
			if (paired_count < BT_MAX_DEVICES) {
				paired[paired_count++] = row;
			}
		} else if (row.name[0]) {
			if (found_count < BT_MAX_DEVICES) {
				found[found_count++] = row;
			}
		} else if (anonymous_is_audio(&devices[i])) {
			// By address, which is at least something the user can match
			// against the sticker under the headphones.
			snprintf(row.name, sizeof(row.name), "%s", row.mac);
			if (anonymous_count < BT_MAX_DEVICES) {
				anonymous[anonymous_count++] = row;
			}
		} else {
			hidden++;
		}
	}

	// After the named ones, never among them: a list that opens with hex reads
	// as a list of junk, and the device being looked for is usually named.
	for (int i = 0; i < anonymous_count && found_count < BT_MAX_DEVICES; i++) {
		found[found_count++] = anonymous[i];
	}

	pthread_mutex_lock(&lock);
	memcpy(g_paired, paired, sizeof(bt_device_t) * (size_t)paired_count);
	g_paired_count = paired_count;
	memcpy(g_found, found, sizeof(bt_device_t) * (size_t)found_count);
	g_found_count = found_count;
	g_seen_count = count;
	g_hidden_count = hidden;
	if (g_enabled && !g_a2dp_connected) {
		g_state = any_connected ? BT_STATE_CONNECTED : BT_STATE_ON;
	}
	g_serial++;
	pthread_mutex_unlock(&lock);

	refresh_audio_state();
}

// Three inquiry opportunities rather than one ten-second pass. A car can take
// several seconds to enter inquiry and resolve names. No UUID/RSSI gate here:
// it must still get a row before its audio services arrive.
#define SCAN_SECONDS 30
#define SCAN_POLL_MS 100
#define SCAN_START_TRIES 3
#define SCAN_START_WAIT_MS 400

static bool scan_active(unsigned generation) {
	pthread_mutex_lock(&lock);
	bool active = g_enabled && g_scanning && generation == g_scan_generation && !user_job_waiting_locked();
	pthread_mutex_unlock(&lock);
	return active;
}

static void scan_finished(unsigned generation) {
	btstack_discovery(false);
	pthread_mutex_lock(&lock);
	if (generation == g_scan_generation) {
		g_scanning = false;
		g_serial++;
	}
	pthread_mutex_unlock(&lock);
	btstack_set_discoverable(effective_discoverable());
	refresh_devices();
}

static void do_scan(unsigned generation) {
	if (!scan_active(generation)) {
		scan_finished(generation);
		return;
	}
	bool started = false;
	for (int attempt = 0; attempt < SCAN_START_TRIES && scan_active(generation); attempt++) {
		if (attempt) {
			sleep_ms(SCAN_START_WAIT_MS);
			if (!scan_active(generation)) {
				break;
			}
		}
		// Inquiry and page scan are independent. Advertise before searching so
		// either side can initiate, including a head unit whose Bluetooth page
		// was opened first. Visibility is restored by scan_finished().
		btstack_set_discoverable(effective_discoverable());
		started = btstack_discovery(true);
		if (started) {
			break;
		}
		fprintf(stderr, "bluetooth: scan start attempt %d refused\n", attempt + 1);
	}
	if (!started) {
		fprintf(stderr, "bluetooth: the search could not be started; bluez did not take the discovery\n");
		scan_finished(generation);
		return;
	}
	for (int elapsed = 0; elapsed < SCAN_SECONDS * 1000 && scan_active(generation); elapsed += SCAN_POLL_MS) {
		sleep_ms(SCAN_POLL_MS);
		if (elapsed % 1000 == 0) {
			refresh_devices();
		}
	}
	scan_finished(generation);
	pthread_mutex_lock(&lock);
	fprintf(stderr, "bluetooth: scan over, bluez holds %d devices, %d paired, %d in the list, %d nameless and dropped\n",
			g_seen_count, g_paired_count, g_found_count, g_hidden_count);
	pthread_mutex_unlock(&lock);
}

static void do_scan_stop(unsigned generation) {
	pthread_mutex_lock(&lock);
	bool current = generation == g_scan_generation;
	if (current) {
		g_scanning = false;
		g_serial++;
	}
	pthread_mutex_unlock(&lock);
	if (!current) {
		return; // a stale Stop button must not hide a newer scan
	}
	btstack_discovery(false);
	btstack_set_discoverable(effective_discoverable());
	refresh_devices();
}

// ---------------------------------------------------------------------------
// coming back to the headphones
// ---------------------------------------------------------------------------

#define BT_LAST_DEVICE_KEY "bt_last_device"

static void remember_last_device(const char *mac) {
	if (!mac || !mac[0]) {
		return;
	}
	const char *known = config_get("wireless", BT_LAST_DEVICE_KEY, "");
	if (strcasecmp(known, mac) == 0) {
		return; // already what it says: no write, no card wear
	}
	config_set("wireless", BT_LAST_DEVICE_KEY, mac);
	config_save();
}

// Forgetting a device has to forget it here too. Without this the address stays
// written down after the pairing is gone, and every power-on spends the five
// seconds of the paired-list wait -- ten rounds of GetManagedObjects -- to
// conclude what the RemoveDevice already knew.
static void forget_last_device(const char *mac) {
	if (!mac || !mac[0]) {
		return;
	}
	if (strcasecmp(config_get("wireless", BT_LAST_DEVICE_KEY, ""), mac) != 0) {
		return;
	}
	config_set("wireless", BT_LAST_DEVICE_KEY, "");
	config_save();
	fprintf(stderr, "bluetooth: %s was the last device; nothing to go back to now\n", mac);
}

// How long the audio profile is given to come up after Connect has returned. On
// a pair of headphones that works, the bluealsa PCM appears well inside a
// second; six is long enough for one that negotiates slowly without leaving the
// user in front of a spinner.
#define A2DP_CONFIRM_MS 6000

// And how long the headphones are given to come back by themselves, at the end
// of the bring-up, before anything is asked of them.
#define SELF_RECONNECT_GRACE_MS 8000

// Whether Bluetooth is still meant to be on: a wait that took seconds may have
// been overtaken by the switch.
static bool bluetooth_still_wanted(void) {
	pthread_mutex_lock(&lock);
	bool wanted = g_enabled;
	pthread_mutex_unlock(&lock);
	return wanted;
}

// Waits for the bluealsa PCM of this device to exist, or for the deadline.
static bool wait_for_a2dp(const char *mac, int timeout_ms) {
	for (int waited = 0;; waited += 100) {
		char sink[BT_MAC_MAX];
		if (btstack_audio_sink(sink, sizeof(sink)) && strcasecmp(sink, mac) == 0) {
			return true;
		}
		if (!bluetooth_still_wanted() || waited >= timeout_ms) {
			return false;
		}
		sleep_ms(100);
	}
}

// The receiving direction uses the BlueALSA source PCM: the remote phone is
// an A2DP source and this player is the sink.
static bool wait_for_receiver_audio(const char *mac, int timeout_ms) {
	for (int waited = 0;; waited += 100) {
		char source[BT_MAC_MAX];
		if (btstack_audio_source(source, sizeof(source)) && strcasecmp(source, mac) == 0) {
			return true;
		}
		if (!bluetooth_still_wanted() || waited >= timeout_ms) {
			return false;
		}
		sleep_ms(100);
	}
}

// The address of the connected sink other than `except`, if there is one. Only
// one pair of headphones can hold the A2DP link, and the stock player
// disconnects the incumbent before connecting the new one.
//
// A device streaming to this one is not a sink: a computer or a phone sending
// to the receiver holds the other direction, and pushing it off would cut the
// music it is sending. Nor is a phone holding a SonixLink link: it is the
// remote control, and the headphones connect beside it.
static bool other_connected_sink(const char *except, char *out, size_t size) {
	char sender[BT_MAC_MAX];
	bool has_sender = btstack_audio_source(sender, sizeof(sender));
	bool found = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count; i++) {
		if (has_sender && strcasecmp(g_paired[i].mac, sender) == 0) {
			continue;
		}
		if (sonixlink_bt_is_peer(g_paired[i].mac)) {
			continue;
		}
		if (g_paired[i].connected && strcasecmp(g_paired[i].mac, except) != 0) {
			copy_field(out, size, g_paired[i].mac, sizeof(g_paired[i].mac));
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return found;
}

// org.bluez.Device1.Connect: all profiles, and its reply is the answer. Sent
// exactly once -- calling Connect again while the first is still coming up
// makes bluez tear the link down.
#define CONNECT_TIMEOUT_MS 25000
#define PAIR_TIMEOUT_MS 40000

// How long a device that refused Connect is watched for an audio stream of its
// own before it is asked again.
#define REFUSED_SETTLE_MS 2000

// Whether the user has asked for something since the job that is running now:
// a search, a pairing, a connection, a disconnection, a device forgotten.
static bool user_job_waiting_locked(void) {
	bool waiting = false;
	for (int i = 0; i < queue_count && !waiting; i++) {
		switch (queue[(queue_head + i) % JOB_QUEUE_LEN].type) {
		case JOB_SCAN:
		case JOB_PAIR:
		case JOB_CONNECT:
		case JOB_DISCONNECT:
		case JOB_FORGET:
		case JOB_RECEIVER_PROFILE:
			waiting = true;
			break;
		default:
			break;
		}
	}
	return waiting;
}

static bool user_job_waiting(void) {
	pthread_mutex_lock(&lock);
	bool waiting = user_job_waiting_locked();
	pthread_mutex_unlock(&lock);
	return waiting;
}

// Whether a second Connect may still go out after a refused one. The same
// things that stop going back to the last headphones stop it: the receiver
// on, or a phone streaming to this device -- a Connect while that link is up
// is what used to knock it off -- the user having moved on to something else,
// or Bluetooth switched off in the meantime.
static bool second_connect_allowed(const char *mac) {
	if (!bluetooth_still_wanted()) {
		return false;
	}
	char other[BT_MAC_MAX];
	if (btstack_audio_source(other, sizeof(other)) || btreceiver_is_active()) {
		fprintf(stderr, "bluetooth: something is streaming to this device; not asking %s again\n", mac);
		return false;
	}
	if (user_job_waiting()) {
		fprintf(stderr, "bluetooth: the user asked for something else; not asking %s again\n", mac);
		return false;
	}
	return true;
}

// Whether a failed Device1.Connect was answered with "the ACL link is already
// up". BlueZ will not open a missing A2DP profile by repeating Connect; use
// ConnectProfile directly instead.
static bool connect_was_already_connected(const char *why) {
	return why && strstr(why, "AlreadyConnected") != NULL;
}

// Whether a failed Connect was answered by the device itself, as opposed to the
// device not being there at all. Only org.bluez.Error.Failed qualifies --
// NotReady, InProgress and the rest are about this side -- and of those, "Host
// is down" is the page timeout of a device that is switched off or out of
// range, where asking again only repeats the five seconds. No answer at all
// (an empty `why`) is a timeout of this side's own and does not qualify either.
static bool connect_was_refused(const char *why) {
	return strstr(why, "org.bluez.Error.Failed") != NULL && strstr(why, "Host is down") == NULL;
}

static bool connect_device_ex(const char *mac, bool source_only, char *why_out, size_t why_size);
static void car_mode_before_connect(const char *mac);

// connect_device() with bluez's own words for a refusal, so the caller can tell
// a device that is switched off from this side not being ready yet.
static bool connect_device_ex(const char *mac, bool source_only, char *why_out, size_t why_size) {
	if (why_out && why_size) {
		why_out[0] = '\0';
	}
	if (source_only) {
		fprintf(stderr, "bluetooth: requesting receiver stream from %s\n", mac);
		bool ok = btstack_connect_a2dp_source(mac, CONNECT_TIMEOUT_MS);
		if (ok && !wait_for_receiver_audio(mac, A2DP_CONFIRM_MS)) {
			fprintf(stderr, "bluetooth: receiver profile on %s accepted; PCM not visible yet\n", mac);
		}
		refresh_devices();
		return ok;
	}

	// Never send Device1.Connect on top of a link or an A2DP profile that is
	// already up. Connect can tear the working profile down on some speakers.
	char sink[BT_MAC_MAX];
	if (btstack_audio_sink(sink, sizeof(sink)) && strcasecmp(sink, mac) == 0) {
		fprintf(stderr, "bluetooth: %s is already connected with audio; leaving it alone\n", mac);
		remember_last_device(mac);
		return true;
	}

	char incumbent[BT_MAC_MAX];
	if (other_connected_sink(mac, incumbent, sizeof(incumbent))) {
		fprintf(stderr, "bluetooth: disconnecting %s first (one sink at a time)\n", incumbent);
		btstack_disconnect(incumbent);
		sleep_ms(400);
	}

	// A car is given the plain configuration it plays, and anything else the
	// full list back; see "car mode".
	car_mode_before_connect(mac);

	// A Bluetooth device can keep its ACL connection after its A2DP profile
	// disappears. In that state there is nothing to "connect" at Device1: the
	// missing profile must be requested explicitly.
	bool link_up = false;
	if (!btstack_device_connected(mac, &link_up)) {
		// Do not trust the refreshed row cache here: it can outlive the ACL
		// link. A normal Connect is safe, and BlueZ's AlreadyConnected reply
		// below handles the other side of a race.
		link_up = false;
	}
	char why[160] = "";
	bool ok = true;
	if (link_up) {
		fprintf(stderr, "bluetooth: %s has an ACL link but no audio; asking for A2DP directly\n", mac);
	} else {
		ok = btstack_connect(mac, CONNECT_TIMEOUT_MS, why, sizeof(why));
		if (!ok && connect_was_already_connected(why)) {
			// The device cache can lag behind bluez. Treat its authoritative
			// AlreadyConnected reply as an existing link, not a failed attempt.
			fprintf(stderr, "bluetooth: %s already has an ACL link; requesting its A2DP profile\n", mac);
			ok = true;
			link_up = true;
		}
	}

	if (!ok && connect_was_refused(why)) {
		// Not a speaker that is off or out of range -- that is a page
		// timeout, "Host is down", five seconds of nothing. This one answered
		// and the link came up for a moment before bluez gave up on it.
		//
		// Some speakers open their own A2DP stream the instant the link is
		// there, at the same time as bluez opens one towards them; the two
		// collide, bluez's side loses and answers Connect with a failure,
		// and the speaker's own stream either carries on or is dropped with
		// the link a second later. The first is looked for, the second gets
		// one more Connect, made from scratch once the first has let go.
		fprintf(stderr, "bluetooth: %s refused the link (%s)\n", mac, why);
		if (wait_for_a2dp(mac, REFUSED_SETTLE_MS)) {
			fprintf(stderr, "bluetooth: %s brought its audio up by itself after all\n", mac);
			ok = true;
		} else if (second_connect_allowed(mac)) {
			fprintf(stderr, "bluetooth: asking %s once more\n", mac);
			ok = btstack_connect(mac, CONNECT_TIMEOUT_MS, why, sizeof(why));
		}
	}
	fprintf(stderr, "bluetooth: connect %s -> %s\n", mac, ok ? "ok" : "FAILED");
	if (!ok && why_out && why_size) {
		snprintf(why_out, why_size, "%s", why);
	}
	if (ok) {
		remember_last_device(mac);
		// The ACL reply is not the audio profile: bluealsa's PCM is the sign
		// that there is actually somewhere to write. A missing profile is
		// requested directly below, even when the ACL was already up.
		if (link_up) {
			btstack_connect_a2dp(mac, CONNECT_TIMEOUT_MS);
		}
		bool audio = wait_for_a2dp(mac, A2DP_CONFIRM_MS);
		if (!audio) {
			fprintf(stderr, "bluetooth: asking %s for its A2DP stream by itself\n", mac);
			if (btstack_connect_a2dp(mac, CONNECT_TIMEOUT_MS)) {
				audio = wait_for_a2dp(mac, A2DP_CONFIRM_MS);
			}
		}
		fprintf(stderr, "bluetooth: audio profile on %s %s\n", mac, audio ? "came up" : "did NOT come up");
	}
	refresh_devices();
	return ok;
}

static bool connect_device(const char *mac, bool source_only) {
	return connect_device_ex(mac, source_only, NULL, 0);
}

// How long a bond reported as failed is looked for in bluez all the same.
#define PAIR_LATE_MS 2000

static bool device_is_paired(const char *mac) {
	btstack_device_t devices[BT_MAX_DEVICES];
	int count = btstack_devices(devices, BT_MAX_DEVICES);
	for (int i = 0; i < count; i++) {
		if (devices[i].paired && strcasecmp(devices[i].address, mac) == 0) {
			return true;
		}
	}
	return false;
}

static bool pair_and_connect(const char *mac, bool *deferred_to_receiver) {
	if (deferred_to_receiver) {
		*deferred_to_receiver = false;
	}
	// bluez must currently know this address. It ages a merely-seen device out
	// after thirty seconds, and between the sweep finishing, the list being
	// drawn and the user tapping, half a minute goes by very easily -- which is
	// what makes Pair answer "Device not found". A short discovery puts it back
	// in bluez's hands, and stops as soon as the device is there.
	for (int waited = 0; waited < 8000; waited += 500) {
		btstack_device_t devices[BT_MAX_DEVICES];
		int count = btstack_devices(devices, BT_MAX_DEVICES);
		bool known = false;
		for (int i = 0; i < count && !known; i++) {
			known = strcasecmp(devices[i].address, mac) == 0;
		}
		if (known) {
			break;
		}
		if (waited == 0) {
			btstack_discovery(true);
		}
		sleep_ms(500);
	}
	btstack_discovery(false);

	fprintf(stderr, "bluetooth: pairing %s\n", mac);
	char why[160] = "";
	if (!btstack_pair_why(mac, PAIR_TIMEOUT_MS, why, sizeof(why))) {
		// No answer at all means the call deadline ran out while bluez was
		// still bonding: it allows its own attempt two minutes, and until that
		// ends every adapter property write and every Connect queues behind the
		// mgmt command and comes back "no reply" or NotReady -- which is what
		// left the list page's Discoverable false unanswered, the radio visible
		// on a page that had closed, and a tap on a device in the list failing
		// for no reason the row could report. Told to stop, so the next thing
		// the user asks for is answered.
		//
		// An error name means bluez had already finished: nothing to cancel,
		// and "InProgress" is a reason to leave the attempt alone.
		if (!why[0]) {
			fprintf(stderr, "bluetooth: abandoning the bonding attempt bluez is still running for %s\n", mac);
			btstack_cancel_pairing(mac);
		}
		// Some earbuds complete the bond and close the link before bluez has
		// the answer to Pair, which then reports a failure or a timeout while
		// the bond is saved -- and after the next Bluetooth restart the device
		// shows up as paired after all. bluez's own Paired property is asked
		// for a moment before calling it a failure.
		bool paired = false;
		for (int waited = 0; waited <= PAIR_LATE_MS && !paired; waited += 100) {
			paired = device_is_paired(mac);
			if (!paired && waited < PAIR_LATE_MS) {
				sleep_ms(100);
			}
		}
		if (!paired) {
			fprintf(stderr, "bluetooth: %s would not pair\n", mac);
			return false;
		}
		fprintf(stderr, "bluetooth: %s kept the bond although Pair failed; going on\n", mac);
	}

	// Trusted only for a device the user chose explicitly, which is exactly what
	// has just happened. Without it bluez asks the agent again on every later
	// connection, and a pair of headphones that reconnects on its own has nobody
	// to ask.
	btstack_trust(mac, true);

	bool source_only = device_is_a2dp_source_only(mac);
	if (source_only && !receiver_profile_wanted()) {
		// A phone is the A2DP sender, not a headphone. Pairing it while the
		// receiver page is closed must not run Device1.Connect against the
		// source-only BlueALSA instance: that asks for a local Sink that is not
		// registered yet, and can make BlueZ drop the ACL link. The receiver
		// page will invite this bonded source after it has restarted BlueALSA
		// with the Sink endpoint enabled.
		fprintf(stderr,
				"bluetooth: %s paired as an A2DP source; deferring audio connection until receiver mode\n",
				mac);
		snprintf(g_preferred_source, sizeof(g_preferred_source), "%s", mac);
		if (deferred_to_receiver) {
			*deferred_to_receiver = true;
		}
		return true;
	}

	fprintf(stderr, "bluetooth: %s paired, connecting\n", mac);
	return connect_device(mac, source_only);
}

// Whether going back to the last device should be given up, and why.
//
// The reconnect runs on the worker, inline in the power-on job, and can hold
// that thread for the best part of a minute: eight seconds of grace plus three
// connect attempts against a device that may be in a drawer. Nothing the user
// asks for in the meantime runs until it returns, so a queued job from the user
// ends it.
//
// A sink that belongs to somebody else ends it too: connect_device() disconnects
// whatever is connected first ("one sink at a time"), which would push off
// headphones the user has only just connected.
//
// So does anything else the user has connected in the meantime, a computer or
// a phone most of all: one that connects here to send music is using the
// device as a receiver, and a reconnect running under it would end that link
// or fight the receiver for the radio. The paired list is refreshed after
// every attempt, which is when a device that connected meanwhile shows up in
// it; the sending stream is read from the signal cache and is current.
static bool reconnect_should_stop(const char *mac) {
	char other[BT_MAC_MAX];
	if (btstack_audio_sink(other, sizeof(other)) && strcasecmp(other, mac) != 0) {
		fprintf(stderr, "bluetooth: %s is playing now; not going back to %s\n", other, mac);
		return true;
	}
	if (btstack_audio_source(other, sizeof(other))) {
		fprintf(stderr, "bluetooth: %s is streaming to this device; not going back to %s\n", other, mac);
		return true;
	}
	if (btreceiver_is_active()) {
		fprintf(stderr, "bluetooth: the receiver is on; not going back to %s\n", mac);
		return true;
	}

	pthread_mutex_lock(&lock);
	bool off = !g_enabled;
	bool someone_else = false;
	for (int i = 0; i < g_paired_count && !someone_else; i++) {
		// A phone driving the player through SonixLink is not in the way of
		// the headphones coming back.
		if (g_paired[i].connected && strcasecmp(g_paired[i].mac, mac) != 0 && !sonixlink_bt_is_peer(g_paired[i].mac)) {
			copy_field(other, sizeof(other), g_paired[i].mac, sizeof(g_paired[i].mac));
			someone_else = true;
		}
	}
	pthread_mutex_unlock(&lock);
	bool user_waiting = user_job_waiting();

	if (off) {
		return true;
	}
	if (someone_else) {
		fprintf(stderr, "bluetooth: %s is connected now; not going back to %s\n", other, mac);
		return true;
	}
	if (user_waiting) {
		fprintf(stderr, "bluetooth: the user asked for something else; dropping the reconnect to %s\n", mac);
	}
	return user_waiting;
}

// Whether the adapter is powered, and if it is not, power it back on and wait
// for bluez to say so. The 15:14 log has the controller reset and closed about
// eight seconds after the stack came up (New Settings 0x0ad4: Powered clear),
// with nothing on this side asking for it; the three reconnect attempts that
// followed were all refused "NotReady" -- this side, not the headphones -- and
// nothing ever turned the adapter back on. Only the reconnect path looks at
// Powered, so it is the one that has to put it right.
static bool ensure_adapter_powered(void) {
	bool on = false;
	if (!btstack_get_powered(&on)) {
		return false; // bluez is not answering; the connect that follows says why
	}
	if (on) {
		return true;
	}
	fprintf(stderr, "bluetooth: the adapter is not powered; powering it back on\n");
	btstack_set_powered(true);
	for (int waited = 0; waited < 5000; waited += 250) {
		sleep_ms(250);
		if (btstack_get_powered(&on) && on) {
			fprintf(stderr, "bluetooth: the adapter is powered again after %d ms\n", waited + 250);
			return true;
		}
	}
	fprintf(stderr, "bluetooth: the adapter did not power on\n");
	return false;
}

// First, a moment to come back by themselves -- which is what headphones do
// the instant the adapter is powered. Waiting costs nothing when they do not
// come back, and when they do it is the difference between a working link
// and a link torn down by a command from this side.
//
// Returns false when the reconnect is off: they came back, or something else
// has the radio by now.
static bool reconnect_grace(const char *mac, int grace_ms) {
	char sink[BT_MAC_MAX];
	for (int waited = 0; waited < grace_ms; waited += 250) {
		if (btstack_audio_sink(sink, sizeof(sink)) && strcasecmp(sink, mac) == 0) {
			fprintf(stderr, "bluetooth: %s came back on its own after %d ms\n", mac, waited);
			return false;
		}
		// The list reconnect_should_stop() reads is a cache, and nothing else
		// refreshes it while this function has the worker. Issue 265, Nov 9
		// 08:25: a car made its link during these eight seconds, the stale
		// list still said nobody was connected, and the page for the earbuds
		// went out over the car's first seconds -- the car closed its channels
		// and the link was gone five seconds later. Once a second is a
		// GetManagedObjects each; the grace is the moment it matters.
		if (waited % 1000 == 750) {
			refresh_devices();
		}
		if (reconnect_should_stop(mac)) {
			return false;
		}
		sleep_ms(250);
	}
	return true;
}

static void reconnect_last(void) {
	char mac[BT_MAC_MAX];
	snprintf(mac, sizeof(mac), "%s", config_get("wireless", BT_LAST_DEVICE_KEY, ""));
	if (!mac[0]) {
		// Said, not passed over in silence: "it does not reconnect by itself"
		// and "there is nothing written down to reconnect to" look identical
		// from the outside and are fixed in completely different places.
		fprintf(stderr, "bluetooth: no last device on file; nothing to go back to\n");
		return;
	}

	char sink[BT_MAC_MAX];
	if (btstack_audio_sink(sink, sizeof(sink))) {
		fprintf(stderr, "bluetooth: %s came back on its own\n", sink);
		return;
	}

	// Only if it is still a paired device: an address that has been forgotten
	// would be a discovery for nothing. Asked more than once, because at boot
	// bluez publishes its list a moment after it claims the bus, and a single
	// look would read as "forgotten" and skip the reconnection.
	bool paired = false;
	for (int attempt = 0; attempt < 10 && !paired; attempt++) {
		pthread_mutex_lock(&lock);
		for (int i = 0; i < g_paired_count && !paired; i++) {
			paired = strcasecmp(g_paired[i].mac, mac) == 0;
		}
		pthread_mutex_unlock(&lock);
		if (paired || attempt == 9) {
			break;
		}
		if (reconnect_should_stop(mac)) {
			return;
		}
		sleep_ms(500);
		refresh_devices();
	}
	if (!paired) {
		fprintf(stderr, "bluetooth: %s is not in the paired list; not going back to it\n", mac);
		return;
	}

	// The adapter has to be on before anything below can happen, the grace
	// included: headphones cannot come back to a radio that is off.
	if (!ensure_adapter_powered()) {
		fprintf(stderr, "bluetooth: not going back to %s with the adapter off\n", mac);
		return;
	}

	// Then a moment to come back by themselves, see reconnect_grace().
	if (!reconnect_grace(mac, SELF_RECONNECT_GRACE_MS)) {
		return;
	}

	// Up to three goes. The first can land while bluealsa has a process but has
	// not registered its endpoint with bluez yet, and then the link comes up with
	// no audio profile on it.
	//
	// What bluez answered decides what the wait is worth. "Host is down" is the
	// page timeout of the device itself -- switched off, in a drawer, out of
	// range -- and two more of those are ten more seconds of the worker that
	// cannot succeed. "NotReady" is this side, and needs longer than the 1.5 s
	// the attempts were spaced by: the log has all three refused inside two
	// seconds of the stack coming up, 0.14 s apart from it.
	for (int attempt = 1; attempt <= 3; attempt++) {
		// Checked again here and not only between the attempts: the previous
		// connect_device() took seconds, and this is the last moment before a
		// command goes out that could tear down somebody else's link. With a
		// list read now, not the one from before the wait.
		refresh_devices();
		if (reconnect_should_stop(mac)) {
			return;
		}
		// Looked at again before every attempt: a reset during the grace or the
		// previous attempt leaves the adapter off, and a connect to an adapter
		// that is off is refused "NotReady" every time.
		if (!ensure_adapter_powered()) {
			return;
		}
		fprintf(stderr, "bluetooth: going back to %s (attempt %d)\n", mac, attempt);
		char why[160] = "";
		connect_device_ex(mac, false, why, sizeof(why));

		if (btstack_audio_sink(sink, sizeof(sink)) && strcasecmp(sink, mac) == 0) {
			fprintf(stderr, "bluetooth: %s is back with audio\n", mac);
			return;
		}
		if (reconnect_should_stop(mac)) {
			return;
		}
		if (strstr(why, "Host is down")) {
			fprintf(stderr, "bluetooth: %s is not there (%s); not asking again\n", mac, why);
			return;
		}
		sleep_ms(strstr(why, "NotReady") ? 4000 : 1500);
	}
	fprintf(stderr, "bluetooth: %s did not come back with an audio profile after three tries\n", mac);
}

// ---------------------------------------------------------------------------
// power
// ---------------------------------------------------------------------------

static void on_bus_change(void);

// The whole sequence, in order, with a wait on each step rather than a sleep.
static bool bring_stack_up(void) {
	uint32_t began = now_ms();

	if (!wait_out_stock_bringup(&startup_checks, WAIT_STOCK_BRINGUP_MS)) {
		return false;
	}
	ensure_dbus();

	// Before bluetoothd, not after: it opens the node when a pair of headphones
	// connects, and a node that appears later is a node the connection missed.
	ensure_uinput();

	if (!ensure_transport()) {
		return false;
	}

	// The bus connection has to exist before bluetoothd is waited for: the wait
	// is a question asked on it.
	if (!btstack_open()) {
		fprintf(stderr, "bluetooth: cannot open the system bus\n");
		return false;
	}
	btstack_set_change_cb(on_bus_change);

	if (!ensure_bluetoothd()) {
		return false;
	}
	btstack_register_agent();

	if (ensure_bluealsa()) {
		// The PCM objects that already existed were never announced to a
		// connection that had not opened yet.
		btstack_refresh_audio();
	} else {
		// Not a failed bring-up. The radio, bluez and the device list are all
		// up, so the settings page works and headphones can still be paired --
		// what cannot work is sound, because bluealsa is what carries it, and
		// bluez refuses Device1.Connect on a sink with no audio endpoint
		// registered. Said once and plainly, because from the outside it looks
		// like "it connects for three seconds and drops" and the cause is a
		// daemon that never started.
		fprintf(stderr, "bluetooth: NO AUDIO -- bluealsa is not on the bus, so no A2DP endpoint is "
						"registered and every headset connection will be refused\n");
	}

	btstack_set_powered(true);
	// Pairable always; visible only while the Bluetooth list page is open, which
	// the page asks for itself. A player permanently visible to every phone in
	// the room is not what anyone asked for.
	//
	// The timeout goes to 0 first. bluez counts 180 seconds from the moment
	// Discoverable turns true and then turns it off again on its own, which from
	// the other side looks like the player vanishing halfway through a search.
	btstack_set_pairable(true);
	btstack_set_discoverable_timeout(0);
	if (receiver_profile_wanted()) {
		// Let bluetoothd finish registering bluealsa's Sink endpoints and
		// AudioSink (0x110b) SDP record before advertising to phones.
		sleep_ms(500);
	}
	btstack_set_discoverable(effective_discoverable());

	read_local_name();
	pthread_mutex_lock(&lock);
	char alias[BT_NAME_MAX];
	snprintf(alias, sizeof(alias), "%s", g_local_name);
	pthread_mutex_unlock(&lock);
	btstack_set_alias(alias);

	fprintf(stderr, "bluetooth: stack up in %u ms\n", now_ms() - began);
	return true;
}

// And down, in the order the stack is actually layered: the audio first, then
// the adapter, then the daemon under it, then the transport. The firmware's
// bt_suspend does the exact opposite -- hci0 down, kill bluetoothd, kill
// patchram, rfkill off, and only then kill bluealsa -- so bluealsa is asked to
// let go of a transport that has already gone.
static void bring_stack_down(bool deliberate) {
	btstack_discovery(false);

	// Whatever is connected is disconnected properly rather than having the
	// radio pulled out from under it: a link torn down by the transport going
	// away is one the headphones spend the next minute trying to rebuild.
	char sink[BT_MAC_MAX];
	if (btstack_audio_sink(sink, sizeof(sink))) {
		btstack_disconnect(sink);
		for (int waited = 0; waited < 1500 && btstack_audio_sink(NULL, 0); waited += 100) {
			sleep_ms(100);
		}
	}

	// Nothing may be holding a PCM on bluealsa when bluealsa goes away. This
	// closes the one the gapless path keeps open and waits for the playback
	// thread to let go of a live one; the routing is put back to the jack first,
	// so whatever it opens next is the jack.
	char was_playing_on[160];
	audio_get_output_device(was_playing_on, sizeof(was_playing_on));
	bool was_on_bluealsa = strncmp(was_playing_on, "bluealsa", 8) == 0;

	pthread_mutex_lock(&lock);
	g_state = BT_STATE_OFF;
	g_paired_count = 0;
	g_found_count = 0;
	g_codec_count = 0;
	g_codec_selected[0] = '\0';
	g_a2dp_connected = false;
	g_a2dp_mac[0] = '\0';
	g_serial++;
	pthread_mutex_unlock(&lock);

	apply_output_routing();

	if (was_on_bluealsa && !audio_suspend_quiesce(1500)) {
		fprintf(stderr, "bluetooth: the device was still busy; stopping bluealsa under it\n");
	}

	long freed = process_rss_kb("bluealsa") + process_rss_kb("bluetoothd") + process_rss_kb("bt-agent");

	stop_process("bluealsa");
	g_car_mac[0] = '\0'; // the next daemon is started for whatever is there then
	stream_stuck_reset();
	g_car_gone_since = 0;

	// The adapter is powered down while bluetoothd is still there to do it --
	// which is what tells the controller to stop advertising and to close its
	// links cleanly.
	btstack_set_powered(false);

	// The agent registration and every match go with the connection. Dropped
	// before bluetoothd is stopped, so dbus-daemon is not left activating it
	// again to answer a call from this side that was still in flight, which
	// leaves bluetoothd alive after Bluetooth has been switched off.
	btstack_close();

	stop_process("bluetoothd");
	stop_process("bt-agent");

	if (freed > 0) {
		fprintf(stderr, "bluetooth: daemons stopped, about %ld KB back\n", freed);
	}

	// The transport only for a deliberate switch-off. A park has to come back
	// in a hurry and re-uploading the chip's firmware would put a second and a
	// half in front of every wake with headphones connected.
	if (deliberate) {
		hci_down();
		if (stop_process("brcm_patchram_plus")) {
			switch_radio(false);
			fprintf(stderr, "bluetooth: radio off and the UART released\n");
		} else {
			fprintf(stderr, "bluetooth: brcm_patchram_plus is still running\n");
		}
	}
}

// Worker only: this must not race a JOB_POWER bringing the same stack up.
static void power_down_boot_stack(void) {
	if (!process_running("bluetoothd") && !process_running("bluealsa") &&
		!process_running("brcm_patchram_plus")) {
		return; // nothing was started: nothing to put down
	}
	long freed = process_rss_kb("bluealsa") + process_rss_kb("bluetoothd") + process_rss_kb("bt-agent");

	// The same order as bring_stack_down(), minus everything that needs the bus:
	// with the switch off there is no connection open and nothing connected.
	stop_process("bluealsa");
	stop_process("bluetoothd");
	stop_process("bt-agent");
	hci_down();
	if (stop_process("brcm_patchram_plus")) {
		switch_radio(false);
	}
	fprintf(stderr, "bluetooth: the boot-time stack is down, about %ld KB back\n", freed);
}

void bluetooth_power_down_stack(void) {
	if (!worker_running) {
		return;
	}
	job_t job = {.type = JOB_BOOT_CLEANUP};
	post_job(&job);
}

static void invite_sources(void);

static void do_power(bool on, bool deliberate) {
	if (on) {
		// The bring-up runs every time, not only when a daemon is missing: after
		// a suspend to RAM all three processes still exist while the radio under
		// them has been through a power cycle and answers nothing. Every step
		// guards itself, so there is almost nothing to do when there is nothing
		// to do.
		if (!bring_stack_up()) {
			pthread_mutex_lock(&lock);
			g_state = BT_STATE_OFF;
			pthread_mutex_unlock(&lock);
			return;
		}

		pthread_mutex_lock(&lock);
		g_state = BT_STATE_ON;
		pthread_mutex_unlock(&lock);

		refresh_devices();

		// The radio is up and the list on screen is real, so the page stops
		// saying "turning on" here rather than at the end.
		//
		// What follows is going back to the last device, which is a different
		// thing with its own feedback on the row it concerns: a grace period
		// for headphones that reconnect by themselves, then up to three
		// attempts. Ten seconds on a bad day, and a device list sitting under a
		// "turning on" line for all of it reads as a radio that never finished
		// starting.
		pthread_mutex_lock(&lock);
		g_busy = false;
		pthread_mutex_unlock(&lock);

		if (receiver_profile_wanted()) {
			invite_sources();
		} else {
			reconnect_last();
		}
		return;
	}

	bring_stack_down(deliberate);
}

// ---------------------------------------------------------------------------
// A2DP codecs
// ---------------------------------------------------------------------------

static bool connected_mac(char *out, size_t size) {
	if (btstack_audio_sink(out, size)) {
		return true;
	}
	bool found = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count; i++) {
		if (g_paired[i].connected && !sonixlink_bt_is_peer(g_paired[i].mac)) {
			copy_field(out, size, g_paired[i].mac, sizeof(g_paired[i].mac));
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	return found;
}

// ---------------------------------------------------------------------------
// choosing the codec
//
// A2DP does not negotiate by trying and falling back: the two ends exchange
// what they can do and ONE of them picks a single configuration out of the
// overlap. Which one picks depends on the direction. Driving a pair of
// headphones the player is the source and the choice is its own; as a receiver
// the phone is the source and the choice is the phone's -- all this device can
// do there is publish everything it can decode and let the phone take its pick.
//
// So this is the source half. bluealsa picks a configuration when the link comes
// up and that choice stands until something asks for another one, which can
// leave a pair of headphones that speaks LDAC on SBC. GetCodecs already answers
// with the overlap, so "start at the best and go down" is one ordering of that
// list plus a SelectCodec for each step until one is accepted.
//
// Once per connection and never again, because SelectCodec tears the transport
// down and builds it again -- which is the right thing to do before the music
// starts and the wrong thing to do while it is playing.
// ---------------------------------------------------------------------------

// Only what is listed here is ever chosen automatically. An unknown name is not
// guessed at: "better than SBC" is not something to assume about a codec this
// code has never heard of, and some of them (FastStream, the low latency ones)
// are deliberately worse.
static const struct {
	const char *name;
	int rank;
} CODEC_RANKS[] = {
	{"ldac", 50}, {"aptxhd", 40}, {"aptx", 30}, {"aac", 20}, {"sbc", 10},
};

// bluealsa spells it "aptX-HD"; a config file might say "aptx_hd". Compared on
// letters and digits only, in lower case.
static void codec_normalise(const char *in, char *out, size_t size) {
	size_t used = 0;
	for (const char *p = in; *p && used + 1 < size; p++) {
		if (isalnum((unsigned char)*p)) {
			out[used++] = (char)tolower((unsigned char)*p);
		}
	}
	out[used] = '\0';
}

static int codec_rank(const char *name) {
	char key[BT_CODEC_MAX];
	codec_normalise(name, key, sizeof(key));
	for (size_t i = 0; i < sizeof(CODEC_RANKS) / sizeof(CODEC_RANKS[0]); i++) {
		if (strcmp(key, CODEC_RANKS[i].name) == 0) {
			return CODEC_RANKS[i].rank;
		}
	}
	return 0; // unknown: left alone
}

// The best the two ends have in common, once per connection, with no setting in
// front of it: choosing the codec is the player's job and not a question to ask.
// A choice made by hand on the codec page changes the link that is up and is not
// written down, so the next connection starts from the top again.
static void do_auto_codec(const char *mac) {
	if (!mac || !mac[0]) {
		return;
	}
	if (strcasecmp(codec_auto_done, mac) == 0) {
		return;
	}
	snprintf(codec_auto_done, sizeof(codec_auto_done), "%s", mac);

	// Never in car mode. Asking for another codec is a Close and a new Set
	// Configuration on a stream that exists, and that is what the Tesla of
	// issue 265 answered twice by refusing the new media channel ("security
	// block") and dropping the link. What was configured stands.
	if (car_stage() != CAR_STAGE_NONE) {
		return;
	}

	char codecs[BT_MAX_CODECS][BT_CODEC_MAX];
	char selected[BT_CODEC_MAX] = "";
	int count = btstack_codecs(mac, codecs, BT_MAX_CODECS, selected, sizeof(selected));
	if (count <= 0) {
		return;
	}

	// The floor is what is already in force -- there is no sense asking for
	// something no better than that -- and the ceiling drops to whatever was
	// just refused, so each step of the descent looks strictly below the last.
	int floor_rank = codec_rank(selected);
	int ceiling = 1000;

	for (;;) {
		int best = -1;
		for (int i = 0; i < count; i++) {
			int rank = codec_rank(codecs[i]);
			if (rank <= floor_rank || rank >= ceiling) {
				continue;
			}
			if (best < 0 || rank > codec_rank(codecs[best])) {
				best = i;
			}
		}
		if (best < 0) {
			return; // nothing better left on offer: what bluealsa chose stands
		}

		fprintf(stderr, "bluetooth: %s offers %s; asking for it instead of %s\n", mac, codecs[best],
				selected[0] ? selected : "what it chose");
		if (btstack_select_codec(mac, codecs[best])) {
			do_read_codecs();
			return;
		}

		// Refused: one step down and ask again. This is the only place A2DP
		// really does descend, and it is an error path rather than the normal
		// course of a negotiation.
		fprintf(stderr, "bluetooth: %s refused %s; trying the next one down\n", mac, codecs[best]);
		ceiling = codec_rank(codecs[best]);
	}
}

static void do_read_codecs(void) {
	char mac[BT_MAC_MAX];
	if (!connected_mac(mac, sizeof(mac))) {
		pthread_mutex_lock(&lock);
		g_codec_count = 0;
		g_codec_selected[0] = '\0';
		g_sink_rate = 0;
		g_serial++;
		pthread_mutex_unlock(&lock);
		return;
	}

	char codecs[BT_MAX_CODECS][BT_CODEC_MAX];
	char selected[BT_CODEC_MAX] = "";
	int count = btstack_codecs(mac, codecs, BT_MAX_CODECS, selected, sizeof(selected));
	// A codec chosen again can come with another rate.
	read_sink_rate(mac);

	pthread_mutex_lock(&lock);
	memcpy(g_codecs, codecs, sizeof(char) * (size_t)count * BT_CODEC_MAX);
	g_codec_count = count;
	snprintf(g_codec_selected, sizeof(g_codec_selected), "%s", selected);
	g_serial++;
	pthread_mutex_unlock(&lock);
}

static void do_set_codec(const char *codec) {
	char mac[BT_MAC_MAX];
	if (!codec || !codec[0] || !connected_mac(mac, sizeof(mac))) {
		set_op(BT_OP_FAILED, NULL);
		return;
	}

	bool done = btstack_select_codec(mac, codec);
	// Renegotiating tears the stream down and builds it again; the PCM comes
	// back a moment later and the codec with it.
	sleep_ms(600);
	do_read_codecs();
	set_op(done ? BT_OP_OK : BT_OP_FAILED, codec);
}

// ---------------------------------------------------------------------------
// the receiving side
// ---------------------------------------------------------------------------

bool bluetooth_receiver_device(char *mac_out, int mac_size, char *name_out, int name_size) {
	if (mac_out && mac_size) {
		mac_out[0] = '\0';
	}
	if (name_out && name_size) {
		name_out[0] = '\0';
	}

	char mac[BT_MAC_MAX];
	if (!btstack_audio_source(mac, sizeof(mac))) {
		return false;
	}
	if (mac_out && mac_size) {
		snprintf(mac_out, (size_t)mac_size, "%s", mac);
	}

	// The name is whatever the paired list already knows; the address is the
	// only thing that is always there, so it stands in when it does not.
	if (name_out && name_size) {
		pthread_mutex_lock(&lock);
		for (int i = 0; i < g_paired_count; i++) {
			if (strcasecmp(g_paired[i].mac, mac) == 0 && g_paired[i].name[0]) {
				snprintf(name_out, (size_t)name_size, "%s", g_paired[i].name);
				break;
			}
		}
		pthread_mutex_unlock(&lock);
		if (!name_out[0]) {
			snprintf(name_out, (size_t)name_size, "%s", mac);
		}
		char alias[BT_NAME_MAX];
		if (device_alias_copy(mac, alias, sizeof(alias))) {
			snprintf(name_out, (size_t)name_size, "%s", alias);
		}
	}
	return true;
}

// Renegotiating on the sink side tears the incoming stream down and builds it
// again, exactly as it does for headphones, so the page is told to read the new
// state once bluealsa has settled.
static void do_read_receiver(void);

// The receive PCM generation the volume mode was last dealt with for, and how
// many times in a row the PCM did not answer about it. Worker thread only.
#define RX_VOLUME_TRIES 5
static unsigned g_rx_volume_generation;
static unsigned g_rx_volume_misses;

// Applies the configured receive-volume mode to the phone's receive PCM.
//
// What a phone's volume keys do here is bluealsa's to decide, and 4.1.1 decides
// by one flag on the receive PCM. The player starts the daemon with
// --a2dp-volume, which makes every transport begin with SoftVolume off ("native
// volume"); in that mode the decoder passes the samples through untouched and
// only silences them when the level is exactly zero (io_pcm_scale() in
// bluealsa's io.c), so every position of the phone's slider but the bottom one
// plays at full scale: an on/off switch. With SoftVolume on, the decoder scales
// by the level the phone sent -- the gradual control the phone's slider is
// meant to be.
//
// rx_soft_volume (default on) keeps the current behaviour: force SoftVolume on
// so the phone's AVRCP absolute volume is applied by bluealsa. When off, force
// SoftVolume off so the phone slider is only an on/off-at-zero and the V1's own
// volume/DAC is the final level control, matching stock TempoTec firmware.
//
// Written whenever it differs from the configured mode, for every new receive
// PCM, and said in the log either way: the logs this was worked from could not
// say which mode the link had been in, and the next one will.
//
// True when the PCM answered, so the caller does not ask again for this one;
// false when it was not there yet (a transport is rebuilt a moment after the
// codec call returns) and the next round tries again.
static bool rx_apply_soft_volume(const char *mac, const char *why) {
	pthread_mutex_lock(&lock);
	bool desired = g_rx_soft_volume;
	pthread_mutex_unlock(&lock);

	bool soft = false;
	if (!btstack_pcm_softvolume_get(mac, true, &soft)) {
		return false;
	}

	// The level and its mute bits, for the log. One byte a channel: the top bit
	// is the mute switch, the other seven the level out of 127.
	int word = 0;
	char level[48] = "level unknown";
	if (btstack_pcm_volume_get(mac, true, &word)) {
		snprintf(level, sizeof(level), "level %d/127 left, %d/127 right%s", (word >> 8) & 0x7f, word & 0x7f,
				 ((word >> 8) & 0x80) || (word & 0x80) ? ", muted" : "");
	}

	if (soft == desired) {
		if (desired) {
			fprintf(stderr, "bluetooth: RX stream on %s (%s): the phone's volume is applied here, %s\n", mac, why, level);
		} else {
			fprintf(stderr,
					"bluetooth: RX stream on %s (%s): the phone's volume is not applied here (V1 volume only), %s\n",
					mac, why, level);
		}
		return true;
	}
	if (!btstack_pcm_softvolume_set(mac, true, desired)) {
		fprintf(stderr,
				"bluetooth: RX stream on %s (%s): could not set receive SoftVolume %s\n",
				mac, why, desired ? "on" : "off");
		return false;
	}
	if (desired) {
		fprintf(stderr,
				"bluetooth: RX stream on %s (%s): the phone's volume would only have muted at zero; it is now "
				"applied here, %s\n",
				mac, why, level);
	} else {
		fprintf(stderr,
				"bluetooth: RX stream on %s (%s): the phone's volume will not scale the stream here (V1 volume only), %s\n",
				mac, why, level);
	}
	return true;
}

static void do_set_receiver_codec(const char *codec) {
	char mac[BT_MAC_MAX];
	if (!codec || !codec[0] || !btstack_audio_source(mac, sizeof(mac))) {
		set_op(BT_OP_FAILED, NULL);
		return;
	}

	// The level the sending device had set, carried over by hand: the PCM the
	// renegotiation builds is a new object at bluealsa's default volume, and the
	// phone does not send its level again, so without this its volume keys stop
	// reaching the player after a codec change.
	int volume = -1;
	if (!btstack_pcm_volume_get(mac, true, &volume)) {
		volume = -1;
	}

	bool done = btstack_select_codec_dir(mac, true, codec);
	sleep_ms(600);

	if (done) {
		// The mode first, then the level: the new PCM is a new object with the
		// daemon's defaults, and a level written into it is only heard if the
		// decoder is the one applying it. The same single retry as the level's.
		bool applied = rx_apply_soft_volume(mac, "after the codec change");
		if (!applied) {
			sleep_ms(400);
			applied = rx_apply_soft_volume(mac, "after the codec change");
		}
		if (applied) {
			g_rx_volume_generation = btstack_rx_pcm_generation();
			g_rx_volume_misses = 0;
		}
	}

	if (done && volume >= 0) {
		// The PCM comes back a moment after the transport does, so one retry
		// covers the case where it is not there yet on the first try.
		if (!btstack_pcm_volume_set(mac, true, volume)) {
			sleep_ms(400);
			btstack_pcm_volume_set(mac, true, volume);
		}
	}

	do_read_receiver();
	set_op(done ? BT_OP_OK : BT_OP_FAILED, codec);
}

static void do_read_receiver(void) {
	pthread_mutex_lock(&lock);
	unsigned requested = g_rx_requested;
	pthread_mutex_unlock(&lock);
	char mac[BT_MAC_MAX];
	btstack_stream_t info;
	bool sending = btstack_audio_source(mac, sizeof(mac));
	bool have = sending && btstack_stream_info(mac, true, &info);
	char current[BT_MAC_MAX];
	if (sending && (!btstack_audio_source(current, sizeof(current)) || strcasecmp(mac, current) != 0)) {
		have = false;
		sending = false;
	}

	// Publish the PCM answer before the slower codec and AVRCP queries. The
	// real-time capture thread needs this promptly to open the right format.
	pthread_mutex_lock(&lock);
	if (have) {
		snprintf(g_rx_stream.codec, sizeof(g_rx_stream.codec), "%s", info.codec);
		g_rx_stream.rate = info.rate;
		g_rx_stream.channels = info.channels;
		g_rx_stream.bits = info.bits;
	} else {
		memset(&g_rx_stream, 0, sizeof(g_rx_stream));
	}
	g_rx_serial++;
	g_rx_answered = requested;
	g_serial++;
	pthread_mutex_unlock(&lock);

	// A receive PCM this has not seen yet -- the first one of a link, or one a
	// sender's own codec change built -- gets the volume mode set. Asked here,
	// where every new session of the capture thread already comes through, and
	// kept apart from the answer above so the capture thread is never made to
	// wait for it.
	if (have) {
		unsigned generation = btstack_rx_pcm_generation();
		if (generation != g_rx_volume_generation) {
			if (rx_apply_soft_volume(mac, "new stream")) {
				g_rx_volume_generation = generation;
				g_rx_volume_misses = 0;
			} else if (++g_rx_volume_misses >= RX_VOLUME_TRIES) {
				// A daemon that never answers about this is not asked for ever:
				// this runs about once a second for as long as the mode is on.
				fprintf(stderr, "bluetooth: RX stream on %s: its volume settings did not answer %d times; leaving "
								"them as bluealsa has them\n",
						mac, RX_VOLUME_TRIES);
				g_rx_volume_generation = generation;
				g_rx_volume_misses = 0;
			}
		}
	}

	char codecs[BT_MAX_CODECS][BT_CODEC_MAX];
	char selected[BT_CODEC_MAX] = "";
	int codec_count = 0;
	if (sending) {
		codec_count = btstack_codecs_dir(mac, true, codecs, BT_MAX_CODECS, selected, sizeof(selected));
		btstack_refresh_media_status(mac);
		if (!btstack_audio_source(current, sizeof(current)) || strcasecmp(mac, current) != 0) {
			codec_count = 0;
			selected[0] = '\0';
		}
	}

	pthread_mutex_lock(&lock);
	g_rx_codec_count = codec_count;
	for (int i = 0; i < codec_count; i++) {
		snprintf(g_rx_codecs[i], BT_CODEC_MAX, "%s", codecs[i]);
	}
	snprintf(g_rx_codec_selected, sizeof(g_rx_codec_selected), "%s", selected);
	g_serial++;
	pthread_mutex_unlock(&lock);
}

static void do_media_command(const char *member) {
	char mac[BT_MAC_MAX];
	if (!member || !member[0] || !btstack_audio_source(mac, sizeof(mac))) {
		return;
	}
	if (!btstack_media_command(mac, member)) {
		fprintf(stderr, "bluetooth: %s was refused by %s\n", member, mac);
		// The command did not land, so the assumption made when it was posted
		// did not happen: ask what is really true rather than leave the guess
		// standing.
		btstack_refresh_media_status(mac);
	}
}

bool bluetooth_receiver_playing(void) {
	char status[32];
	if (!btstack_media_status(status, sizeof(status))) {
		return false;
	}
	return strcasecmp(status, "playing") == 0;
}

void bluetooth_receiver_note_playing(bool playing) { btstack_note_media_status(playing ? "playing" : "paused"); }

int bluetooth_receiver_sending(unsigned *serial_out) {
	char mac[BT_MAC_MAX];
	if (!btstack_audio_source(mac, sizeof(mac))) {
		btstack_transport_sending(NULL, serial_out);
		return -1;
	}
	return btstack_transport_sending(mac, serial_out);
}

// Whether a device that could be the receiver's sender is still connected.
//
// Deliberately not "is a PCM published", which is the question the whole rest
// of this section answers: the two part company exactly while a sender is
// rebuilding its transport for a codec change, and that gap is what the
// receiver has to survive. The device itself stays connected throughout, is
// what bluez keeps saying, and is the only evidence that there is still
// something to wait for.
bool bluetooth_receiver_peer_connected(void) {
	bool connected = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count && !connected; i++) {
		connected = g_paired[i].connected && !sonixlink_bt_is_peer(g_paired[i].mac);
	}
	pthread_mutex_unlock(&lock);
	return connected;
}

// The sender is linked, says it is playing, and no frames arrive: the transport
// it was on has died and it has never opened another. bluealsa keeps naming a
// PCM for the dead one, so every open succeeds and every read delivers nothing
// -- which is what the receiver's first-frame watchdog reports as "says it is
// playing and nothing has arrived in 3000 ms; this PCM is not the live one".
//
// Opening it again cannot help. What does is the invitation receiver mode
// already uses for a paired source that is linked but silent: asking bluez to
// connect the other end's A2DP source profile, which makes it negotiate a fresh
// stream. In the log from the report that is the difference between the 12:41
// recovery -- invite, CONFIGURED -> OPEN -> STREAMING, audio -- and 12:42, where
// the transport never came back and the mode had to be switched off and on.
//
// Posted, not done here: the invitation waits on D-Bus for up to the connect
// timeout, and this is called from the capture thread.
void bluetooth_receiver_ask_to_stream(void) {
	char mac[BT_MAC_MAX];
	char name[BT_NAME_MAX];
	if (!bluetooth_receiver_device(mac, sizeof(mac), name, sizeof(name))) {
		return;
	}
	job_t job = {.type = JOB_RX_INVITE};
	snprintf(job.text, sizeof(job.text), "%s", mac);
	fprintf(stderr, "bluetooth: asking %s to open its A2DP stream again; nothing is arriving\n", mac);
	post_job(&job);
}

bool bluetooth_receiver_stream(bt_stream_t *out) {
	if (!out) {
		return false;
	}
	pthread_mutex_lock(&lock);
	*out = g_rx_stream;
	pthread_mutex_unlock(&lock);
	return out->codec[0] != '\0';
}

// What the phone offered on the link that is up, and which of them it is using.
// Unlike the headphone direction this is read on the spot rather than cached:
// the list is only ever wanted while the receiver page is open, and a poll for
// it would be a D-Bus round trip every half second for nothing.
int bluetooth_receiver_codecs(char out[][BT_CODEC_MAX], int max, char *selected, int selected_size) {
	if (selected && selected_size) {
		selected[0] = '\0';
	}
	if (!out || max <= 0) {
		return 0;
	}

	// Read here, asked on the worker: see g_rx_codecs.
	pthread_mutex_lock(&lock);
	int count = g_rx_codec_count < max ? g_rx_codec_count : max;
	for (int i = 0; i < count; i++) {
		size_t length = strnlen(g_rx_codecs[i], BT_CODEC_MAX - 1);
		memcpy(out[i], g_rx_codecs[i], length);
		out[i][length] = '\0';
	}
	if (selected && selected_size > 0) {
		snprintf(selected, (size_t)selected_size, "%s", g_rx_codec_selected);
	}
	pthread_mutex_unlock(&lock);
	return count;
}

bool bluetooth_receiver_track(bt_track_t *out) {
	if (!out) {
		return false;
	}
	btstack_track_t track;
	bool have = btstack_media_track(&track);
	snprintf(out->title, sizeof(out->title), "%s", track.title);
	snprintf(out->artist, sizeof(out->artist), "%s", track.artist);
	snprintf(out->album, sizeof(out->album), "%s", track.album);
	out->duration_ms = track.duration_ms;
	return have;
}

void bluetooth_receiver_set_codec(const char *codec) {
	if (!codec || !codec[0]) {
		return;
	}
	job_t job = {.type = JOB_RX_CODEC};
	snprintf(job.text, sizeof(job.text), "%s", codec);
	post_job(&job);
}

unsigned bluetooth_receiver_stream_serial(void) {
	pthread_mutex_lock(&lock);
	unsigned now = g_rx_serial;
	pthread_mutex_unlock(&lock);
	return now;
}

unsigned bluetooth_receiver_track_serial(void) { return btstack_media_serial(); }

unsigned bluetooth_refresh_receiver(void) {
	pthread_mutex_lock(&lock);
	bool queued = queue_has(JOB_RX_INFO);
	if (!queued && queue_count < JOB_QUEUE_LEN) {
		job_t job = {.type = JOB_RX_INFO};
		queue[(queue_head + queue_count) % JOB_QUEUE_LEN] = job;
		queue_count++;
		pthread_cond_signal(&wake);
		queued = true;
	}
	unsigned ticket = 0;
	if (queued) {
		if (++g_rx_requested == 0) ++g_rx_requested;
		ticket = g_rx_requested;
	}
	pthread_mutex_unlock(&lock);
	return ticket;
}

unsigned bluetooth_receiver_answered(void) {
	pthread_mutex_lock(&lock);
	unsigned answer = g_rx_answered;
	pthread_mutex_unlock(&lock);
	return answer;
}

void bluetooth_receiver_command(const char *member) {
	if (!member || !member[0]) {
		return;
	}
	job_t job = {.type = JOB_MEDIA};
	snprintf(job.text, sizeof(job.text), "%s", member);
	post_job(&job);
}

static void do_set_volume(int percent) {
	char mac[BT_MAC_MAX] = "";
	pthread_mutex_lock(&lock);
	if (g_enabled && g_a2dp_connected) {
		snprintf(mac, sizeof(mac), "%s", g_a2dp_mac);
	}
	pthread_mutex_unlock(&lock);
	if (!mac[0]) {
		return;
	}

	// Keep the local change queued even while the bridge is opening its PCM:
	// that lets it beat the initial headphone-volume adoption. If the bridge
	// is not yet usable, also try the same properties through btstack's
	// separately-owned D-Bus connection instead of dropping the volume key.
	bool bridge_ready = btvolume_available();
	btvolume_notify_local(percent);
	if (bridge_ready) {
		return;
	}
	if (percent < 0) {
		percent = 0;
	} else if (percent > 100) {
		percent = 100;
	}

	int level = (percent * 127 + 50) / 100;
	int packed = (level << 8) | level; // equal channels, neither muted
	bool soft_volume = !bluetooth_volume_sync();
	bool mode_ok = btstack_pcm_softvolume_set(mac, false, soft_volume);
	bool volume_ok = btstack_pcm_volume_set(mac, false, packed);
	if (!mode_ok || !volume_ok) {
		fprintf(stderr, "bluetooth: volume fallback for %s failed (SoftVolume %s, Volume %s)\n", mac,
				mode_ok ? "ok" : "failed", volume_ok ? "ok" : "failed");
	}
}

// The name of a known device, for the toast. Falls back to the address.
static void name_for(const char *mac, char *out, size_t size) {
	snprintf(out, size, "%s", mac);

	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count; i++) {
		if (strcasecmp(g_paired[i].mac, mac) == 0) {
			snprintf(out, size, "%s", g_paired[i].name);
			pthread_mutex_unlock(&lock);
			return;
		}
	}
	for (int i = 0; i < g_found_count; i++) {
		if (strcasecmp(g_found[i].mac, mac) == 0) {
			snprintf(out, size, "%s", g_found[i].name);
			pthread_mutex_unlock(&lock);
			return;
		}
	}
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// what the bus says
// ---------------------------------------------------------------------------

// Called on the D-Bus reader thread. It must not make a call of its own -- the
// reply would have to be read by the thread that is still inside the handler --
// so it only wakes the worker, which re-reads properly.
static void on_bus_change(void) {
	job_t job = {.type = JOB_REFRESH};
	post_job(&job);
}

// The firmware's patched bluetoothd also pushes "BT:CHANGE <mac> AudioSink
// connected" at whoever holds /var/run/sys_client. Nothing is decided from it
// any more -- bluealsa's PCM objects are the truth, and they arrive on the bus
// -- but it is a free hint that something moved, so it is used as one.
static void notification_cb(const char *message) {
	if (strncmp(message, "BT:", 3) != 0) {
		return;
	}
	if (strncmp(message, "BT:CHANGE ", 10) == 0 || strncmp(message, "BT:CODEC ", 9) == 0) {
		job_t job = {.type = JOB_REFRESH};
		post_job(&job);
	}
}

// ---------------------------------------------------------------------------
// worker
// ---------------------------------------------------------------------------

static bool take_job(job_t *out) {
	if (queue_count == 0) {
		return false;
	}
	*out = queue[queue_head];
	queue_head = (queue_head + 1) % JOB_QUEUE_LEN;
	queue_count--;
	return true;
}

// A refresh already waiting is a refresh that will read whatever the next
// signal would have made it read. Without this, a device that connects fires
// several PropertiesChanged in a row and fills the queue with the same job,
// pushing out the connection the user actually asked for.
static bool queue_has(job_type_t type) {
	for (int i = 0; i < queue_count; i++) {
		if (queue[(queue_head + i) % JOB_QUEUE_LEN].type == type) {
			return true;
		}
	}
	return false;
}

static bool post_job(const job_t *job) {
	pthread_mutex_lock(&lock);
	bool duplicate = (job->type == JOB_REFRESH || job->type == JOB_RX_INFO || job->type == JOB_RX_INVITE) &&
					 queue_has(job->type);
	bool queued = duplicate || queue_count < JOB_QUEUE_LEN;
	if (!duplicate && queued) {
		queue[(queue_head + queue_count) % JOB_QUEUE_LEN] = *job;
		queue_count++;
		pthread_cond_signal(&wake);
	}
	pthread_mutex_unlock(&lock);

	if (!queued) {
		fprintf(stderr, "bluetooth: job queue full (%d); dropping a job of type %d\n", JOB_QUEUE_LEN, (int)job->type);
	}
	return queued;
}

// Stops bluealsa and starts it again with the current options, then asks the
// headphones that were playing for their A2DP stream: bluez closes it when
// bluealsa's endpoints go and keeps only the link, and opens nothing again by
// itself when the new daemon registers. Some headphones ask for the stream
// again, others (a WF-1000XM5) wait, and the sound ends up on the jack.
//
// `resume` is false when the caller knows better than the cached state what
// should come back: before a connection made from this side, where the cache
// may still name headphones that have just been disconnected on purpose.
static void restart_bluealsa_ex(const char *why, bool resume) {
	pthread_mutex_lock(&lock);
	char playing[BT_MAC_MAX];
	copy_field(playing, sizeof(playing), resume && g_a2dp_connected ? g_a2dp_mac : "", sizeof(g_a2dp_mac));
	pthread_mutex_unlock(&lock);

	fprintf(stderr, "bluetooth: restarting bluealsa: %s\n", why);
	g_bluealsa_restarted = playing[0] != '\0';
	stop_process("bluealsa");
	sleep_ms(300);
	codec_auto_done[0] = '\0'; // the new daemon negotiates again
	if (ensure_bluealsa() && playing[0]) {
		// Not at once: bluealsa takes its name on the bus first and registers
		// its endpoints with bluez after, and a connect in between fails
		// ("Failed": nothing to connect the stream to). A few tries a moment
		// apart.
		fprintf(stderr, "bluetooth: asking %s for its A2DP stream again\n", playing);
		for (int attempt = 0; attempt < 4; attempt++) {
			sleep_ms(attempt == 0 ? 800 : 1500);
			if (btstack_connect_a2dp(playing, CONNECT_TIMEOUT_MS)) {
				break;
			}
		}
	}
}

static void restart_bluealsa(const char *why) { restart_bluealsa_ex(why, true); }

// Car mode, the part that decides. See "car mode" above ensure_bluealsa() for
// what it is and why; everything here runs on the worker.
//
// The restart goes through a pointer so the host tests can count restarts
// instead of stopping somebody's daemon.
static void (*car_restart)(const char *why, bool resume) = restart_bluealsa_ex;

// Points car mode at `mac`, or ends it with NULL. bluealsa is restarted only
// when that changes what it has to be started with; returns whether it was.
static bool car_mode_set(const char *mac, const char *why, bool resume) {
	bool had = g_car_mac[0] != '\0';
	bool want = mac && mac[0];
	if (want) {
		snprintf(g_car_mac, sizeof(g_car_mac), "%.*s", (int)(sizeof(g_car_mac) - 1), mac);
	} else {
		g_car_mac[0] = '\0';
	}
	g_car_gone_since = 0;
	if (had == want) {
		return false;
	}
	car_restart(why, resume);
	return true;
}

static bool car_is_linked(void) {
	bool linked = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count && !linked; i++) {
		linked = g_paired[i].connected && strcasecmp(g_paired[i].mac, g_car_mac) == 0;
	}
	pthread_mutex_unlock(&lock);
	return linked;
}

// Ends car mode once the car has been gone for a while, so the headphones that
// connect next are offered every codec again. "A while" because a car that
// drops the link is usually back within seconds -- the Tesla does exactly that
// after a refused channel -- and each change of mode is a restart of the
// daemon. Whatever is playing through the car-mode daemon by then is asked for
// its stream again, as after any other restart.
static void car_mode_review(void) {
	if (!g_car_mac[0]) {
		return;
	}
	if (car_is_linked()) {
		g_car_gone_since = 0;
		return;
	}
	// Kept while nothing at all is linked and the car is the last device: the
	// car watch (car_watch) pages it every minute, and letting the mode go
	// would restart the daemon twice a minute for nothing. Headphones that
	// link next end it as before (invite_sinks, car_mode_before_connect).
	bool anything_linked = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count && !anything_linked; i++) {
		anything_linked = g_paired[i].connected;
	}
	pthread_mutex_unlock(&lock);
	if (!anything_linked && strcasecmp(g_car_mac, config_get("wireless", BT_LAST_DEVICE_KEY, "")) == 0) {
		g_car_gone_since = 0;
		return;
	}
	uint32_t now = now_ms();
	if (!g_car_gone_since) {
		g_car_gone_since = now ? now : 1;
		return;
	}
	if ((int32_t)(now - g_car_gone_since) < CAR_MODE_LINGER_MS) {
		return;
	}
	fprintf(stderr, "bluetooth: %s has been gone for %d s; car mode off\n", g_car_mac,
			(int)(now - g_car_gone_since) / 1000);
	car_mode_set(NULL, "car mode off", true);
}

// Before a connection made from this side. Here the stream is configured
// within a second or two of the link, long before invite_sinks() would look,
// so the daemon has to be the right one before the page goes out: with the car
// options for a car, and without them for anything else the user picks while
// they are still on.
static void car_mode_before_connect(const char *mac) {
	if (car_mode_setting() != CAR_MODE_AUTO) {
		return;
	}
	btstack_device_t devices[BT_MAX_DEVICES];
	int count = btstack_devices(devices, BT_MAX_DEVICES);
	for (int i = 0; i < count; i++) {
		if (strcasecmp(devices[i].address, mac) != 0) {
			continue;
		}
		bool restarted = false;
		if (car_mode_applies(&devices[i])) {
			if (!g_car_mac[0]) {
				fprintf(stderr, "bluetooth: %s is a car (class 0x%06x); car mode on before connecting\n", mac,
						devices[i].cod);
			}
			restarted = car_mode_set(mac, "car mode on", false);
		} else if (g_car_mac[0]) {
			fprintf(stderr, "bluetooth: %s is not a car; car mode off before connecting\n", mac);
			restarted = car_mode_set(NULL, "car mode off", false);
		}
		if (restarted) {
			sleep_ms(CAR_MODE_SETTLE_MS);
		}
		return;
	}
}

// A source that refused the invitation is not asked again for a minute.
//
// Every invitation is a ConnectProfile with a twenty-five second deadline, and
// the receiver page is opened and closed as often as the user likes: with no
// memory of the refusal the same phone that is switched off was asked again on
// every visit, five seconds of the worker each time, and the log carries that
// as a "ConnectProfile(A2DP source) ... NotReady" storm. Worker thread only,
// so no lock.
#define INVITE_BACKOFF_MS 60000
#define INVITE_BACKOFF_MAX 8

static struct {
	char mac[BT_MAC_MAX];
	uint32_t until;
} invite_backoff[INVITE_BACKOFF_MAX];

static bool invite_is_blocked(const char *mac) {
	for (int i = 0; i < INVITE_BACKOFF_MAX; i++) {
		if (invite_backoff[i].mac[0] && strcasecmp(invite_backoff[i].mac, mac) == 0) {
			return (int32_t)(now_ms() - invite_backoff[i].until) < 0;
		}
	}
	return false;
}

static void invite_remember(const char *mac, bool refused) {
	for (int i = 0; i < INVITE_BACKOFF_MAX; i++) {
		if (invite_backoff[i].mac[0] && strcasecmp(invite_backoff[i].mac, mac) == 0) {
			if (!refused) {
				invite_backoff[i].mac[0] = '\0';
			} else {
				invite_backoff[i].until = now_ms() + INVITE_BACKOFF_MS;
			}
			return;
		}
	}
	if (!refused) {
		return;
	}
	for (int i = 0; i < INVITE_BACKOFF_MAX; i++) {
		if (!invite_backoff[i].mac[0]) {
			snprintf(invite_backoff[i].mac, sizeof(invite_backoff[i].mac), "%s", mac);
			invite_backoff[i].until = now_ms() + INVITE_BACKOFF_MS;
			return;
		}
	}
	// Full: the oldest entry goes, so the newest refusal is still honoured.
	memmove(&invite_backoff[0], &invite_backoff[1], sizeof(invite_backoff[0]) * (INVITE_BACKOFF_MAX - 1));
	snprintf(invite_backoff[INVITE_BACKOFF_MAX - 1].mac, sizeof(invite_backoff[0].mac), "%s", mac);
	invite_backoff[INVITE_BACKOFF_MAX - 1].until = now_ms() + INVITE_BACKOFF_MS;
}

static bool try_invite_source(const char *mac, bool connected, bool *waited) {
	if (!*waited) {
		sleep_ms(800); // the new daemon registers its endpoints after its name
		*waited = true;
	}
	fprintf(stderr, "bluetooth: asking %s to stream here%s\n", mac,
			connected ? "" : " (reconnecting paired source)");
	char why[160] = "";
	bool asked = btstack_connect_a2dp_source_why(mac, CONNECT_TIMEOUT_MS, why, sizeof(why));
	if (!asked && strstr(why, "NotReady")) {
		// This side, not that device: bluez has not finished registering
		// the endpoints the new bluealsa put up, and answers at once. One
		// more try a moment later is what turns the log's
		// "ConnectProfile(A2DP source) -> NotReady" a second after
		// "bluealsa on the bus" into a connection.
		sleep_ms(1500);
		asked = btstack_connect_a2dp_source_why(mac, CONNECT_TIMEOUT_MS, why, sizeof(why));
	}
	if (!asked) {
		invite_remember(mac, true);
		return false;
	}
	invite_remember(mac, false);
	if (!wait_for_receiver_audio(mac, A2DP_CONFIRM_MS)) {
		fprintf(stderr, "bluetooth: A2DP source profile accepted for %s; receiver PCM not visible yet\n",
				mac);
	}
	return true;
}

// When receiver mode opens, invite a phone/computer that is already linked,
// and reconnect a bonded A2DP source that dropped its ACL while the local Sink
// endpoint was unavailable. Headphones are never invited in this direction.
static void invite_sources(void) {
	char active[BT_MAC_MAX];
	if (btstack_audio_source(active, sizeof(active))) {
		g_preferred_source[0] = '\0';
		fprintf(stderr, "bluetooth: already receiving audio from %s\n", active);
		return;
	}

	char preferred[BT_MAC_MAX];
	snprintf(preferred, sizeof(preferred), "%s", g_preferred_source);
	g_preferred_source[0] = '\0';

	btstack_device_t devices[BT_MAX_DEVICES];
	int count = btstack_devices(devices, BT_MAX_DEVICES);
	bool waited = false;

	if (preferred[0]) {
		bool connected = false;
		for (int i = 0; i < count; i++) {
			if (strcasecmp(devices[i].address, preferred) == 0) {
				connected = devices[i].connected;
				break;
			}
		}
		if (try_invite_source(preferred, connected, &waited)) {
			return;
		}
	}

	for (int i = 0; i < count; i++) {
		if (preferred[0] && strcasecmp(devices[i].address, preferred) == 0) {
			continue;
		}
		if (devices[i].audio_sink) {
			continue;
		}

		// A connected non-headphone was already invited by the old path. An
		// unconnected device is only a candidate when BlueZ says it is bonded
		// and it advertises the A2DP Source role (or identifies as a phone).
		bool source_candidate = advertises_a2dp_source(&devices[i]);
		if (!devices[i].connected && !(devices[i].paired && source_candidate)) {
			continue;
		}

		if (invite_is_blocked(devices[i].address)) {
			continue;
		}

		if (try_invite_source(devices[i].address, devices[i].connected, &waited)) {
			return; // only one phone should stream to the receiver at a time
		}
	}
}

// ---------------------------------------------------------------------------
// A sink that is linked without its A2DP profile
//
// The same invitation as above, in the direction the player sends in, and for
// the opposite failure. A car is what this exists for: the user picks the
// player on the car's screen, the car opens the ACL, AVRCP comes up -- the
// track, the artist and the play state all show on its display -- and the A2DP
// transport underneath is never configured, because bluez only opens the audio
// profile by itself when THIS end asked for the connection. Connecting from the
// player's own list goes through connect_device_ex(), which asks for the
// profile explicitly; a connection the car started goes through nothing at all.
//
// The result is the report exactly: pairing works, metadata appears, and the
// music carries on coming out of the 3.5 mm socket without a single error in
// the log -- because from bluez's side nothing has failed. There is simply no
// audio profile on a link that already exists.
//
// So a paired, connected device that advertises an A2DP Sink -- or is an audio
// device by class of device, which is known before its SDP record is -- and has
// no PCM of its own is asked for the profile directly. After a grace period,
// never while the user has an action queued, and never while another sink is
// already playing.
//
// A link gets more than one ask. The report's Tesla answers the first one with
// "Connection refused - security block" at the AVDTP PSM -- the profile is only
// reachable once the link is authenticated, and the connection has just been
// made -- then twice with "Device or resource busy" while bluez still has the
// attempt in hand. Asked once, the car stayed silent for the five minutes it
// took to reconnect it by hand. A refusal is therefore retried a few seconds
// later, a bounded number of times per link.
//
// "Device or resource busy" is not one of those refusals, though, and the
// second car's log shows what it is: the car had opened the A2DP signalling
// channel itself a quarter of a second after the link, and bluez was giving it
// thirty seconds to configure a stream before doing so on its own
// (set_disconnect_timer() timeout 30 -- this firmware's bluetoothd; upstream
// waits one second). For those thirty seconds every request for the profile
// is answered "busy" out of sink_connect(), whatever is asked and however
// often: all five invitations, four seconds apart, fell inside them and the
// stream came up at second thirty regardless. So "busy" means bluez has the
// stream in hand. It is said once and looked at again after bluez has had its
// thirty seconds, which is only for the case where nothing came of them.
#define SINK_INVITE_MAX 8
#define SINK_INVITE_GRACE_MS 3000
#define SINK_INVITE_TIMEOUT_MS 8000
#define SINK_INVITE_RETRY_MS 4000
#define SINK_INVITE_BUSY_MS 35000
#define SINK_INVITE_TRIES 5

// Whether a refused ConnectProfile was bluez saying it is already connecting
// that profile: EBUSY out of sink_connect(), or InProgress from the device
// object when a Connect is still running.
static bool invite_was_busy(const char *why) {
	return why && (strstr(why, "resource busy") != NULL || strstr(why, "InProgress") != NULL);
}

static struct {
	char mac[BT_MAC_MAX];
	uint32_t linked_since;
	uint32_t retry_at; // when a refused invitation may be made again
	uint8_t tries;
	bool asked;
} sink_invites[SINK_INVITE_MAX];

// When the next invitation is due, 0 when none is waiting. The worker reads it
// to shorten its sleep: the poll is fifteen seconds apart, and making a car
// wait that long for the stream it should have had at once is not the point.
static uint32_t sink_invite_due; // worker only

static void sink_invite_forget(const char *mac) {
	for (int i = 0; i < SINK_INVITE_MAX; i++) {
		if (mac && sink_invites[i].mac[0] && strcasecmp(sink_invites[i].mac, mac) != 0) {
			continue;
		}
		sink_invites[i].mac[0] = '\0';
		sink_invites[i].asked = false;
		sink_invites[i].linked_since = 0;
		sink_invites[i].retry_at = 0;
		sink_invites[i].tries = 0;
	}
}

static void invite_sinks(void) {
	// Only in the sending direction. As a receiver bluealsa carries no A2DP
	// source profile at all, and asking bluez for one this end does not
	// register is a request that can only fail.
	if (receiver_profile_wanted() || !bluetooth_get_enabled()) {
		sink_invite_due = 0;
		return;
	}
	if (user_job_waiting()) {
		return; // the user is connecting, disconnecting or pairing something
	}

	// Before anything that returns early: a car that has gone leaves bluealsa
	// in car mode whether or not something else is playing by now.
	car_mode_review();

	char playing[BT_MAC_MAX];
	if (btstack_audio_sink(playing, sizeof(playing))) {
		sink_invite_forget(NULL); // something is playing: nothing to ask for
		sink_invite_due = 0;
		return;
	}

	// Cheap first. The cached list is the one the interface draws and it has
	// just been refreshed; when it says nothing is connected there is nothing
	// to invite, and the fuller list -- the one that carries the A2DP roles and
	// costs a GetManagedObjects -- is not worth asking for. That leaves the one
	// state this is about: a device linked, and no sound going to it.
	bool any_connected = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count && !any_connected; i++) {
		any_connected = g_paired[i].connected && !sonixlink_bt_is_peer(g_paired[i].mac);
	}
	pthread_mutex_unlock(&lock);
	if (!any_connected) {
		sink_invite_forget(NULL);
		sink_invite_due = 0;
		return;
	}

	btstack_device_t devices[BT_MAX_DEVICES];
	int count = btstack_devices(devices, BT_MAX_DEVICES);
	uint32_t now = now_ms();

	// Entries whose device has gone are dropped, so a link that comes back is
	// asked again rather than being remembered as already asked.
	for (int i = 0; i < SINK_INVITE_MAX; i++) {
		if (!sink_invites[i].mac[0]) {
			continue;
		}
		bool present = false;
		for (int d = 0; d < count && !present; d++) {
			present = devices[d].connected && strcasecmp(devices[d].address, sink_invites[i].mac) == 0;
		}
		if (!present) {
			// Gone: the link that comes back is a new one, with a fresh set of
			// attempts -- the refusals above belong to the old authentication.
			sink_invites[i].mac[0] = '\0';
			sink_invites[i].asked = false;
			sink_invites[i].linked_since = 0;
			sink_invites[i].retry_at = 0;
			sink_invites[i].tries = 0;
		}
	}

	sink_invite_due = 0;
	for (int i = 0; i < count; i++) {
		const btstack_device_t *dev = &devices[i];
		if (!dev->connected || !dev->paired) {
			continue;
		}
		// A phone, a computer or anything else advertising an A2DP Source is
		// the receiver's business, not this direction's, and so is SonixLink.
		if (dev->audio_source || sonixlink_bt_is_peer(dev->address)) {
			continue;
		}
		if (!dev->audio_sink && cod_major(dev) != COD_MAJOR_AUDIO) {
			continue;
		}

		int slot = -1;
		for (int s = 0; s < SINK_INVITE_MAX && slot < 0; s++) {
			if (sink_invites[s].mac[0] && strcasecmp(sink_invites[s].mac, dev->address) == 0) {
				slot = s;
			}
		}
		for (int s = 0; s < SINK_INVITE_MAX && slot < 0; s++) {
			if (!sink_invites[s].mac[0]) {
				slot = s;
			}
		}
		if (slot < 0) {
			continue;
		}
		if (!sink_invites[slot].mac[0]) {
			copy_field(sink_invites[slot].mac, sizeof(sink_invites[slot].mac), dev->address,
					   sizeof(dev->address));
			sink_invites[slot].linked_since = now;
			sink_invites[slot].retry_at = 0;
			sink_invites[slot].tries = 0;
			sink_invites[slot].asked = false;
		}
		if (sink_invites[slot].asked) {
			continue;
		}
		uint32_t due = sink_invites[slot].linked_since + SINK_INVITE_GRACE_MS;
		if ((int32_t)(sink_invites[slot].retry_at - due) > 0) {
			due = sink_invites[slot].retry_at;
		}
		if ((int32_t)(now - due) < 0) {
			sink_invite_due = due;
			continue;
		}
		uint32_t linked_for = now - sink_invites[slot].linked_since;

		// The daemon first, while no stream exists yet: bluez configures the
		// stream with the endpoints it finds when it gets to it, and for a
		// car those have to be the plain ones (see "car mode"). The other way
		// round too -- headphones that link while the daemon is still in car
		// mode for a car that has left get the full list back before they are
		// asked. With the car still linked the mode stays: one daemon serves
		// both, and changing it under the car is what must not happen.
		bool mode_changed = false;
		if (car_mode_applies(dev)) {
			if (!g_car_mac[0]) {
				fprintf(stderr, "bluetooth: %s is a car (class 0x%06x) linked with no stream yet; car mode on\n",
						dev->address, dev->cod);
			}
			mode_changed = car_mode_set(dev->address, "car mode on", false);
		} else if (g_car_mac[0] && !car_is_linked()) {
			fprintf(stderr, "bluetooth: %s is gone and %s is not a car; car mode off\n", g_car_mac, dev->address);
			mode_changed = car_mode_set(NULL, "car mode off", false);
		}
		if (mode_changed) {
			// The new daemon takes its bus name first and registers its
			// endpoints after; the invitation waits for them. Where bluez is
			// already holding the stream -- the car that opened the channel
			// itself -- there is nothing more to do than that restart.
			sink_invites[slot].retry_at = now_ms() + CAR_MODE_SETTLE_MS;
			sink_invite_due = sink_invites[slot].retry_at;
			continue;
		}

		fprintf(stderr, "bluetooth: %s is linked with no A2DP profile (%d ms); asking for it\n", dev->address,
				(int)linked_for);
		sink_invites[slot].asked = true;
		sink_invites[slot].tries++;
		char why[160] = "";
		if (!btstack_connect_a2dp_why(dev->address, SINK_INVITE_TIMEOUT_MS, why, sizeof(why))) {
			// A refusal is usually transient -- an unauthenticated link, or
			// bluez still holding the last attempt -- so the next turn of the
			// worker's poll asks again, a few attempts per link.
			bool busy = invite_was_busy(why);
			if (busy && sink_invites[slot].tries < SINK_INVITE_TRIES) {
				sink_invites[slot].asked = false;
				sink_invites[slot].retry_at = now + SINK_INVITE_BUSY_MS;
				sink_invite_due = sink_invites[slot].retry_at;
				fprintf(stderr,
						"bluetooth: bluez is already bringing the stream to %s up (the device opened the A2DP channel "
						"and is given 30 s to configure it); not asking again before that, looking in %d s\n",
						dev->address, SINK_INVITE_BUSY_MS / 1000);
			} else if (sink_invites[slot].tries < SINK_INVITE_TRIES) {
				sink_invites[slot].asked = false;
				sink_invites[slot].retry_at = now + SINK_INVITE_RETRY_MS;
				sink_invite_due = sink_invites[slot].retry_at;
				fprintf(stderr, "bluetooth: the A2DP profile was refused; asking %s again in %d ms (attempt %d of %d)\n",
						dev->address, SINK_INVITE_RETRY_MS, (int)sink_invites[slot].tries, SINK_INVITE_TRIES);
			} else {
				fprintf(stderr, "bluetooth: the A2DP profile was refused %d times; leaving %s to connect it by itself\n",
						SINK_INVITE_TRIES, dev->address);
			}
			continue;
		}
		if (wait_for_a2dp(dev->address, A2DP_CONFIRM_MS)) {
			fprintf(stderr, "bluetooth: audio on %s came up\n", dev->address);
			return;
		}
		fprintf(stderr, "bluetooth: the A2DP profile on %s was accepted but no PCM appeared yet\n", dev->address);
	}
}

// Looking for the car. Going back to the last device happens once, when the
// radio comes up, and a car that is not running then answers "Host is down"
// and is not asked again -- so a player switched on at home and taken to the
// car later never joined it by itself. While nothing at all is connected and
// the last device is a paired car, it is paged once every CAR_WATCH_MS: one
// Connect, which a car that is off answers within five seconds. Nothing is
// tried while the receiver is on, a scan is running, anything is linked, or
// the user has something queued.
#define CAR_WATCH_MS 60000
static uint32_t g_car_watch_at; // worker only

static void car_watch(void) {
	uint32_t now = now_ms();
	if (g_car_watch_at && (int32_t)(now - g_car_watch_at) < 0) {
		return;
	}
	g_car_watch_at = now + CAR_WATCH_MS;
	if (!g_car_watch_at) {
		g_car_watch_at = 1;
	}
	if (receiver_profile_wanted() || btreceiver_is_active() || user_job_waiting()) {
		return;
	}
	char mac[BT_MAC_MAX];
	snprintf(mac, sizeof(mac), "%s", config_get("wireless", BT_LAST_DEVICE_KEY, ""));
	if (!mac[0]) {
		return;
	}
	char other[BT_MAC_MAX];
	if (btstack_audio_sink(other, sizeof(other)) || btstack_audio_source(other, sizeof(other))) {
		return;
	}
	pthread_mutex_lock(&lock);
	bool busy = g_scanning || !g_enabled;
	for (int i = 0; i < g_paired_count && !busy; i++) {
		busy = g_paired[i].connected;
	}
	pthread_mutex_unlock(&lock);
	if (busy) {
		return;
	}
	btstack_device_t devices[BT_MAX_DEVICES];
	int count = btstack_devices(devices, BT_MAX_DEVICES);
	bool car = false;
	for (int i = 0; i < count; i++) {
		if (strcasecmp(devices[i].address, mac) == 0) {
			car = devices[i].paired && !devices[i].connected && car_mode_applies(&devices[i]);
			break;
		}
	}
	if (!car) {
		return;
	}
	fprintf(stderr, "bluetooth: nothing connected; looking for the car %s\n", mac);
	char why[160] = "";
	connect_device_ex(mac, false, why, sizeof(why));
	refresh_devices();
}

// A sink that configures the stream itself and then never opens it -- seen on
// a Toyota head unit: AVDTP Set Configuration from the car, no Open after it.
// bluez leaves the stream for the remote to open, so bluealsa's Acquire hangs
// until its D-Bus deadline, and every play after that is refused with
// NotAuthorized because the hung request still owns the transport. Play then
// flips straight back to pause and nothing is heard.
//
// The way out is for this side to set the stream up: drop the A2DP profile and
// connect it again, which makes bluez the initiator, and bluez opens what it
// configures. Done when the transport has sat in "pending" for STREAM_STUCK_MS,
// at most STREAM_STUCK_TRIES times until the device is seen streaming.
#define STREAM_STUCK_MS 6000
#define STREAM_STUCK_TRIES 2
static char g_stuck_mac[BT_MAC_MAX]; // worker only
static uint32_t g_stuck_due;		 // worker only: when to look again, 0 for not armed
static int g_stuck_tries;			 // worker only
static bool g_stuck_ok;				 // worker only: seen streaming, stop watching

static void stream_stuck_reset(void) {
	g_stuck_mac[0] = '\0';
	g_stuck_due = 0;
	g_stuck_tries = 0;
	g_stuck_ok = false;
}

static void stream_stuck_check(const char *mac) {
	if (strcasecmp(g_stuck_mac, mac) != 0) {
		stream_stuck_reset();
		snprintf(g_stuck_mac, sizeof(g_stuck_mac), "%s", mac);
	}
	if (g_stuck_ok || g_stuck_tries >= STREAM_STUCK_TRIES) {
		g_stuck_due = 0;
		return;
	}
	if (btstack_transport_sending(mac, NULL) != 1) {
		g_stuck_due = 0;
		return;
	}
	uint32_t now = now_ms();
	if (!g_stuck_due) {
		g_stuck_due = now + STREAM_STUCK_MS;
		if (!g_stuck_due) {
			g_stuck_due = 1;
		}
		return;
	}
	if ((int32_t)(now - g_stuck_due) < 0) {
		return;
	}
	g_stuck_due = 0;
	char streams[192];
	if (!btstack_a2dp_streams(mac, streams, sizeof(streams))) {
		return;
	}
	if (strstr(streams, "=active")) {
		g_stuck_ok = true;
		return;
	}
	if (!strstr(streams, "=pending")) {
		return;
	}
	g_stuck_tries++;
	fprintf(stderr,
			"bluetooth: the A2DP stream on %s has been pending for %d s (%s); the sink never opened it, "
			"setting it up again from this side (try %d)\n",
			mac, STREAM_STUCK_MS / 1000, streams, g_stuck_tries);
	btstack_disconnect_a2dp(mac);
	usleep(800 * 1000);
	char err[128];
	if (!btstack_connect_a2dp_why(mac, 25000, err, sizeof(err))) {
		fprintf(stderr, "bluetooth: reconnecting A2DP on %s -> %s\n", mac, err[0] ? err : "failed");
	}
}

static void *bluetooth_worker(void *arg) {
	(void)arg;
	thread_be_background("bluetooth");

	uint32_t last_poll = 0;

	for (;;) {
		job_t job;
		bool have_job;

		pthread_mutex_lock(&lock);
		have_job = take_job(&job);
		if (!have_job) {
			// How long to sleep before the next round. A job wakes the thread
			// anyway, so a longer wait slows nothing the user can ask for; it
			// only drops the wake-ups spent finding nothing to do.
			//
			// The deadline goes through deadline_in_ms(): computing tv_nsec by
			// hand overflows on this 32-bit platform, which makes the wait return
			// EINVAL at once and spins this thread.
			uint32_t wait_ms =
				!g_enabled ? BT_IDLE_WAIT_MS : (power_screen_is_on() ? BT_POLL_MS : BT_POLL_STANDBY_MS);
			// While a sink is missing but its link is still up, the answer is
			// due within the grace above: the usual poll is far too slow to
			// give it.
			if (a2dp_missing_since != 0 && wait_ms > 500) {
				wait_ms = 500;
			}
			// And a sink that is linked without its audio profile: the
			// invitation is due within SINK_INVITE_GRACE_MS of the link, and
			// the poll above is fifteen seconds away, so sleep exactly until
			// then rather than out the whole period.
			// A stream being watched for never opening (stream_stuck_check).
			if (g_stuck_due != 0) {
				int32_t left = (int32_t)(g_stuck_due - now_ms());
				uint32_t want = left <= 0 ? 1 : (uint32_t)left + 50;
				if (wait_ms > want) {
					wait_ms = want;
				}
			}
			if (sink_invite_due != 0) {
				int32_t left = (int32_t)(sink_invite_due - now_ms());
				if (left <= 0) {
					wait_ms = 1;
				} else if (wait_ms > (uint32_t)left + 50) {
					wait_ms = (uint32_t)left + 50;
				}
			}
			struct timespec deadline;
			deadline_in_ms(&deadline, wait_ms);
			pthread_cond_timedwait(&wake, &lock, &deadline);
			have_job = take_job(&job);
		}
		bool enabled = g_enabled;
		bool audio_active = enabled && g_a2dp_connected;
		char active_mac[BT_MAC_MAX];
		snprintf(active_mac, sizeof(active_mac), "%s", g_a2dp_mac);
		pthread_mutex_unlock(&lock);

		// The stream btvolume bridges, and the device airpods talks to. Connect,
		// disconnect and reconnect all reach them as this address changing, so
		// nothing else has to tell them.
		bool have_active = audio_active && active_mac[0];
		btvolume_set_device(have_active ? active_mac : NULL);
		if (have_active) {
			char active_name[BT_NAME_MAX];
			name_for(active_mac, active_name, sizeof(active_name));
			airpods_set_device(active_mac, active_name);
		} else {
			airpods_set_device(NULL, NULL);
		}

		// Asked for by the track start, answered here, read by the line two
		// seconds later.
		pthread_mutex_lock(&lock);
		bool want_streams = g_a2dp_streams_wanted;
		g_a2dp_streams_wanted = false;
		pthread_mutex_unlock(&lock);
		if (want_streams && have_active) {
			char streams[sizeof(g_a2dp_streams)];
			if (btstack_a2dp_streams(active_mac, streams, sizeof(streams))) {
				pthread_mutex_lock(&lock);
				snprintf(g_a2dp_streams, sizeof(g_a2dp_streams), "%s", streams);
				g_a2dp_streams_at = now_ms();
				pthread_mutex_unlock(&lock);
			}
		}

		if (have_active) {
			stream_stuck_check(active_mac);
		} else {
			g_stuck_due = 0;
		}

		if (have_job) {
			char name[BT_NAME_MAX];

			switch (job.type) {
			case JOB_POWER:
				do_power(job.arg_int > 0, job.arg_int < 0);
				pthread_mutex_lock(&lock);
				g_busy = false;
				pthread_mutex_unlock(&lock);
				break;

			case JOB_BOOT_CLEANUP:
				// A switch-on may have arrived after this job was queued. If it
				// arrives during teardown, JOB_POWER runs only afterwards.
				if (wait_out_stock_bringup(&cleanup_checks, WAIT_STOCK_BRINGUP_MS) &&
					!bluetooth_still_wanted()) {
					power_down_boot_stack();
				}
				break;

			case JOB_SCAN:
				do_scan((unsigned)job.arg_int);
				break;

			case JOB_SCAN_STOP:
				do_scan_stop((unsigned)job.arg_int);
				break;

			case JOB_REFRESH:
				refresh_devices();
				// Nobody is waiting on a refresh: it is bluez announcing
				// something, or the backstop below. A device that has just
				// connected and has no audio profile gets asked for one here.
				invite_sinks();
				break;

			case JOB_PAIR: {
				name_for(job.mac, name, sizeof(name));
				// Headphones pair and connect in one action. A phone is bonded
				// here and connects as an audio source after receiver mode
				// registers the local A2DP Sink.
				bool deferred = false;
				bool ok = pair_and_connect(job.mac, &deferred);
				refresh_devices();
				if (ok && deferred) {
					snprintf(g_preferred_source, sizeof(g_preferred_source), "%s", job.mac);
					invite_remember(job.mac, false);
					set_op(BT_OP_NEEDS_RECEIVER, name);
				} else {
					set_op(ok ? BT_OP_OK : BT_OP_FAILED, name);
				}
				break;
			}

			case JOB_CONNECT: {
				name_for(job.mac, name, sizeof(name));
				bool source_only = device_is_a2dp_source_only(job.mac);
				if (source_only && !receiver_profile_wanted()) {
					// Connecting a phone from the Bluetooth list while its local
					// Sink endpoint is off would repeat the role mismatch. Hand
					// it to receiver mode so a2dp-sink starts and invites it.
					fprintf(stderr,
							"bluetooth: %s is an A2DP source; switching to receiver mode to connect it\n",
							job.mac);
					snprintf(g_preferred_source, sizeof(g_preferred_source), "%s", job.mac);
					invite_remember(job.mac, false);
					refresh_devices();
					set_op(BT_OP_NEEDS_RECEIVER, name);
				} else {
					if (!source_only && receiver_profile_wanted()) {
						// The receiver (Bluetooth DAC) left on in the background
						// keeps bluealsa as a sink only, and then a car or a pair
						// of headphones can never be connected: bluez answers
						// "Protocol not available" to every try. Tapping one of
						// them is asking for the output, so the receiver goes.
						fprintf(stderr, "bluetooth: %s takes audio from here; closing the receiver to connect it\n",
								job.mac);
						btreceiver_stop();
						pthread_mutex_lock(&lock);
						g_receiver_profile = false;
						pthread_mutex_unlock(&lock);
						btstack_set_discoverable(effective_discoverable());
						if (!process_running("bluealsa") || !bluealsa_matches_profile(false)) {
							restart_bluealsa("receiver closed for an output device");
						}
						btstack_refresh_audio();
					}
					bool ok = connect_device(job.mac, source_only);
					refresh_devices();
					set_op(ok ? BT_OP_OK : BT_OP_FAILED, name);
				}
				break;
			}

			case JOB_DISCONNECT: {
				name_for(job.mac, name, sizeof(name));
				// A device that is not connected has nothing to disconnect. The
				// row stays tappable while the first teardown is still moving
				// the audio back to the jack, so "disconnect" reached here twice
				// three seconds apart in the log -- and each time it sent a
				// Disconnect to a peer that had already gone.
				bool up = true;
				if (btstack_device_connected(job.mac, &up) && !up) {
					fprintf(stderr, "bluetooth: %s is already disconnected; nothing to do\n", job.mac);
					refresh_devices();
					set_op(BT_OP_OK, name);
					break;
				}
				// Logged, because in the log a link closed from here and a
				// speaker dropping the link look exactly the same otherwise.
				fprintf(stderr, "bluetooth: disconnecting %s (asked for)\n", job.mac);
				btstack_disconnect(job.mac);
				sleep_ms(400);
				refresh_devices();
				set_op(BT_OP_OK, name);
				break;
			}

			case JOB_FORGET:
				name_for(job.mac, name, sizeof(name));
				fprintf(stderr, "bluetooth: forgetting %s\n", job.mac);
				btstack_disconnect(job.mac);
				set_op(btstack_remove(job.mac) ? BT_OP_OK : BT_OP_FAILED, name);
				forget_last_device(job.mac);
				refresh_devices();
				break;

			case JOB_CODECS:
				do_read_codecs();
				break;

			case JOB_LDAC_QUALITY:
				// The daemon reads alsa.conf when it starts, and this job is
				// what that start follows: the saved quality has to be in the
				// file first, or the restart re-reads what was there. The
				// rewrite is also where a stale fixed mode is corrected --
				// see rewrite_alsa_conf_file().
				if (connected_mac(job.mac, sizeof(job.mac))) {
					rewrite_alsa_conf(job.mac);
				}
				if (process_running("bluealsa")) {
					char why[48];
					snprintf(why, sizeof(why), "LDAC %s", bluetooth_ldac_quality());
					restart_bluealsa(why);
				}
				break;

			case JOB_RECEIVER_PROFILE: {
				// Opening and closing the receiver page posts this once each,
				// and going back to the list and in again puts two of them in
				// the queue only seconds apart. Acting on both restarts
				// bluealsa twice, and each restart takes bluez's stream with it;
				// the log has forty restarts in twenty minutes, most of them
				// pairs like that. The newer job reads the same flag, so the
				// older one only has to get out of its way.
				pthread_mutex_lock(&lock);
				bool superseded = queue_has(JOB_RECEIVER_PROFILE);
				pthread_mutex_unlock(&lock);
				if (superseded || !enabled) {
					if (superseded) {
						fprintf(stderr,
								"bluetooth: receiver profile changed again; leaving it to the newer job\n");
					}
					break;
				}
				bool want = receiver_profile_wanted();
				if (want) {
					// Mirror stock V1 (hiby_player + /usr/bin/bluealsa_profile):
					// start bluealsa in a2dp-sink-only mode FIRST so bluetoothd
					// registers AudioSink (0x110b) in SDP and sets the Rendering
					// class of device BEFORE Discoverable exposes the adapter to
					// scanning phones.
					if (!process_running("bluealsa") || !bluealsa_matches_profile(true)) {
						restart_bluealsa("receiver open");
					}
					btstack_refresh_audio();
					sleep_ms(500);
					btstack_set_pairable(true);
					btstack_set_discoverable_timeout(0);
					btstack_set_discoverable(effective_discoverable());
					if (process_running("bluealsa") && bluealsa_matches_profile(true)) {
						invite_sources();
					}
				} else {
					// Hide from phones before tearing down the sink endpoint, and
					// cleanly close any phone link so Android marks it Disconnected
					// rather than seeing the audio endpoint vanish mid-link.
					btstack_set_discoverable(effective_discoverable());
					char sender[BT_MAC_MAX];
					if (btstack_audio_source(sender, sizeof(sender))) {
						btstack_disconnect(sender);
						for (int waited = 0; waited < 1000 && btstack_audio_source(NULL, 0);
							 waited += 100) {
							sleep_ms(100);
						}
					}
					if (!process_running("bluealsa") || !bluealsa_matches_profile(false)) {
						restart_bluealsa("receiver closed");
					}
					btstack_refresh_audio();
				}
				break;
			}

			case JOB_DISCOVERABLE:
				// Receiver mode owns discoverability while active; never advertise
				// before its A2DP sink is registered, and never let a late unload
				// from the TX list page turn Discoverable off over RX mode.
				if (receiver_profile_wanted() &&
					(!process_running("bluealsa") || !bluealsa_matches_profile(true))) {
					break;
				}
				btstack_set_discoverable(effective_discoverable());
				break;

			case JOB_SET_NAME: {
				pthread_mutex_lock(&lock);
				char alias[BT_NAME_MAX];
				snprintf(alias, sizeof(alias), "%s", g_local_name);
				pthread_mutex_unlock(&lock);
				btstack_set_alias(alias);
				break;
			}

			case JOB_SET_CODEC:
				do_set_codec(job.text);
				break;

			case JOB_VOLUME: {
				// Whatever the last value posted was: a held volume key must not
				// turn into fifty writes.
				int percent;
				pthread_mutex_lock(&lock);
				percent = g_pending_volume;
				g_pending_volume = -1;
				pthread_mutex_unlock(&lock);
				if (percent >= 0) {
					do_set_volume(percent);
				}
				break;
			}

			case JOB_RX_INFO:
				do_read_receiver();
				break;

			case JOB_RX_CODEC:
				do_set_receiver_codec(job.text);
				break;

			case JOB_RX_INVITE: {
				// Nothing to invite once the receiver session has ended: the A2DP
				// sink is gone with it, and the ConnectProfile would be refused for
				// lack of a local endpoint. A session left running in the
				// background still has one.
				if (bluetooth_receiver_profile()) {
					bool waited = false;
					try_invite_source(job.text, true, &waited);
				}
				break;
			}

			case JOB_RX_VOLUME_MODE: {
				g_rx_volume_misses = 0;
				char mac[BT_MAC_MAX];
				if (btstack_audio_source(mac, sizeof(mac))) {
					if (rx_apply_soft_volume(mac, "setting changed")) {
						g_rx_volume_generation = btstack_rx_pcm_generation();
					} else {
						g_rx_volume_generation = 0;
					}
				} else {
					g_rx_volume_generation = 0;
				}
				break;
			}

			case JOB_MEDIA:
				do_media_command(job.text);
				break;

			case JOB_NONE:
			default:
				break;
			}
			continue;
		}

		// The invitation to a linked sink that has come due between two polls.
		// The wait above shortened itself to land here, so this is where the
		// grace period set in invite_sinks() actually runs out.
		if (enabled && sink_invite_due != 0 && (int32_t)(now_ms() - sink_invite_due) >= 0) {
			refresh_devices();
			invite_sinks();
			continue;
		}

		// The backstop. bluez says what changed the moment it happens, so this
		// only catches what a lost signal or a dropped connection would have
		// hidden -- including the connection itself having gone.
		uint32_t poll_period = power_screen_is_on() ? BT_POLL_MS : BT_POLL_STANDBY_MS;
		if (enabled && (uint32_t)(now_ms() - last_poll) >= poll_period) {
			last_poll = now_ms();
			if (!btstack_alive()) {
				fprintf(stderr, "bluetooth: the bus connection dropped; opening it again\n");
				if (btstack_open()) {
					btstack_set_change_cb(on_bus_change);
					btstack_register_agent();
					btstack_refresh_audio();
				}
			}
			refresh_devices();
			invite_sinks();
			if (!audio_active) {
				car_watch();
			}
		}
	}

	return NULL;
}

// ---------------------------------------------------------------------------
// public
// ---------------------------------------------------------------------------

void bluetooth_init(void) {
	if (worker_running) {
		return;
	}

	g_enabled = config_get_int("wireless", "bluetooth", 0) != 0;
	g_volume_sync = config_get_int("wireless", "bt_volume_sync", 1) != 0;
	g_rx_soft_volume = config_get_int("bluetooth", "rx_soft_volume", 1) != 0;

	// Before anything asks for it. Bring-up reads it too, but the settings page
	// shows the name with the radio off, and until this the answer was the
	// built-in fallback rather than what the firmware's file says.
	read_local_name();

	btvolume_init();
	btvolume_set_sync(g_volume_sync);
	airpods_init();

	if (pthread_create(&worker, NULL, bluetooth_worker, NULL) != 0) {
		fprintf(stderr, "bluetooth: could not start the worker thread\n");
		g_enabled = false;
		return;
	}
	pthread_detach(worker);
	worker_running = true;

	sysserver_listen(notification_cb);

	if (g_enabled && bluetooth_available()) {
		job_t job = {.type = JOB_POWER, .arg_int = 1};
		g_busy = true;
		post_job(&job);
	} else if (g_enabled) {
		g_enabled = false;
	}
}

bool bluetooth_get_enabled(void) {
	pthread_mutex_lock(&lock);
	bool on = g_enabled;
	pthread_mutex_unlock(&lock);
	return on;
}

static void set_enabled(bool on, bool remember) {
	if (!worker_running) {
		return;
	}

	pthread_mutex_lock(&lock);
	if (g_enabled == on) {
		pthread_mutex_unlock(&lock);
		return;
	}
	g_enabled = on;
	g_busy = true;
	if (!on) {
		g_state = BT_STATE_OFF;
		g_found_count = 0;
		g_scanning = false;
		g_scan_generation++;
		g_serial++;

		// Everything queued concerns a radio that is going off, and whatever the
		// worker is waiting on no longer matters. Dropping the queue keeps the
		// "turning off" notice from sitting there for as long as a pairing
		// attempt takes.
		queue_head = 0;
		queue_count = 0;
	}
	pthread_mutex_unlock(&lock);

	if (remember) {
		config_set_int("wireless", "bluetooth", on ? 1 : 0);
		config_save();
	}

	// The sign carries which kind of "off" this is: see do_power().
	job_t job = {.type = JOB_POWER, .arg_int = on ? 1 : (remember ? -1 : 0)};
	post_job(&job);
}

void bluetooth_set_enabled(bool on) { set_enabled(on, true); }

// The idle park. Same radio, but the setting is left alone: what the user chose
// must survive a battery pulled while the device was asleep in a pocket, and a
// park written to the config comes back as "the user switched Bluetooth off".
void bluetooth_set_enabled_transient(bool on) { set_enabled(on, false); }

void bluetooth_notify_resume(void) {
	if (!worker_running) {
		return;
	}
	pthread_mutex_lock(&lock);
	bool on = g_enabled;
	pthread_mutex_unlock(&lock);
	if (!on) {
		return;
	}
	// The same job the switch posts, on a radio that is already meant to be on:
	// the bring-up runs whatever it finds, which is what a resume needs, and
	// then goes back to the headphones.
	job_t job = {.type = JOB_POWER, .arg_int = 1};
	post_job(&job);
}

bool bluetooth_busy(void) {
	pthread_mutex_lock(&lock);
	bool busy = g_busy;
	pthread_mutex_unlock(&lock);
	return busy;
}

bt_state_t bluetooth_get_state(void) {
	pthread_mutex_lock(&lock);
	bt_state_t state = g_enabled ? g_state : BT_STATE_OFF;
	pthread_mutex_unlock(&lock);
	return state;
}

const char *bluetooth_local_name(void) { return g_local_name; }

bool bluetooth_get_device_alias(const char *mac, char *out, int size) {
	return size > 0 && device_alias_copy(mac, out, (size_t)size);
}

bool bluetooth_set_device_alias(const char *mac, const char *name) {
	char key[BT_ALIAS_KEY_SIZE];
	if (!name || !device_alias_key(mac, key, sizeof(key))) {
		return false;
	}

	char wanted[BT_NAME_MAX];
	snprintf(wanted, sizeof(wanted), "%s", name);
	size_t length = strlen(wanted);
	while (length > 0 && (wanted[length - 1] == ' ' || wanted[length - 1] == '\t')) {
		wanted[--length] = '\0';
	}
	char *start = wanted;
	while (*start == ' ' || *start == '\t') {
		start++;
	}
	if (!*start) {
		return false;
	}

	pthread_mutex_lock(&alias_lock);
	config_set("wireless", key, start);
	const char *stored = config_get("wireless", key, "");
	if (!stored || strcmp(stored, start) != 0) {
		pthread_mutex_unlock(&alias_lock);
		return false; // the fixed-size config table had no room for this key
	}
	device_alias_cache_put_locked(key, start);
	bool saved = config_save();
	pthread_mutex_unlock(&alias_lock);

	pthread_mutex_lock(&lock);
	g_serial++;
	pthread_mutex_unlock(&lock);
	return saved;
}

bool bluetooth_clear_device_alias(const char *mac) {
	char key[BT_ALIAS_KEY_SIZE];
	if (!device_alias_key(mac, key, sizeof(key))) {
		return false;
	}

	pthread_mutex_lock(&alias_lock);
	bt_device_alias_cache_t *entry = device_alias_load_locked(key);
	bool changed = entry && entry->name[0];
	bool saved = true;
	if (changed) {
		config_set("wireless", key, "");
		const char *stored = config_get("wireless", key, "");
		if (!stored || stored[0]) {
			pthread_mutex_unlock(&alias_lock);
			return false;
		}
		entry->name[0] = '\0';
		saved = config_save();
	}
	pthread_mutex_unlock(&alias_lock);

	if (changed) {
		pthread_mutex_lock(&lock);
		g_serial++;
		pthread_mutex_unlock(&lock);
	}
	return saved;
}

bool bluetooth_set_local_name(const char *name) {
	if (!name) {
		return false;
	}

	char wanted[BT_NAME_MAX];
	snprintf(wanted, sizeof(wanted), "%s", name);

	size_t length = strlen(wanted);
	while (length > 0 && (wanted[length - 1] == ' ' || wanted[length - 1] == '\t')) {
		wanted[--length] = '\0';
	}
	const char *start = wanted;
	while (*start == ' ' || *start == '\t') {
		start++;
	}
	if (!*start) {
		return false;
	}

	pthread_mutex_lock(&lock);
	snprintf(g_local_name, sizeof(g_local_name), "%s", start);
	bool enabled = g_enabled;
	pthread_mutex_unlock(&lock);

	config_set("wireless", "bt_name", start);
	config_save();

	// A radio that is off has nothing to tell: bring-up reads the name itself.
	if (enabled) {
		job_t job = {.type = JOB_SET_NAME};
		post_job(&job);
	}
	return true;
}

uint32_t bluetooth_devices_serial(void) {
	pthread_mutex_lock(&lock);
	uint32_t serial = g_serial;
	pthread_mutex_unlock(&lock);
	return serial;
}

int bluetooth_get_paired(bt_device_t *out, int max) {
	if (!out || max <= 0) {
		return 0;
	}
	pthread_mutex_lock(&lock);
	int count = g_paired_count < max ? g_paired_count : max;
	memcpy(out, g_paired, sizeof(bt_device_t) * (size_t)count);
	pthread_mutex_unlock(&lock);
	for (int i = 0; i < count; i++) {
		device_alias_apply(&out[i]);
	}
	return count;
}

int bluetooth_get_found(bt_device_t *out, int max) {
	if (!out || max <= 0) {
		return 0;
	}
	pthread_mutex_lock(&lock);
	int count = g_found_count < max ? g_found_count : max;
	memcpy(out, g_found, sizeof(bt_device_t) * (size_t)count);
	pthread_mutex_unlock(&lock);
	for (int i = 0; i < count; i++) {
		device_alias_apply(&out[i]);
	}
	return count;
}

// A start that failed leaves g_scanning false, and the list page's own tick
// asks again on the next half second: while the controller is down, bluez got
// three StartDiscovery calls inside a second (23:13:49) and would have got them
// for as long as the page stayed open. One attempt per this many milliseconds
// is enough for the page to look alive without that.
#define SCAN_RESTART_MS 2000

void bluetooth_scan_start(void) {
	static uint32_t last_start_ms;

	pthread_mutex_lock(&lock);
	bool skip = g_scanning || !g_enabled || g_busy;
	if (!skip && last_start_ms != 0 && (int32_t)(now_ms() - last_start_ms) < SCAN_RESTART_MS) {
		skip = true;
	}
	unsigned generation = 0;
	if (!skip) {
		g_scanning = true;
		generation = ++g_scan_generation;
		last_start_ms = now_ms();
	}
	pthread_mutex_unlock(&lock);

	if (skip) {
		return;
	}

	job_t job = {.type = JOB_SCAN, .arg_int = (int)generation};
	if (!post_job(&job)) {
		pthread_mutex_lock(&lock);
		if (generation == g_scan_generation) {
			g_scanning = false;
			g_serial++;
		}
		pthread_mutex_unlock(&lock);
	}
}

void bluetooth_scan_stop(void) {
	pthread_mutex_lock(&lock);
	g_scanning = false;
	unsigned generation = ++g_scan_generation;
	g_serial++;
	pthread_mutex_unlock(&lock);
	job_t job = {.type = JOB_SCAN_STOP, .arg_int = (int)generation};
	post_job(&job);
}

bool bluetooth_scan_running(void) {
	pthread_mutex_lock(&lock);
	bool running = g_scanning;
	pthread_mutex_unlock(&lock);
	return running;
}

void bluetooth_refresh(void) {
	pthread_mutex_lock(&lock);
	bool skip = !g_enabled;
	pthread_mutex_unlock(&lock);
	if (skip) {
		return;
	}
	job_t job = {.type = JOB_REFRESH};
	post_job(&job);
}

static void post_device_job(job_type_t type, const char *mac) {
	if (!mac || !mac[0]) {
		return;
	}
	set_op(BT_OP_BUSY, NULL);

	job_t job = {.type = type};
	snprintf(job.mac, sizeof(job.mac), "%s", mac);
	post_job(&job);
}

void bluetooth_pair(const char *mac) { post_device_job(JOB_PAIR, mac); }
void bluetooth_connect(const char *mac) { post_device_job(JOB_CONNECT, mac); }
void bluetooth_disconnect(const char *mac) { post_device_job(JOB_DISCONNECT, mac); }
void bluetooth_forget(const char *mac) { post_device_job(JOB_FORGET, mac); }

// A connected peer other than a phone used only for SonixLink. This is useful
// for the "anything connected?" checks; when the audio output itself matters,
// bluetooth_audio_device() identifies it unambiguously.
bool bluetooth_connected_device(bt_device_t *out) {
	bool found = false;
	pthread_mutex_lock(&lock);
	for (int i = 0; i < g_paired_count; i++) {
		if (g_paired[i].connected && !sonixlink_bt_is_peer(g_paired[i].mac)) {
			if (out) {
				*out = g_paired[i];
			}
			found = true;
			break;
		}
	}
	pthread_mutex_unlock(&lock);
	if (found && out) {
		device_alias_apply(out);
	}
	return found;
}

bool bluetooth_audio_device(bt_device_t *out) {
	pthread_mutex_lock(&lock);
	bool active = g_enabled && g_a2dp_connected && g_a2dp_mac[0];
	if (!active) {
		pthread_mutex_unlock(&lock);
		return false;
	}

	if (out) {
		memset(out, 0, sizeof(*out));
		snprintf(out->mac, sizeof(out->mac), "%s", g_a2dp_mac);
		out->connected = true;

		for (int i = 0; i < g_paired_count; i++) {
			if (strcasecmp(g_paired[i].mac, g_a2dp_mac) == 0) {
				*out = g_paired[i];
				// A live A2DP PCM is the authoritative connection state even
				// during the short interval before BlueZ's paired-list cache
				// catches up.
				out->connected = true;
				break;
			}
		}
		if (!out->name[0]) {
			snprintf(out->name, sizeof(out->name), "%s", out->mac);
		}
	}

	pthread_mutex_unlock(&lock);
	if (out) {
		device_alias_apply(out);
	}
	return true;
}

// ---------------------------------------------------------------------------
// A2DP
// ---------------------------------------------------------------------------

bool bluetooth_audio_active(void) {
	pthread_mutex_lock(&lock);
	bool active = g_enabled && g_a2dp_connected;
	pthread_mutex_unlock(&lock);
	return active;
}

bool bluetooth_a2dp_link_active(void) {
	pthread_mutex_lock(&lock);
	bool enabled = g_enabled;
	bool output = g_a2dp_connected;
	pthread_mutex_unlock(&lock);

	// The receiving PCM is kept in btstack's signal cache, not in
	// g_a2dp_connected (which controls the local player's output routing).
	// Ignore a stale cache while the radio is being switched off.
	return enabled && (output || btstack_audio_source(NULL, 0));
}

bool bluetooth_device_audio_connected(const char *mac) {
	if (!mac || !mac[0]) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool active = g_enabled && g_a2dp_connected && strcasecmp(g_a2dp_mac, mac) == 0;
	pthread_mutex_unlock(&lock);
	return active;
}

unsigned bluetooth_sink_rate(void) {
	pthread_mutex_lock(&lock);
	unsigned rate = (g_enabled && g_a2dp_connected) ? g_sink_rate : 0;
	pthread_mutex_unlock(&lock);
	return rate;
}

void bluetooth_request_a2dp_streams(void) {
	pthread_mutex_lock(&lock);
	g_a2dp_streams_wanted = true;
	pthread_cond_signal(&wake);
	pthread_mutex_unlock(&lock);
}

bool bluetooth_a2dp_streams(char *out, int size, int *age_ms) {
	if (!out || size <= 0) {
		return false;
	}
	pthread_mutex_lock(&lock);
	bool have = g_a2dp_streams[0] != '\0';
	snprintf(out, (size_t)size, "%s", g_a2dp_streams);
	if (age_ms) {
		*age_ms = have ? (int)(now_ms() - g_a2dp_streams_at) : -1;
	}
	pthread_mutex_unlock(&lock);
	return have;
}

void bluetooth_output_pcm(char *out, int size) {
	if (!out || size <= 0) {
		return;
	}
	out[0] = '\0';

	char mac[BT_MAC_MAX];
	pthread_mutex_lock(&lock);
	mac[0] = '\0';
	// The bluealsa PCM, and nothing else. It exists exactly when there is a sink
	// to write to; an ACL link can be up with no audio profile on it at all.
	if (g_enabled && g_a2dp_connected) {
		snprintf(mac, sizeof(mac), "%s", g_a2dp_mac);
	}
	pthread_mutex_unlock(&lock);

	if (!mac[0]) {
		return;
	}

	// alsa-lib already knows what this means: /etc/alsa/conf.d/20-bluealsa.conf
	// defines pcm.bluealsa as a `plug` around the bluealsa plugin, so the rate
	// and format conversion the headphones need comes for free.
	snprintf(out, (size_t)size, "bluealsa:DEV=%s,PROFILE=a2dp", mac);
}

int bluetooth_get_codecs(char out[][BT_CODEC_MAX], int max, char *selected, int selected_size) {
	pthread_mutex_lock(&lock);
	int count = g_codec_count < max ? g_codec_count : max;
	for (int i = 0; i < count; i++) {
		// Copied by length rather than with %s: the compiler cannot see that
		// each row of the table is terminated, and warns that a name could run
		// on into the next one.
		size_t length = strnlen(g_codecs[i], BT_CODEC_MAX - 1);
		memcpy(out[i], g_codecs[i], length);
		out[i][length] = '\0';
	}
	if (selected && selected_size > 0) {
		snprintf(selected, (size_t)selected_size, "%s", g_codec_selected);
	}
	pthread_mutex_unlock(&lock);
	return count;
}

void bluetooth_refresh_codecs(void) {
	job_t job = {.type = JOB_CODECS};
	post_job(&job);
}

int bluetooth_local_codecs(char out[][BT_CODEC_MAX], int max, bool receiving) {
	int have = receiving ? local_sink_count : local_source_count;
	int count = have < max ? have : max;
	for (int i = 0; i < count; i++) {
		const char *name = receiving ? local_sink_codecs[i] : local_source_codecs[i];
		size_t length = strnlen(name, BT_CODEC_MAX - 1);
		memcpy(out[i], name, length);
		out[i][length] = '\0';
	}
	return count;
}

static bool ldac_quality_known(const char *mode) {
	return strcmp(mode, "abr") == 0 || strcmp(mode, "high") == 0 || strcmp(mode, "standard") == 0 ||
		   strcmp(mode, "mobile") == 0;
}

unsigned bluetooth_output_generation(void) {
	pthread_mutex_lock(&lock);
	unsigned g = g_output_generation;
	pthread_mutex_unlock(&lock);
	return g;
}

const char *bluetooth_ldac_quality(void) {
	const char *mode = config_get("wireless", "bt_ldac_quality", "abr");
	return ldac_quality_known(mode) ? mode : "abr";
}

void bluetooth_set_ldac_quality(const char *mode) {
	if (!mode || !ldac_quality_known(mode) || strcmp(mode, bluetooth_ldac_quality()) == 0) {
		return;
	}
	config_set("wireless", "bt_ldac_quality", mode);
	config_save();

	// The option is read when the daemon starts and never again, so a running
	// one has to be replaced for the choice to mean anything now. Queued on the
	// worker like everything else that touches the stack.
	job_t job = {.type = JOB_LDAC_QUALITY};
	post_job(&job);
}

void bluetooth_set_receiver_profile(bool on) {
	pthread_mutex_lock(&lock);
	bool changed = g_receiver_profile != on;
	g_receiver_profile = on;
	pthread_mutex_unlock(&lock);
	if (changed) {
		job_t job = {.type = JOB_RECEIVER_PROFILE};
		post_job(&job);
	}
}

void bluetooth_set_codec(const char *codec) {
	if (!codec || !codec[0]) {
		return;
	}
	// Sent, not written down. The player picks the best one on its own at every
	// connection; this is the one link that is up being told to use something
	// else, and it lasts as long as that link does.
	set_op(BT_OP_BUSY, NULL);

	job_t job = {.type = JOB_SET_CODEC};
	snprintf(job.text, sizeof(job.text), "%s", codec);
	post_job(&job);
}

void bluetooth_set_discoverable(bool on) {
	pthread_mutex_lock(&lock);
	bool enabled = g_enabled;
	g_discoverable = on;
	pthread_mutex_unlock(&lock);
	if (!enabled) {
		return; // nothing to tell bluez; bring-up reads the flag
	}
	job_t job = {.type = JOB_DISCOVERABLE, .arg_int = on ? 1 : 0};
	post_job(&job);
}

bool bluetooth_volume_sync(void) {
	pthread_mutex_lock(&lock);
	bool on = g_volume_sync;
	pthread_mutex_unlock(&lock);
	return on;
}

void bluetooth_set_volume_sync(bool on) {
	pthread_mutex_lock(&lock);
	g_volume_sync = on;
	pthread_mutex_unlock(&lock);

	btvolume_set_sync(on);
	config_set_int("wireless", "bt_volume_sync", on ? 1 : 0);
	config_save();
}

bool bluetooth_rx_soft_volume(void) {
	pthread_mutex_lock(&lock);
	bool on = g_rx_soft_volume;
	pthread_mutex_unlock(&lock);
	return on;
}

void bluetooth_set_rx_soft_volume(bool on) {
	pthread_mutex_lock(&lock);
	g_rx_soft_volume = on;
	pthread_mutex_unlock(&lock);

	config_set_int("bluetooth", "rx_soft_volume", on ? 1 : 0);
	config_save();

	job_t job = {.type = JOB_RX_VOLUME_MODE};
	post_job(&job);
}

// The player's volume has moved. It is handed to the stream whichever way the
// setting is: synchronised, bluealsa passes it on to the headphones as an AVRCP
// absolute volume; separate, bluealsa attenuates the stream itself and the
// headphones keep their own level.
void bluetooth_notify_volume(int percent) {
	pthread_mutex_lock(&lock);
	bool wanted = g_enabled && g_a2dp_connected;
	if (!wanted) {
		pthread_mutex_unlock(&lock);
		return;
	}
	if (btvolume_available()) {
		g_pending_volume = -1;
		pthread_mutex_unlock(&lock);
		btvolume_notify_local(percent);
		return;
	}
	bool already_queued = g_pending_volume >= 0;
	g_pending_volume = percent;
	pthread_mutex_unlock(&lock);

	// Hand the local change to btvolume immediately too so a user adjustment
	// made during BTV_ADOPT wins over headphone adoption without waiting behind
	// bluetooth.c's job queue.
	btvolume_notify_local(percent);

	// One fallback job in flight is enough: it picks up whatever the latest
	// value is when it runs, so holding the volume key costs one AVRCP write,
	// not one per step.
	if (!already_queued) {
		job_t job = {.type = JOB_VOLUME};
		if (!post_job(&job)) {
			pthread_mutex_lock(&lock);
			if (g_pending_volume == percent) {
				g_pending_volume = -1;
			}
			pthread_mutex_unlock(&lock);
		}
	}
}

bt_op_t bluetooth_take_op_result(char *name_out, int name_size) {
	pthread_mutex_lock(&lock);
	bt_op_t op = g_op;
	if (name_out && name_size > 0) {
		snprintf(name_out, (size_t)name_size, "%s", g_op_name);
	}
	// Every answer that ends an action is handed out once. NEEDS_RECEIVER is
	// one of them: it says the connect cannot happen in TX mode and has been
	// deferred to the receiver, and the page acts on it by opening receiver
	// mode. Leaving it set -- it was the one terminal answer missing here --
	// meant the flag outlived the switch it caused: the Bluetooth page came
	// back after leaving RX, its first poll read the same still-armed answer
	// and opened receiver mode again, so the mode could never be left. BUSY is
	// deliberately not cleared: it marks work still in flight, not an answer.
	if (op == BT_OP_OK || op == BT_OP_PAIRED || op == BT_OP_NEEDS_RECEIVER || op == BT_OP_FAILED) {
		g_op = BT_OP_IDLE;
	}
	pthread_mutex_unlock(&lock);
	return op;
}
