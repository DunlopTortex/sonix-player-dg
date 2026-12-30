#ifndef PLEXPAGE_H
#define PLEXPAGE_H

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// The Plex home and settings pages.

extern lv_obj_t *plex_screen;

void plexpage_init(gui_config_t *cfg);

#endif /* PLEXPAGE_H */
