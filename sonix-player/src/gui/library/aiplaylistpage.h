#ifndef AIPLAYLISTPAGE_H
#define AIPLAYLISTPAGE_H

#include "lvgl/lvgl.h"
#include "src/gui/shell/gui.h"

extern lv_obj_t *aiplaylistpage_screen;

void aiplaylistpage_init(gui_config_t *cfg);
void aiplaylistpage_open(void);

#endif /* AIPLAYLISTPAGE_H */
