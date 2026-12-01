#include "volumesteprow.h"

#include <stdint.h>

#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/theme.h"
#include "src/system/device/volumestep.h"

static const int steps[] = {1, 5, 10};
static lv_obj_t *pills[3];

static void refresh_pills(void) {
	for (unsigned i = 0; i < 3; i++) {
		settingsrow_pill_active(pills[i], volumestep_get() == steps[i]);
	}
}

static void pick_step(lv_event_t *event) {
	volumestep_set((int)(intptr_t)lv_event_get_user_data(event));
	refresh_pills();
}

void volumesteprow_build(lv_obj_t *parent) {
	lv_obj_t *row;
	settingsrow_pills(parent, "settings_volume_button_step", &row);
	pills[0] = settingsrow_pill_text(row, "1%", 1, pick_step);
	pills[1] = settingsrow_pill_text(row, "5%", 5, pick_step);
	pills[2] = settingsrow_pill_text(row, "10%", 10, pick_step);
	refresh_pills();
	theme_register_refresh(refresh_pills);
}
