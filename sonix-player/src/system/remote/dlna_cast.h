#ifndef DLNA_CAST_H
#define DLNA_CAST_H

#include <stdbool.h>
#include <stddef.h>

#define DLNA_CAST_MAX_TARGETS 8
#define DLNA_CAST_NAME_MAX 96
#define DLNA_CAST_URL_MAX 1024
#define DLNA_CAST_CONTROL_MAX 1024

typedef struct {
	char name[DLNA_CAST_NAME_MAX];
} dlna_cast_target_t;

// A renderer as discovery recorded it: where it lives, what to call, and in
// which service's name to call it.
typedef struct {
	char name[DLNA_CAST_NAME_MAX];
	char location[DLNA_CAST_URL_MAX];
	char control_url[DLNA_CAST_CONTROL_MAX];
	char service_type[160];
	// ConnectionManager is optional, and it is the only place a renderer says
	// which mime types it accepts -- see choose_mime().
	char manager_url[DLNA_CAST_CONTROL_MAX];
	char manager_type[160];
} dlna_cast_renderer_t;

// Parses a device description -- the body fetched from a LOCATION -- into a
// renderer record. The MediaRenderer does not have to be the root device:
// every HEOS product and most AV receivers answer the search with a
// vendor-rooted description and carry the renderer inside <deviceList>
// (issue #583), so the element whose deviceType names a MediaRenderer is
// found wherever it sits, and its friendlyName and serviceList are the ones
// taken. Exposed for tests; discovery itself is dlna_cast_scan().
bool dlna_cast_parse_description(const char *xml, const char *location, dlna_cast_renderer_t *out);

// UPnP control-point side of DLNA. Kept separate from dlna.c, which remains
// the original receiver implementation.
void dlna_cast_scan(void);
bool dlna_cast_scan_running(void);
int dlna_cast_targets(dlna_cast_target_t *out, int max);
int dlna_cast_selected(void);
void dlna_cast_select(int index);

// Starts sending the given local file to the selected renderer. Network work
// happens on a worker thread; the caller may be the UI thread.
bool dlna_cast_play(const char *path);
void dlna_cast_stop(void);
void dlna_cast_status(char *out, size_t size);

#endif
