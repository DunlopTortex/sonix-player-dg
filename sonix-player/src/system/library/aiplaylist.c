#include "aiplaylist.h"

#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/device/sysinfo.h"
#include "src/system/library/library.h"
#include "src/system/library/playlists.h"
#include "src/system/net/http.h"

#define CONFIG_SECTION "ai_playlist"
#define SYNC_BODY_LIMIT (12u * 1024u * 1024u)
#define RESP_BODY_LIMIT (2u * 1024u * 1024u)
#define SYNC_TIMEOUT_SECS 60
#define GENERATE_TIMEOUT_SECS 120
#define LIST_TIMEOUT_SECS 25

static pthread_mutex_t status_lock = PTHREAD_MUTEX_INITIALIZER;
static int last_sync_count;
static int last_sync_new;
static long last_sync_time;
static char last_error[AIPLAYLIST_ERR_MAX];

static void set_error(char *err_out, size_t err_size, const char *msg) {
	const char *text = (msg && msg[0]) ? msg : "Request failed";
	pthread_mutex_lock(&status_lock);
	snprintf(last_error, sizeof(last_error), "%s", text);
	pthread_mutex_unlock(&status_lock);
	if (err_out && err_size > 0) {
		snprintf(err_out, err_size, "%s", text);
	}
}

static void clear_error(void) {
	pthread_mutex_lock(&status_lock);
	last_error[0] = '\0';
	pthread_mutex_unlock(&status_lock);
}

