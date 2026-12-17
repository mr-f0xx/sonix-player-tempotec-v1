#ifndef CPUPOWER_H
#define CPUPOWER_H

#include <stdbool.h>

// Minimal stub for cpupower support used by YouTube Music streaming.
// The full implementation provides CPU frequency scaling and cooperative
// yielding for background worker threads. This stub provides no-op versions
// so the code compiles and functions correctly without power management.

static inline void cpupower_yield_if_stressed(void) { /* no-op */ }
static inline bool cpupower_is_stressed(void) { return false; }

#endif /* CPUPOWER_H */
