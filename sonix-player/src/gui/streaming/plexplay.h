#ifndef PLEXPLAY_H
#define PLEXPLAY_H

#include <stdbool.h>

#include "src/system/streaming/plexlibrary.h"

// Playing Plex tracks: the queue, fetching what comes next, and favourites.
// Every function is for the GUI thread.

void plexplay_init(void);

// Queues the playable tracks among `items` and starts from `index`.
void plexplay_start(const plex_item_t *items, int count, int index);

// Forgets the queue and stops playback when a Plex track is loaded.
void plexplay_reset(void);

bool plexplay_is_favourite(const char *path);

// Flips the favourite of a cached track, on screen at once and then on the server.
void plexplay_toggle_favourite(const char *path);

#endif /* PLEXPLAY_H */