static void format_http_error(char *out, size_t size, int status, const char *resp, const char *fallback) {
	if (resp && resp[0]) {
		json_doc_t doc;
		if (json_parse(resp, &doc)) {
			char api_err[AIPLAYLIST_ERR_MAX] = "";
			int root = json_root(&doc);
			if (json_obj_str(&doc, root, "error", api_err, sizeof(api_err)) && api_err[0]) {
				json_free(&doc);
				snprintf(out, size, "%s", api_err);
				return;
			}
			json_free(&doc);
		}
		snprintf(out, size, "HTTP %d: %.150s", status, resp);
		return;
	}
	if (http_last_error() && http_last_error()[0]) {
		snprintf(out, size, "%s", http_last_error());
		return;
	}
	snprintf(out, size, "%s (HTTP %d)", fallback, status);
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

static void default_device_id(char *out, size_t size) {
	const sysinfo_model_t *m = sysinfo_model();
	if (m && m->update_stem && m->update_stem[0]) {
		snprintf(out, size, "hiby-%s", m->update_stem);
	} else {
		snprintf(out, size, "hiby-r1");
	}
}

void aiplaylist_get_server_url(char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	const char *saved = config_get(CONFIG_SECTION, "server_url", "");
	snprintf(out, size, "%s", saved ? saved : "");
}

bool aiplaylist_set_server_url(const char *url) {
	if (!url) {
		config_set(CONFIG_SECTION, "server_url", "");
		return config_save();
	}

	while (*url && isspace((unsigned char)*url)) {
		url++;
	}
	char cleaned[AIPLAYLIST_URL_MAX];
	size_t len = strlen(url);
	while (len > 0 && (isspace((unsigned char)url[len - 1]) || url[len - 1] == '/')) {
		len--;
	}
	if (len == 0) {
		config_set(CONFIG_SECTION, "server_url", "");
		return config_save();
	}

	bool has_scheme = (len >= 7 && strncasecmp(url, "http://", 7) == 0) ||
					  (len >= 8 && strncasecmp(url, "https://", 8) == 0);
	if (has_scheme) {
		if (len >= sizeof(cleaned)) {
			len = sizeof(cleaned) - 1;
		}
		memcpy(cleaned, url, len);
		cleaned[len] = '\0';
	} else {
		snprintf(cleaned, sizeof(cleaned), "http://%.*s", (int)len, url);
	}

	config_set(CONFIG_SECTION, "server_url", cleaned);
	return config_save();
}

void aiplaylist_get_device_id(char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	const char *saved = config_get(CONFIG_SECTION, "device_id", "");
	if (saved && saved[0]) {
		snprintf(out, size, "%s", saved);
	} else {
		default_device_id(out, size);
	}
}

bool aiplaylist_set_device_id(const char *device_id) {
	char cleaned[AIPLAYLIST_DEVICE_ID_MAX];
	cleaned[0] = '\0';
	if (device_id) {
		while (*device_id && isspace((unsigned char)*device_id)) {
			device_id++;
		}
		size_t len = strlen(device_id);
		while (len > 0 && isspace((unsigned char)device_id[len - 1])) {
			len--;
		}
		if (len >= sizeof(cleaned)) {
			len = sizeof(cleaned) - 1;
		}
		memcpy(cleaned, device_id, len);
		cleaned[len] = '\0';
	}
	if (!cleaned[0]) {
		default_device_id(cleaned, sizeof(cleaned));
	}
	config_set(CONFIG_SECTION, "device_id", cleaned);
	return config_save();
}

void aiplaylist_get_access_key(char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	const char *saved = config_get(CONFIG_SECTION, "access_key", "");
	snprintf(out, size, "%s", saved ? saved : "");
}

bool aiplaylist_set_access_key(const char *access_key) {
	char cleaned[AIPLAYLIST_ACCESS_KEY_MAX];
	cleaned[0] = '\0';
	if (access_key) {
		while (*access_key && isspace((unsigned char)*access_key)) {
			access_key++;
		}
		size_t len = strlen(access_key);
		while (len > 0 && isspace((unsigned char)access_key[len - 1])) {
			len--;
		}
		if (len >= sizeof(cleaned)) {
			len = sizeof(cleaned) - 1;
		}
		memcpy(cleaned, access_key, len);
		cleaned[len] = '\0';
	}
	config_set(CONFIG_SECTION, "access_key", cleaned);
	return config_save();
}

static const char *build_auth_header(char *buf, size_t size) {
	char key[AIPLAYLIST_ACCESS_KEY_MAX];
	aiplaylist_get_access_key(key, sizeof(key));
	if (!key[0]) {
		return NULL;
	}
	snprintf(buf, size, "X-Access-Key: %s\r\n", key);
	return buf;
}

const char *aiplaylist_auth_header(char *buf, size_t size) { return build_auth_header(buf, size); }

bool aiplaylist_is_configured(void) {
	char url[AIPLAYLIST_URL_MAX];
	aiplaylist_get_server_url(url, sizeof(url));
	return url[0] != '\0';
}

void aiplaylist_get_status(aiplaylist_status_t *out) {
	if (!out) {
		return;
	}
	memset(out, 0, sizeof(*out));
	out->configured = aiplaylist_is_configured();
	char key[AIPLAYLIST_ACCESS_KEY_MAX];
	aiplaylist_get_access_key(key, sizeof(key));
	out->has_access_key = key[0] != '\0';

	pthread_mutex_lock(&status_lock);
	out->last_sync_count = last_sync_count;
	out->last_sync_new = last_sync_new;
	out->last_sync_time = last_sync_time;
	snprintf(out->last_error, sizeof(out->last_error), "%s", last_error);
	pthread_mutex_unlock(&status_lock);
}

// ---------------------------------------------------------------------------
// Dynamic JSON string builder
// ---------------------------------------------------------------------------

typedef struct {
	char *data;
	size_t used;
	size_t cap;
	size_t limit;
	bool failed;
} strbuf_t;

static bool sb_reserve(strbuf_t *sb, size_t extra) {
	if (sb->failed) {
		return false;
	}
	if (sb->used + extra + 1 <= sb->cap) {
		return true;
	}
	size_t next = sb->cap ? sb->cap * 2 : 4096;
	while (next < sb->used + extra + 1) {
		next *= 2;
	}
	if (sb->limit && next > sb->limit) {
		if (sb->used + extra + 1 > sb->limit) {
			sb->failed = true;
			return false;
		}
		next = sb->limit;
	}
	char *grown = realloc(sb->data, next);
	if (!grown) {
		sb->failed = true;
		return false;
	}
	sb->data = grown;
	sb->cap = next;
	return true;
}

static void sb_append_mem(strbuf_t *sb, const char *s, size_t len) {
	if (!len || !sb_reserve(sb, len)) {
		return;
	}
	memcpy(sb->data + sb->used, s, len);
	sb->used += len;
	sb->data[sb->used] = '\0';
}

static void sb_append(strbuf_t *sb, const char *s) {
	if (s) {
		sb_append_mem(sb, s, strlen(s));
	}
}

static void sb_append_json_str(strbuf_t *sb, const char *s) {
	sb_append_mem(sb, "\"", 1);
	if (s) {
		for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
			unsigned char c = *p;
			switch (c) {
			case '"':
				sb_append_mem(sb, "\\\"", 2);
				break;
			case '\\':
				sb_append_mem(sb, "\\\\", 2);
				break;
			case '\b':
				sb_append_mem(sb, "\\b", 2);
				break;
			case '\f':
				sb_append_mem(sb, "\\f", 2);
				break;
			case '\n':
				sb_append_mem(sb, "\\n", 2);
				break;
			case '\r':
				sb_append_mem(sb, "\\r", 2);
				break;
			case '\t':
				sb_append_mem(sb, "\\t", 2);
				break;
			default:
				if (c < 0x20) {
					char esc[8];
					snprintf(esc, sizeof(esc), "\\u%04x", c);
					sb_append_mem(sb, esc, 6);
				} else {
					sb_append_mem(sb, (const char *)p, 1);
				}
				break;
			}
		}
	}
	sb_append_mem(sb, "\"", 1);
}

