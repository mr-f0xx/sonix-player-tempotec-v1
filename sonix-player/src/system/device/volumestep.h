#ifndef VOLUMESTEP_H
#define VOLUMESTEP_H

#include <stdbool.h>

// Initialize once after config_init, before input threads start. The input
// thread reads an atomic copy, never the mutable config table.
void volumestep_init(void);
int volumestep_get(void);
// Only 1, 5 and 10 are valid; invalid values are ignored.
bool volumestep_set(int percent);
int volumestep_delta(bool up);

#endif
