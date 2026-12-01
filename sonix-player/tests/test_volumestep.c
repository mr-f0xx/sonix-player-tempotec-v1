#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/device/volumestep.h"

int main(void) {
	char path[] = "/tmp/sonix-volumestep-XXXXXX";
	int fd = mkstemp(path);
	assert(fd >= 0);
	close(fd);
	assert(config_init(path));
	volumestep_init();
	assert(volumestep_get() == 1);
	const int steps[] = {1, 5, 10};
	for (unsigned i = 0; i < 3; i++) {
		assert(volumestep_set(steps[i]));
		assert(volumestep_delta(true) == steps[i]);
		assert(volumestep_delta(false) == -steps[i]);
		assert(config_init(path));
		volumestep_init();
		assert(volumestep_get() == steps[i]);
	}
	assert(!volumestep_set(0) && !volumestep_set(3) && !volumestep_set(100));
	assert(volumestep_get() == 10);
	config_set_int("other", "volume_button_step", -5);
	volumestep_init();
	assert(volumestep_get() == 1);
	unlink(path);
	puts("PASS volume button step defaults, persistence, directions and validation");
	return 0;
}
