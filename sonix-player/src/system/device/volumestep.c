#include "volumestep.h"

#include <stdatomic.h>

#include "src/system/core/config.h"

static atomic_int button_step = 1;

static bool valid_step(long value) { return value == 1 || value == 5 || value == 10; }

void volumestep_init(void) {
	long saved = config_get_int("other", "volume_button_step", 1);
	atomic_store(&button_step, valid_step(saved) ? (int)saved : 1);
}

int volumestep_get(void) { return atomic_load(&button_step); }

bool volumestep_set(int percent) {
	if (!valid_step(percent)) return false;
	config_set_int("other", "volume_button_step", percent);
	config_save();
	atomic_store(&button_step, percent);
	return true;
}

int volumestep_delta(bool up) {
	int step = volumestep_get();
	return up ? step : -step;
}
