#ifndef POWERSOUNDFILEPAGE_H
#define POWERSOUNDFILEPAGE_H

#include "src/gui/shell/gui.h"
#include "src/system/audio/powersound.h"

extern lv_obj_t *powersoundfilepage_screen;
void powersoundfilepage_init(gui_config_t *cfg);
void powersoundfilepage_open(powersound_event_t event);

#endif
