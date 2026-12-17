/* The device-state store the playback paths poke: the album grid's play
 * menus ask for a normalization refresh, and the fixture has no playback
 * running, so the answer is nothing to do. */
#include <stddef.h>

void device_state_refresh_normalization(void) {}
