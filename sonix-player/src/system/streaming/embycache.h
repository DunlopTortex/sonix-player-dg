#ifndef EMBYCACHE_H
#define EMBYCACHE_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/streaming/emby.h"
#include "src/system/streaming/streamturn.h"

// Emby tracks downloaded to the card and played while they arrive, via
// growfile.c -- the same design as qobuzcache.h and tidalcache.h.
//
// Emby item IDs are arbitrary strings (numeric or UUIDs), so each cached file
// is named by a safe stem derived from the item ID, and the sidecar `<file>.tags`
// stores `emby_id=<item_id>` and `album_id=<album_id>` alongside the track tags.

#define EMBYCACHE_DIR ".local/emby-cache"
#define EMBYCACHE_MAX_BYTES (1024L * 1024L * 1024L)
#define EMBYCACHE_CLEAR_EVERY 10
#define EMBYCACHE_PROTECTED_MAX 64

void embycache_set_root(const char *sd_root);
bool embycache_ready(void);

// Predicted local path for `item_id` and `mime`.
void embycache_path(const char *item_id, const char *mime, char *out, size_t size);

// True if `item_id` has been downloaded in full under `mime`.
bool embycache_has(const char *item_id, const char *mime, char *out, size_t size);

// True if `item_id` has been downloaded in full under any supported extension.
bool embycache_find(const char *item_id, char *out, size_t size);

// Starts downloading `url` for `item_id` into the cache, blocking only for the
// prebuffer (STREAM_PREBUFFER / measured head), then finishing on a background
// thread. Uses the real HTTP Content-Type when present, falling back to `mime`.
bool embycache_start(const char *item_id, const char *url, const char *mime, int duration_secs, char *out,
					 size_t size);

void embycache_wait_idle(void);
void embycache_set_slow_start_cb(void (*cb)(int seconds));
void embycache_abandon_all(void);

// Copies the item id currently downloading into `out` (or writes "" if none)
// and returns whether a download is in progress.
bool embycache_downloading(char *out, size_t size);

void embycache_set_network_wanted(bool wanted);
bool embycache_network_wanted(void);

bool embycache_owns(const char *path);
const char *embycache_dir(void);

// Writes `<path>.tags` sidecar and optional `<stem>.jpg` cover art.
void embycache_write_sidecars(const char *path, const emby_track_t *track, const char *cover_url);

// Reads back `emby_id` or `album_id` from a cached track's sidecar.
bool embycache_item_id(const char *path, char *out, size_t size);
bool embycache_album_id(const char *path, char *out, size_t size);

const char *embycache_last_error(void);

void embycache_note_played(const char *path);
void embycache_set_protected(const char *const *paths, int count);
void embycache_clear_on_exit(void);

long embycache_bytes(void);
void embycache_clear(void);

#endif /* EMBYCACHE_H */
