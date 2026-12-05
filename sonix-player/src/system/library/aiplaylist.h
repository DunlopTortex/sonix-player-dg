#ifndef AIPLAYLIST_H
#define AIPLAYLIST_H

#include <stdbool.h>
#include <stddef.h>

// Client for AI Playlist Server (sync local library, generate playlists, and
// download playlists saved on the server directly into Sonix playlists).
//
// All network functions block and MUST be called from a worker thread, never
// from the LVGL GUI thread.

#define AIPLAYLIST_URL_MAX 256
#define AIPLAYLIST_DEVICE_ID_MAX 64
#define AIPLAYLIST_ACCESS_KEY_MAX 128
#define AIPLAYLIST_NAME_MAX 200
#define AIPLAYLIST_DESC_MAX 256
#define AIPLAYLIST_ERR_MAX 192
#define AIPLAYLIST_REMOTE_MAX 32

typedef struct {
	int id;
	char name[AIPLAYLIST_NAME_MAX + 1];
	char description[AIPLAYLIST_DESC_MAX];
	int track_count;
	int duration_seconds;
} aiplaylist_remote_t;

typedef struct {
	bool configured;
	bool has_access_key;
	int last_sync_count;
	int last_sync_new;
	long last_sync_time;
	char last_error[AIPLAYLIST_ERR_MAX];
} aiplaylist_status_t;

// Persisted settings ([ai_playlist] in device_config.ini).
void aiplaylist_get_server_url(char *out, size_t size);
bool aiplaylist_set_server_url(const char *url);

void aiplaylist_get_device_id(char *out, size_t size);
bool aiplaylist_set_device_id(const char *device_id);

void aiplaylist_get_access_key(char *out, size_t size);
bool aiplaylist_set_access_key(const char *access_key);

bool aiplaylist_is_configured(void);

// For other clients of the same server (sharedmusic.c): the "X-Access-Key"
// header line, or NULL when no key is set; a URL on the server, either
// "<server><path>" or, with per_device, "<server>/api/devices/<id><path>"
// (false when no server is set or it does not fit); and the reason a request
// failed, taken from the server's {"error": ...} body when it sent one.
const char *aiplaylist_auth_header(char *buf, size_t size);
bool aiplaylist_server_url_for(const char *path, bool per_device, char *out, size_t size);
void aiplaylist_describe_http_error(char *out, size_t size, int status, const char *resp, const char *fallback);
void aiplaylist_get_status(aiplaylist_status_t *out);

// Syncs all indexed tracks in MEDIA_TABLE to POST /api/devices/sync.
bool aiplaylist_sync(int *synced_out, int *new_out, char *err_out, size_t err_size);

// Requests a new playlist via POST /api/devices/{deviceId}/playlists, saves it
// into Sonix's native playlist database, and writes an .m3u backup on the card.
// Pass song_count > 0 OR target_minutes > 0 (not both). If the server answers
// 404 (device not yet synced), syncs automatically and retries once.
bool aiplaylist_generate(const char *description, const char *name_opt, int song_count, int target_minutes,
						 char *saved_name_out, size_t saved_name_size, int *matched_out, char *err_out,
						 size_t err_size);

// Lists playlists saved on the server for this device via
// GET /api/devices/{deviceId}/playlists. Returns >= 0 on success, -1 on error.
int aiplaylist_list_remote(aiplaylist_remote_t *out, int max_items, char *err_out, size_t err_size);

// Downloads a saved playlist by server ID from
// GET /api/devices/{deviceId}/playlists and saves it into Sonix's native
// playlist database + .m3u backup.
bool aiplaylist_download_remote(int playlist_id, char *saved_name_out, size_t saved_name_size, int *matched_out,
								char *err_out, size_t err_size);

#endif /* AIPLAYLIST_H */
