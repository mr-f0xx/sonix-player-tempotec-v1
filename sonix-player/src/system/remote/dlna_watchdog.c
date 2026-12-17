#include "dlna_watchdog.h"

#include <stdio.h>
#include <string.h>

void dlna_watchdog_reset(dlna_watchdog_t *w) {
	if (!w) {
		return;
	}
	// Only the count: the address the renderer currently runs on stays, so a
	// switch movement that the control thread coalesces away -- off and on
	// again before it woke -- leaves the watchdog armed over the service that
	// never actually stopped.
	w->restarts = 0;
}

void dlna_watchdog_started(dlna_watchdog_t *w, const char *ip) {
	if (!w) {
		return;
	}
	snprintf(w->started_ip, sizeof(w->started_ip), "%s", ip ? ip : "");
}

dlna_watchdog_action dlna_watchdog_tick(dlna_watchdog_t *w, const char *current_ip) {
	if (!w || w->started_ip[0] == '\0') {
		return DLNA_WD_CONTINUE; // never armed: no successful start to follow
	}
	if (!current_ip || current_ip[0] == '\0') {
		return DLNA_WD_CONTINUE; // the network is gone; the page owns that case
	}
	if (strcmp(w->started_ip, current_ip) == 0) {
		return DLNA_WD_CONTINUE;
	}
	if (w->restarts >= DLNA_WATCHDOG_RESTARTS_MAX) {
		return DLNA_WD_GIVE_UP;
	}
	w->restarts++;
	return DLNA_WD_RESTART;
}
