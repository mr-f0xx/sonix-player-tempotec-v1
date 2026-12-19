// The renderer-restart policy behind issue #541: dmrd binds its SSDP socket to
// whatever address the interface had when sys_server spawned it, and nothing
// in the player re-initialises it when that address changes. A renderer on a
// stale address is running, answering, and invisible -- which is the reported
// symptom. The sockets and threads are deliberately elsewhere; what matters
// here is when to restart, when to leave it alone, and when to stop trying.
#include <stdio.h>
#include <string.h>

#include "src/system/remote/dlna_watchdog.h"

static int failures;

#define CHECK(cond)                                                                    \
	do {                                                                           \
		if (!(cond)) {                                                         \
			failures++;                                                    \
			printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);         \
		}                                                                      \
	} while (0)

int main(void) {
	dlna_watchdog_t w;
	memset(&w, 0, sizeof(w)); // static storage in the player starts zeroed

	// Never started: nothing to follow, however the address moves.
	dlna_watchdog_reset(&w);
	CHECK(dlna_watchdog_tick(&w, "192.168.1.20") == DLNA_WD_CONTINUE);
	CHECK(dlna_watchdog_tick(&w, "10.0.0.1") == DLNA_WD_CONTINUE);

	// Started on an address, still on it: quiet.
	dlna_watchdog_started(&w, "192.168.1.20");
	CHECK(dlna_watchdog_tick(&w, "192.168.1.20") == DLNA_WD_CONTINUE);

	// Wi-Fi gone: not a restart reason. The page turns the switch off when it
	// sees that, and when the network comes back on the same address the
	// socket dmrd already holds is still valid.
	CHECK(dlna_watchdog_tick(&w, "") == DLNA_WD_CONTINUE);
	CHECK(dlna_watchdog_tick(&w, NULL) == DLNA_WD_CONTINUE);

	// The address moved: restart, and count it.
	CHECK(dlna_watchdog_tick(&w, "192.168.1.31") == DLNA_WD_RESTART);
	CHECK(w.restarts == 1);

	// If the restart never lands -- service_start fails, or the address moves
	// again before it succeeds -- the same change keeps asking, up to the cap.
	CHECK(dlna_watchdog_tick(&w, "192.168.1.31") == DLNA_WD_RESTART);
	CHECK(w.restarts == 2);
	CHECK(dlna_watchdog_tick(&w, "192.168.1.44") == DLNA_WD_RESTART);
	CHECK(w.restarts == 3);

	// Past the cap: give up rather than churn for ever.
	CHECK(dlna_watchdog_tick(&w, "192.168.1.55") == DLNA_WD_GIVE_UP);
	CHECK(w.restarts == 3);
	CHECK(dlna_watchdog_tick(&w, "192.168.1.55") == DLNA_WD_GIVE_UP);

	// A new enable starts the count over; the armed address survives a reset
	// the control thread may issue while the service keeps running.
	dlna_watchdog_reset(&w);
	CHECK(w.restarts == 0);
	CHECK(strcmp(w.started_ip, "192.168.1.20") == 0);
	CHECK(dlna_watchdog_tick(&w, "192.168.1.20") == DLNA_WD_CONTINUE);

	// An empty start address never arms the watchdog at all.
	dlna_watchdog_started(&w, "");
	CHECK(dlna_watchdog_tick(&w, "192.168.1.20") == DLNA_WD_CONTINUE);

	// A silly long address is truncated, not overflowed, and still compares.
	char huge[300];
	memset(huge, '9', sizeof(huge) - 1);
	huge[sizeof(huge) - 1] = '\0';
	dlna_watchdog_started(&w, huge);
	CHECK(strlen(w.started_ip) == DLNA_WATCHDOG_IP_MAX - 1);
	CHECK(dlna_watchdog_tick(&w, w.started_ip) == DLNA_WD_CONTINUE);
	CHECK(dlna_watchdog_tick(&w, "192.168.1.20") == DLNA_WD_RESTART);

	if (failures == 0) {
		printf("dlna_watchdog: all checks passed\n");
		return 0;
	}
	printf("dlna_watchdog: %d check(s) failed\n", failures);
	return 1;
}