static void sb_free(strbuf_t *sb) {
	free(sb->data);
	sb->data = NULL;
	sb->used = 0;
	sb->cap = 0;
}

static void url_encode(const char *src, char *out, size_t out_size) {
	static const char HEX[] = "0123456789ABCDEF";
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)src; *p && o + 1 < out_size; p++) {
		unsigned char c = *p;
		if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
			out[o++] = (char)c;
		} else if (o + 3 < out_size) {
			out[o++] = '%';
			out[o++] = HEX[(c >> 4) & 0xF];
			out[o++] = HEX[c & 0xF];
		} else {
			break;
		}
	}
	if (out_size > 0) {
		out[o] = '\0';
	}
}

bool aiplaylist_server_url_for(const char *path, bool per_device, char *out, size_t size) {
	char base_url[AIPLAYLIST_URL_MAX];
	aiplaylist_get_server_url(base_url, sizeof(base_url));
	if (!base_url[0] || !out || size == 0) {
		return false;
	}
	int n;
	if (per_device) {
		char device_id[AIPLAYLIST_DEVICE_ID_MAX];
		char encoded_id[AIPLAYLIST_DEVICE_ID_MAX * 3];
		aiplaylist_get_device_id(device_id, sizeof(device_id));
		url_encode(device_id, encoded_id, sizeof(encoded_id));
		n = snprintf(out, size, "%s/api/devices/%s%s", base_url, encoded_id, path ? path : "");
	} else {
		n = snprintf(out, size, "%s%s", base_url, path ? path : "");
	}
	return n > 0 && (size_t)n < size;
}

void aiplaylist_describe_http_error(char *out, size_t size, int status, const char *resp, const char *fallback) {
	format_http_error(out, size, status, resp, fallback);
}

// ---------------------------------------------------------------------------
// Sync local library -> POST /api/devices/sync
// ---------------------------------------------------------------------------

typedef struct {
	strbuf_t sb;
	int count;
} sync_build_t;

