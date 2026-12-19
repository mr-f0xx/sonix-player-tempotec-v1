#ifndef DLNA_WATCHDOG_H
#define DLNA_WATCHDOG_H

#include <stdbool.h>
#include <stddef.h>

// Whether the renderer should be restarted because the network moved under it.
//
// dmrd picks the address for its SSDP socket once, at the moment sys_server
// spawns it, from whatever the interface has at that instant, and never
// re-reads it. A renewed lease or a reconnect that returns a different address
// therefore leaves a renderer that is running and answering while every
// response it sends carries a host the phone cannot reach: the device is on
// the network, and simply not in anyone's list. Nothing else in the player
// re-initialises it -- the page's own auto-off only runs while the page is
// open -- so this is the one place that notices.
//
// The decision is kept apart from the sockets and threads around it because
// the interesting part is the policy: when to restart, and when to stop
// trying.

#define DLNA_WATCHDOG_IP_MAX 48

// How many address changes to follow automatically before concluding the
// renderer cannot keep up with this network and reporting the failure instead
// of churning for ever.
#define DLNA_WATCHDOG_RESTARTS_MAX 3

typedef struct {
	char started_ip[DLNA_WATCHDOG_IP_MAX]; // the address dmrd was started on
	int restarts;			       // restarts taken since the switch went on
} dlna_watchdog_t;

typedef enum {
	DLNA_WD_CONTINUE = 0, // the address is unchanged; nothing to do
	DLNA_WD_RESTART,      // the address moved; start the renderer again
	DLNA_WD_GIVE_UP,      // it moved too often; report the failure
} dlna_watchdog_action;

// Called when the switch goes on or off: the count of restarts is per enable,
// not for the lifetime of the process.
void dlna_watchdog_reset(dlna_watchdog_t *w);

// Called after a successful start, with the address the renderer now has.
// An empty address leaves the watchdog unarmed rather than restarting over a
// network that is not there yet -- that case belongs to the page, which turns
// the switch off when Wi-Fi goes away.
void dlna_watchdog_started(dlna_watchdog_t *w, const char *ip);

// Called about once a second while the renderer is up, with the address the
// interface has now. An empty address is never a reason to restart: with no
// network there is nothing to follow, and when it returns with the same
// address the socket dmrd holds is still valid.
dlna_watchdog_action dlna_watchdog_tick(dlna_watchdog_t *w, const char *current_ip);

#endif // DLNA_WATCHDOG_H
