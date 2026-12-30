#ifndef EMBYPAGE_H
#define EMBYPAGE_H

#include <stdbool.h>

#include "src/gui/shell/gui.h"

#include "lvgl/lvgl.h"

// The Emby pages: home menu, sign-in, settings, search and the reusable
// browsable list (Recently added, Artists, Albums, Genres, Playlists, Tracks).
void embypage_init(gui_config_t *cfg);

// The main page, for the streaming grid.
extern lv_obj_t *emby_screen;

// Opens the track list of an Emby album from outside: the player's "Show album"
// when what is playing came from Emby.
bool embypage_open_album(const char *album_id, const char *title);

// The list page, for callers that need to know where back leads.
extern lv_obj_t *emby_list_screen;

#endif /* EMBYPAGE_H */
