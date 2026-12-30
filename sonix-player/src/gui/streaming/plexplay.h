#ifndef PLEXPLAY_H
#define PLEXPLAY_H

#include <stdbool.h>

#include "src/system/streaming/plexlibrary.h"

// Playing Plex tracks: the queue, fetching what comes next, and favourites.
// Every function is for the GUI thread.

void plexplay_init(void);

// Queues the playable tracks among `items` and starts from `index`.
void plexplay_start(const plex_item_t *items, int count, int index);

// The same without opening the player screen. False when nothing was started.
bool plexplay_load(const plex_item_t *items, int count, int index);

// Puts `items` in place of the queue while the current track, items[index], plays on.
bool plexplay_update(const plex_item_t *items, int count, int index);

// The current Plex track, or 0 when something else is loaded.
// `is_waiting`, unless NULL, tells whether it is still being fetched.
long plexplay_current(bool *is_waiting);

// Changes whenever the queue is replaced.
unsigned plexplay_queue_serial(void);

// Plays a track of the current queue. False when it is not in it.
bool plexplay_jump(long track_id);

void plexplay_stop(void);

// Forgets the queue and stops playback when a Plex track is loaded.
void plexplay_reset(void);

bool plexplay_is_favourite(const char *path);

// Flips the favourite of a cached track, on screen at once and then on the server.
void plexplay_toggle_favourite(const char *path);

#endif /* PLEXPLAY_H */
