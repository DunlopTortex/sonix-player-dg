#ifndef PLEXLIST_H
#define PLEXLIST_H

#include <stdbool.h>

#include "src/gui/shell/gui.h"
#include "src/system/streaming/plexlibrary.h"

#include "lvgl/lvgl.h"

// The Plex list page shared by artists, albums, playlists, tracks and search results.

extern lv_obj_t *plex_list_screen;

typedef enum {
	PLEX_VIEW_ARTISTS = 0,
	PLEX_VIEW_ALBUMS,
	PLEX_VIEW_RECENT,
	PLEX_VIEW_PLAYLISTS,
	PLEX_VIEW_LETTER,
	PLEX_VIEW_CHILDREN,
	PLEX_VIEW_PLAYLIST,
	PLEX_VIEW_SEARCH,
} plex_view_kind_t;

void plexlist_init(gui_config_t *cfg);

// Opens one of the views that need no further argument. `title` is already translated.
void plexlist_open(plex_view_kind_t kind, const char *title);

// Opens an album's tracks from the player, which the back button returns to. False when not signed in or `id` is 0.
bool plexlist_open_album(long id, const char *title);

// Lists the library items of `kind` whose title contains `query`.
void plexlist_search(plex_item_kind_t kind, const char *query);

#endif /* PLEXLIST_H */
