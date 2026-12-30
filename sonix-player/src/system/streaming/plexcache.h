#ifndef PLEXCACHE_H
#define PLEXCACHE_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/plexlibrary.h"

// Plex tracks downloaded to the card and played like any other file.
//
// A track is stored as "<rating key>.<extension>", with its tags in
// "<file>.tags", its cover in "<rating key>.jpg" and, until it is complete, an
// empty "<file>.partial" marker. The folder is emptied at shutdown.

#define PLEXCACHE_DIR ".local/plex-cache"
#define PLEXCACHE_MAX_BYTES (1024LL * 1024LL * 1024LL)
#define PLEXCACHE_PROTECTED_MAX 64

// Sets the card root. NULL or empty disables the cache.
void plexcache_set_root(const char *sd_root);
bool plexcache_ready(void);
const char *plexcache_dir(void);

void plexcache_path(const plex_item_t *track, char *out, size_t size);
bool plexcache_owns(const char *path);

// The rating key a cached path stands for, or 0.
long plexcache_track_id(const char *path);

// The rating key of the album a cached track belongs to, or 0.
long plexcache_album_id(const char *path);

// True when the whole file has arrived.
bool plexcache_complete(const char *path);

// True when the file is complete, or has buffered enough of a format that plays while it grows.
bool plexcache_playable(const char *path);

// Downloads the track and returns once it can be played, leaving the rest to a
// background thread. Blocks. On false, plexcache_last_error() says why.
bool plexcache_start(const plex_item_t *track);
const char *plexcache_last_error(void);

void plexcache_write_tags(const plex_item_t *track);

// Downloads the track's cover next to it. True when a new cover was written. Blocks.
bool plexcache_write_cover(const plex_item_t *track);

// The track being downloaded, or 0.
long plexcache_downloading_id(void);
void plexcache_abandon_all(void);

// Whether playback is waiting for the network.
void plexcache_set_network_wanted(bool wanted);
bool plexcache_network_wanted(void);

// Called from the download thread with the expected wait before playback, in seconds.
void plexcache_set_slow_start_cb(void (*cb)(int seconds));

// The tracks the size limit must not remove.
void plexcache_set_protected(const char *const *paths, int count);

void plexcache_clear(void);
void plexcache_clear_on_exit(void);

#endif /* PLEXCACHE_H */