static bool sync_track_cb(const char *path, const char *title, const char *artist, const char *album,
						  long duration_seconds, void *user) {
	sync_build_t *ctx = user;
	if (ctx->sb.failed) {
		return false;
	}
	if (ctx->count > 0) {
		sb_append_mem(&ctx->sb, ",", 1);
	}
	sb_append(&ctx->sb, "{\"title\":");
	sb_append_json_str(&ctx->sb, (title && title[0]) ? title : "Unknown");
	sb_append(&ctx->sb, ",\"artist\":");
	sb_append_json_str(&ctx->sb, (artist && artist[0]) ? artist : "Unknown Artist");
	if (album && album[0]) {
		sb_append(&ctx->sb, ",\"album\":");
		sb_append_json_str(&ctx->sb, album);
	}
	char num[48];
	snprintf(num, sizeof(num), ",\"durationSeconds\":%ld,\"clientTrackId\":",
			 duration_seconds > 0 ? duration_seconds : 0);
	sb_append(&ctx->sb, num);
	sb_append_json_str(&ctx->sb, path);
	sb_append_mem(&ctx->sb, "}", 1);

	if (ctx->sb.failed) {
		return false;
	}
	ctx->count++;
	return true;
}

bool aiplaylist_sync(int *synced_out, int *new_out, char *err_out, size_t err_size) {
	char base_url[AIPLAYLIST_URL_MAX];
	char device_id[AIPLAYLIST_DEVICE_ID_MAX];
	aiplaylist_get_server_url(base_url, sizeof(base_url));
	aiplaylist_get_device_id(device_id, sizeof(device_id));

	if (!base_url[0]) {
		set_error(err_out, err_size, "Server URL not configured");
		return false;
	}
	if (!library_is_open() || library_track_count() <= 0) {
		set_error(err_out, err_size, "Scan your music library first");
		return false;
	}

	sync_build_t build = {.sb = {.limit = SYNC_BODY_LIMIT}};
	sb_append(&build.sb, "{\"deviceId\":");
	sb_append_json_str(&build.sb, device_id);
	sb_append(&build.sb, ",\"songs\":[");
	library_for_each_track_sync(sync_track_cb, &build);
	sb_append(&build.sb, "]}");

	if (build.sb.failed || !build.sb.data) {
		sb_free(&build.sb);
		set_error(err_out, err_size, "Out of memory building sync payload");
		return false;
	}

	char endpoint[AIPLAYLIST_URL_MAX + 32];
	snprintf(endpoint, sizeof(endpoint), "%s/api/devices/sync", base_url);

	char auth_hdr[AIPLAYLIST_ACCESS_KEY_MAX + 32];
	http_req_t req = {
		.method = "POST",
		.extra_headers = build_auth_header(auth_hdr, sizeof(auth_hdr)),
		.body = build.sb.data,
		.body_len = build.sb.used,
		.content_type = "application/json",
		.want_error_body = true,
	};

	char *resp = NULL;
	int status = 0;
	bool ok = http_request(endpoint, &req, &resp, NULL, RESP_BODY_LIMIT, SYNC_TIMEOUT_SECS, &status);
	sb_free(&build.sb);

	if (!ok || status < 200 || status >= 300) {
		char msg[AIPLAYLIST_ERR_MAX];
		format_http_error(msg, sizeof(msg), status, resp, "Sync failed");
		free(resp);
		set_error(err_out, err_size, msg);
		return false;
	}

	int total_synced = build.count;
	int newly_discovered = 0;
	json_doc_t doc;
	if (resp && json_parse(resp, &doc)) {
		int root = json_root(&doc);
		total_synced = (int)json_obj_long(&doc, root, "totalDeviceSongs", total_synced);
		newly_discovered = (int)json_obj_long(&doc, root, "newUniqueSongsDiscovered", 0);
		json_free(&doc);
	}
	free(resp);

	clear_error();
	pthread_mutex_lock(&status_lock);
	last_sync_count = total_synced;
	last_sync_new = newly_discovered;
	last_sync_time = (long)time(NULL);
	pthread_mutex_unlock(&status_lock);

	if (synced_out) {
		*synced_out = total_synced;
	}
	if (new_out) {
		*new_out = newly_discovered;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Saving a downloaded JSON playlist object into Sonix's native playlist DB
// ---------------------------------------------------------------------------

static void sanitize_playlist_name(const char *raw, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	const char *src = raw ? raw : "";
	while (*src && (isspace((unsigned char)*src) || *src == '.')) {
		src++;
	}

	size_t o = 0;
	size_t cap = size - 1;
	if (cap > 64) {
		cap = 64;
	}
	bool prev_space = false;
	for (const char *p = src; *p && o < cap; p++) {
		unsigned char c = (unsigned char)*p;
		if (c < 0x20 || strchr("/\\:*?\"<>|", c) != NULL) {
			if (!prev_space && o > 0) {
				out[o++] = ' ';
				prev_space = true;
			}
			continue;
		}
		if (isspace(c)) {
			if (!prev_space && o > 0) {
				out[o++] = ' ';
				prev_space = true;
			}
			continue;
		}
		out[o++] = (char)c;
		prev_space = false;
	}
	while (o > 0 && (out[o - 1] == ' ' || out[o - 1] == '.')) {
		o--;
	}
	out[o] = '\0';
	if (!out[0]) {
		snprintf(out, size, "AI Playlist");
	}
}

static void choose_unique_playlist_name(const char *desired, char *out, size_t size) {
	char base[AIPLAYLIST_NAME_MAX + 1];
	sanitize_playlist_name(desired, base, sizeof(base));
	if (!playlists_exists(base)) {
		snprintf(out, size, "%s", base);
		return;
	}
	for (int n = 2; n < 1000; n++) {
		char candidate[AIPLAYLIST_NAME_MAX + 1];
		snprintf(candidate, sizeof(candidate), "%s (%d)", base, n);
		if (!playlists_exists(candidate)) {
			snprintf(out, size, "%s", candidate);
			return;
		}
	}
	snprintf(out, size, "%s", base);
}

static bool save_tracks_from_obj(const json_doc_t *doc, int obj, const char *preferred_name, char *saved_name_out,
								 size_t saved_name_size, int *matched_out, char *err_out, size_t err_size) {
	int tracks_arr = json_get(doc, obj, "tracks");
	if (tracks_arr < 0 || doc->toks[tracks_arr].type != JSON_ARRAY) {
		set_error(err_out, err_size, "Server response contained no tracks");
		return false;
	}

	int count = json_len(doc, tracks_arr);
	if (count <= 0) {
		set_error(err_out, err_size, "Playlist has no tracks");
		return false;
	}

	char raw_name[AIPLAYLIST_NAME_MAX + 1];
	raw_name[0] = '\0';
	if (preferred_name && preferred_name[0]) {
		snprintf(raw_name, sizeof(raw_name), "%s", preferred_name);
	} else if ((!json_obj_str(doc, obj, "prompt", raw_name, sizeof(raw_name)) || !raw_name[0]) &&
			   (!json_obj_str(doc, obj, "name", raw_name, sizeof(raw_name)) || !raw_name[0])) {
		json_obj_str(doc, obj, "description", raw_name, sizeof(raw_name));
	}

	char final_name[AIPLAYLIST_NAME_MAX + 1];
	choose_unique_playlist_name(raw_name, final_name, sizeof(final_name));

	library_playlist_writer_t *writer = library_playlist_write_begin(final_name);
	if (!writer) {
		set_error(err_out, err_size, "Could not create playlist in library");
		return false;
	}

	int matched = 0;
	for (int i = 0; i < count; i++) {
		int item = json_at(doc, tracks_arr, i);
		if (item < 0) {
			continue;
		}

		char client_id[1024] = "";
		char artist[256] = "";
		char title[512] = "";
		long duration = json_obj_long(doc, item, "durationSeconds", -1);
		json_obj_str(doc, item, "clientTrackId", client_id, sizeof(client_id));
		json_obj_str(doc, item, "artist", artist, sizeof(artist));
		json_obj_str(doc, item, "title", title, sizeof(title));

		char resolved_path[1024] = "";
		bool present = false;

		if (client_id[0] && access(client_id, F_OK) == 0) {
			snprintf(resolved_path, sizeof(resolved_path), "%s", client_id);
			present = true;
		} else if (library_find_track_by_artist_title(artist, title, resolved_path, sizeof(resolved_path))) {
			present = access(resolved_path, F_OK) == 0;
		}

		if (!resolved_path[0]) {
			continue;
		}

		library_playlist_row_t row;
		memset(&row, 0, sizeof(row));
		snprintf(row.path, sizeof(row.path), "%s", resolved_path);
		if (!library_track_names(resolved_path, row.title, sizeof(row.title), row.artist, sizeof(row.artist))) {
			snprintf(row.title, sizeof(row.title), "%s", title[0] ? title : resolved_path);
			snprintf(row.artist, sizeof(row.artist), "%s", artist);
		}
		long lib_dur = library_track_duration(resolved_path);
		row.seconds = lib_dur > 0 ? lib_dur : duration;
		row.present = present;

		if (library_playlist_write_row(writer, &row)) {
			matched++;
		}
	}

	if (matched == 0) {
		library_playlist_write_end(writer, false);
		set_error(err_out, err_size, "No tracks matched files on this SD card");
		return false;
	}

	if (!library_playlist_write_end(writer, true)) {
		set_error(err_out, err_size, "Could not save playlist to database");
		return false;
	}

	// Also write an .m3u backup in <sd_root>/Playlist so it is preserved on the card.
	playlists_backup(final_name, NULL, 0);

	clear_error();
	if (saved_name_out && saved_name_size > 0) {
		snprintf(saved_name_out, saved_name_size, "%s", final_name);
	}
	if (matched_out) {
		*matched_out = matched;
	}
	return true;
}

// ---------------------------------------------------------------------------
// Generate playlist -> POST /api/devices/{deviceId}/playlists
// ---------------------------------------------------------------------------

static bool post_generate_once(const char *endpoint, const char *auth_hdr, const char *body, size_t body_len,
							   char **resp_out, int *status_out) {
	http_req_t req = {
		.method = "POST",
		.extra_headers = auth_hdr,
		.body = body,
		.body_len = body_len,
		.content_type = "application/json",
		.want_error_body = true,
	};
	return http_request(endpoint, &req, resp_out, NULL, RESP_BODY_LIMIT, GENERATE_TIMEOUT_SECS, status_out);
}

bool aiplaylist_generate(const char *description, const char *name_opt, int song_count, int target_minutes,
						 char *saved_name_out, size_t saved_name_size, int *matched_out, char *err_out,
						 size_t err_size) {
	char base_url[AIPLAYLIST_URL_MAX];
	char device_id[AIPLAYLIST_DEVICE_ID_MAX];
	aiplaylist_get_server_url(base_url, sizeof(base_url));
	aiplaylist_get_device_id(device_id, sizeof(device_id));

	if (!base_url[0]) {
		set_error(err_out, err_size, "Server URL not configured");
		return false;
	}
	if (!description || !description[0]) {
		set_error(err_out, err_size, "Enter a playlist description");
		return false;
	}
	if (!library_is_open() || library_track_count() <= 0) {
		set_error(err_out, err_size, "Scan your music library first");
		return false;
	}

	strbuf_t sb = {.limit = 64u * 1024u};
	sb_append(&sb, "{\"prompt\":");
	sb_append_json_str(&sb, description);
	if (song_count > 0) {
		char part[64];
		snprintf(part, sizeof(part), ",\"songCount\":%d,\"targetDurationMinutes\":null}", song_count);
		sb_append(&sb, part);
	} else {
		int mins = target_minutes > 0 ? target_minutes : 30;
		char part[64];
		snprintf(part, sizeof(part), ",\"songCount\":null,\"targetDurationMinutes\":%d}", mins);
		sb_append(&sb, part);
	}

	if (sb.failed || !sb.data) {
		sb_free(&sb);
		set_error(err_out, err_size, "Out of memory");
		return false;
	}

	char encoded_id[AIPLAYLIST_DEVICE_ID_MAX * 3];
	url_encode(device_id, encoded_id, sizeof(encoded_id));

	char endpoint[AIPLAYLIST_URL_MAX + AIPLAYLIST_DEVICE_ID_MAX * 3 + 32];
	snprintf(endpoint, sizeof(endpoint), "%s/api/devices/%s/playlists", base_url, encoded_id);

	char auth_buf[AIPLAYLIST_ACCESS_KEY_MAX + 32];
	const char *auth_hdr = build_auth_header(auth_buf, sizeof(auth_buf));

	char *resp = NULL;
	int status = 0;
	bool ok = post_generate_once(endpoint, auth_hdr, sb.data, sb.used, &resp, &status);

	if (status == 404) {
		// Device has not synced yet on this server: sync automatically and retry once.
		free(resp);
		resp = NULL;
		if (!aiplaylist_sync(NULL, NULL, err_out, err_size)) {
			sb_free(&sb);
			return false;
		}
		status = 0;
		ok = post_generate_once(endpoint, auth_hdr, sb.data, sb.used, &resp, &status);
	}

	sb_free(&sb);

	if (!ok || status < 200 || status >= 300) {
		char msg[AIPLAYLIST_ERR_MAX];
		format_http_error(msg, sizeof(msg), status, resp, "Generate failed");
		free(resp);
		set_error(err_out, err_size, msg);
		return false;
	}

	json_doc_t doc;
	if (!resp || !json_parse(resp, &doc)) {
		free(resp);
		set_error(err_out, err_size, "Invalid JSON from AI Playlist Server");
		return false;
	}

	bool saved = save_tracks_from_obj(&doc, json_root(&doc), (name_opt && name_opt[0]) ? name_opt : description,
									  saved_name_out, saved_name_size, matched_out, err_out, err_size);
	json_free(&doc);
	free(resp);
	return saved;
}

// ---------------------------------------------------------------------------
// List & download saved playlists -> GET /api/devices/{deviceId}/playlists
// ---------------------------------------------------------------------------

static bool fetch_device_playlists_json(char **resp_out, int *status_out, char *err_out, size_t err_size) {
	char base_url[AIPLAYLIST_URL_MAX];
	char device_id[AIPLAYLIST_DEVICE_ID_MAX];
	aiplaylist_get_server_url(base_url, sizeof(base_url));
	aiplaylist_get_device_id(device_id, sizeof(device_id));

	if (!base_url[0]) {
		set_error(err_out, err_size, "Server URL not configured");
		return false;
	}

	char encoded_id[AIPLAYLIST_DEVICE_ID_MAX * 3];
	url_encode(device_id, encoded_id, sizeof(encoded_id));

	char endpoint[AIPLAYLIST_URL_MAX + AIPLAYLIST_DEVICE_ID_MAX * 3 + 32];
	snprintf(endpoint, sizeof(endpoint), "%s/api/devices/%s/playlists", base_url, encoded_id);

	char auth_buf[AIPLAYLIST_ACCESS_KEY_MAX + 32];
	const char *auth_hdr = build_auth_header(auth_buf, sizeof(auth_buf));

	char *resp = NULL;
	int status = 0;
	bool ok = http_get_ex(endpoint, auth_hdr, true, &resp, NULL, RESP_BODY_LIMIT, LIST_TIMEOUT_SECS, &status);
	if (status_out) {
		*status_out = status;
	}
	if (!ok || status < 200 || status >= 300) {
		char msg[AIPLAYLIST_ERR_MAX];
		format_http_error(msg, sizeof(msg), status, resp, "Could not reach server");
		free(resp);
		set_error(err_out, err_size, msg);
		return false;
	}

	*resp_out = resp;
	return true;
}

int aiplaylist_list_remote(aiplaylist_remote_t *out, int max_items, char *err_out, size_t err_size) {
	if (!out || max_items <= 0) {
		return 0;
	}

	char *resp = NULL;
	int status = 0;
	if (!fetch_device_playlists_json(&resp, &status, err_out, err_size)) {
		return -1;
	}

	json_doc_t doc;
	if (!resp || !json_parse(resp, &doc)) {
		free(resp);
		set_error(err_out, err_size, "Invalid JSON from server");
		return -1;
	}

	int root = json_root(&doc);
	if (root < 0 || doc.toks[root].type != JSON_ARRAY) {
		json_free(&doc);
		free(resp);
		clear_error();
		return 0;
	}

	int total = json_len(&doc, root);
	int written = 0;
	for (int i = 0; i < total && written < max_items; i++) {
		int item = json_at(&doc, root, i);
		if (item < 0) {
			continue;
		}
		aiplaylist_remote_t *dst = &out[written];
		memset(dst, 0, sizeof(*dst));
		dst->id = (int)json_obj_long(&doc, item, "id", 0);
		if (dst->id <= 0) {
			continue;
		}
		if (!json_obj_str(&doc, item, "prompt", dst->name, sizeof(dst->name)) || !dst->name[0]) {
			if (!json_obj_str(&doc, item, "name", dst->name, sizeof(dst->name)) || !dst->name[0]) {
				json_obj_str(&doc, item, "description", dst->name, sizeof(dst->name));
			}
		}
		if (!dst->name[0]) {
			snprintf(dst->name, sizeof(dst->name), "AI Playlist #%d", dst->id);
		}
		snprintf(dst->description, sizeof(dst->description), "%s", dst->name);
		dst->track_count = (int)json_obj_long(&doc, item, "trackCount", 0);
		dst->duration_seconds = (int)json_obj_long(&doc, item, "totalDurationSeconds", 0);
		written++;
	}

	json_free(&doc);
	free(resp);
	clear_error();
	return written;
}

bool aiplaylist_download_remote(int playlist_id, char *saved_name_out, size_t saved_name_size, int *matched_out,
								char *err_out, size_t err_size) {
	if (playlist_id <= 0) {
		set_error(err_out, err_size, "Invalid playlist ID");
		return false;
	}
	if (!library_is_open() || library_track_count() <= 0) {
		set_error(err_out, err_size, "Scan your music library first");
		return false;
	}

	char *resp = NULL;
	int status = 0;
	if (!fetch_device_playlists_json(&resp, &status, err_out, err_size)) {
		return false;
	}

	json_doc_t doc;
	if (!resp || !json_parse(resp, &doc)) {
		free(resp);
		set_error(err_out, err_size, "Invalid JSON from server");
		return false;
	}

	int root = json_root(&doc);
	int target = -1;
	if (root >= 0 && doc.toks[root].type == JSON_ARRAY) {
		int total = json_len(&doc, root);
		for (int i = 0; i < total; i++) {
			int item = json_at(&doc, root, i);
			if (item >= 0 && (int)json_obj_long(&doc, item, "id", 0) == playlist_id) {
				target = item;
				break;
			}
		}
	}

	if (target < 0) {
		json_free(&doc);
		free(resp);
		set_error(err_out, err_size, "Playlist no longer found on server");
		return false;
	}

	bool saved = save_tracks_from_obj(&doc, target, NULL, saved_name_out, saved_name_size, matched_out, err_out,
									  err_size);
	json_free(&doc);
	free(resp);
	return saved;
}
