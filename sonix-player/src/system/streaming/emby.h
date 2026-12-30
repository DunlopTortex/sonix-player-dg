#ifndef EMBY_H
#define EMBY_H

#include <stdbool.h>
#include <stddef.h>

// Emby media server client.
//
// Talks directly to a local (or remote) Emby server over HTTP or HTTPS using
// its REST API: authenticate by username/password, browse Recently added,
// Artists, Albums, Genres, Playlists, Search and Shuffle all, resolve item IDs
// for remote "Play On" casting, and report session capabilities and playback
// state.
//
// Every function that talks to the network blocks. Call them from a worker
// thread, never from the GUI thread -- the same rule as http.h, qobuz.h and
// tidal.h.

#define EMBY_ID_MAX 64
#define EMBY_TITLE_MAX 200
#define EMBY_NAME_MAX 128
#define EMBY_URL_MAX 512
#define EMBY_ADDR_MAX 256
#define EMBY_TOKEN_MAX 256
#define EMBY_CONTAINER_MAX 24

typedef struct {
	char id[EMBY_ID_MAX];
	char title[EMBY_TITLE_MAX];
	char artist[EMBY_NAME_MAX];
	char album[EMBY_TITLE_MAX];
	char album_id[EMBY_ID_MAX];
	char cover[EMBY_URL_MAX];
	char container[EMBY_CONTAINER_MAX]; // e.g. "flac", "mp3", "m4a"
	int duration;						// seconds
	int track_number;
	int disc_number;
	int year;
} emby_track_t;

typedef struct {
	char id[EMBY_ID_MAX];
	char title[EMBY_TITLE_MAX];
	char artist[EMBY_NAME_MAX];
	char cover[EMBY_URL_MAX];
	int year;
	int track_count;
} emby_album_t;

typedef struct {
	char id[EMBY_ID_MAX];
	char name[EMBY_NAME_MAX];
	char image[EMBY_URL_MAX];
	int album_count;
	int song_count;
} emby_artist_t;

typedef struct {
	char id[EMBY_ID_MAX];
	char name[EMBY_NAME_MAX];
} emby_genre_t;

typedef struct {
	char id[EMBY_ID_MAX];
	char name[EMBY_TITLE_MAX];
	int track_count;
} emby_playlist_t;

// ---------------------------------------------------------------------------
// Address normalisation and URL helpers
// ---------------------------------------------------------------------------

// Normalises a typed Emby server address such as "192.168.1.20" or
// "http://nas:8096/emby/" into "http://192.168.1.20:8096".
//
// Blank input writes an empty string and returns true. Invalid URLs return
// false and write a human-readable error message into `err` (if non-NULL).
bool emby_normalize_address(const char *raw, char *out, size_t out_size, char *err, size_t err_size);

// Expected MIME type from an Emby container hint ("flac", "mp3", "m4a", ...).
const char *emby_expected_mime(const char *container);

// Builds the Emby universal audio stream URL for `item_id`.
bool emby_stream_url(const char *item_id, char *out, size_t out_size);

// Builds an HTTP primary cover art URL, or writes "" if `item_id` or `tag` is
// empty. `max_px` adds maxWidth/maxHeight query parameters when > 0.
void emby_art_url_from(const char *base_url, const char *token, const char *item_id, const char *tag, int max_px,
					   char *out, size_t out_size);

// Builds the X-Emby-Authorization (+ optional X-Emby-Token) header lines for
// http_request() / http_stream_open_ex().
void emby_build_auth_headers(char *out, size_t out_size);

// ---------------------------------------------------------------------------
// Session & configuration
// ---------------------------------------------------------------------------

// Reads stored Emby server address, user id, token, device id and remote
// control preference. Call once at startup after config_init().
void emby_init(void);

bool emby_logged_in(void);
const char *emby_address(void);
const char *emby_user_id(void);
const char *emby_display_name(void);
const char *emby_token(void);
const char *emby_device_id(void);
const char *emby_device_name(void);

// Whether Emby "Play On" remote control is enabled (defaults to true, matching
// Orbit). Persisted in [emby] remote_enabled.
bool emby_remote_enabled(void);
void emby_set_remote_enabled(bool enabled);

// Blocks. Normalises `raw_address`, authenticates against
// POST /emby/Users/AuthenticateByName, and persists the resulting token.
// `password` may be empty if the Emby account has no password.
bool emby_login(const char *raw_address, const char *username, const char *password);

// Forgets the saved session token and user id (preserving the device id).
void emby_logout(void);

// Why the last call on this thread failed, ready to display. Empty on success.
const char *emby_last_error(void);

// ---------------------------------------------------------------------------
// Library browsing. All return item count written, or -1 on error. All block.
// ---------------------------------------------------------------------------

int emby_recent_albums(emby_album_t *out, int max);
int emby_artists(int offset, emby_artist_t *out, int max);
int emby_albums(int offset, emby_album_t *out, int max);
int emby_genres(int offset, emby_genre_t *out, int max);
int emby_artist_albums(const char *artist_id, int offset, emby_album_t *out, int max);
int emby_genre_albums(const char *genre_id, int offset, emby_album_t *out, int max);
int emby_playlists(int offset, emby_playlist_t *out, int max);
int emby_album_tracks(const char *album_id, const char *fallback_album_title, const char *fallback_album_cover,
					  int offset, emby_track_t *out, int max);
int emby_playlist_tracks(const char *playlist_id, int offset, emby_track_t *out, int max);
int emby_random_tracks(emby_track_t *out, int max);

int emby_search_tracks(const char *query, int offset, emby_track_t *out, int max);
int emby_search_albums(const char *query, int offset, emby_album_t *out, int max);
int emby_search_artists(const char *query, int offset, emby_artist_t *out, int max);

// ---------------------------------------------------------------------------
// Remote control ("Play On") REST endpoints. All block.
// ---------------------------------------------------------------------------

// Resolves an ordered list of Emby item IDs (audio tracks, albums, playlists,
// artists, genres, or folders) into playable tracks. Returns track count or -1.
int emby_resolve_play_items(const char *const *item_ids, int id_count, emby_track_t *out, int max);

bool emby_report_capabilities(const char *payload_json);
bool emby_report_playing(const char *payload_json);
bool emby_report_progress(const char *payload_json);
bool emby_report_stopped(const char *payload_json);

// ---------------------------------------------------------------------------
// Pure JSON parsers (exposed for unit tests)
// ---------------------------------------------------------------------------

int emby_parse_artists_json(const char *json, const char *base_url, const char *token, emby_artist_t *out, int max);
int emby_parse_albums_json(const char *json, const char *base_url, const char *token, emby_album_t *out, int max);
int emby_parse_genres_json(const char *json, emby_genre_t *out, int max);
int emby_parse_playlists_json(const char *json, emby_playlist_t *out, int max);
int emby_parse_tracks_json(const char *json, const char *base_url, const char *token, const char *fixed_album_id,
						   const char *fixed_album_title, const char *fixed_album_cover, emby_track_t *out, int max);

// JSON-escapes `in` (without surrounding quotes) into `out`.
void emby_json_escape(const char *in, char *out, size_t out_size);

#endif /* EMBY_H */
