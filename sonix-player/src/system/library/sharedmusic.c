#include "sharedmusic.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/sha256.h"
#include "src/system/core/utils.h"
#include "src/system/device/system.h"
#include "src/system/library/aiplaylist.h"
#include "src/system/library/library.h"
#include "src/system/net/http.h"
#include "src/system/net/wifi.h"

#define CONFIG_SECTION "ai_playlist"

// The first check waits until the player has settled after boot.
#define FIRST_CHECK_DELAY_SECS 60
// A check that could not run (library busy, card away) is retried this soon.
#define RETRY_SECS 120

#define LIST_TIMEOUT_SECS 25
#define ACK_TIMEOUT_SECS 15
#define FILE_TIMEOUT_SECS 30
#define LIST_BODY_LIMIT (1024u * 1024u)
#define DL_CHUNK (64 * 1024)

// Space left free on the card after a download, so the database, the
// thumbnails and the log still have somewhere to go.
#define FREE_SPACE_RESERVE (64LL * 1024 * 1024)

// The server hands out at most a page of files per answer; a check asks again
// until nothing is left, up to this many times.
#define MAX_PAGES 50

#define PATH_LEN 1024

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static bool started;
static bool wake_asked;
static sharedmusic_status_t status;
static sharedmusic_listener_t listener;

// ---------------------------------------------------------------------------
// Settings and status
// ---------------------------------------------------------------------------

bool sharedmusic_auto_enabled(void) { return config_get_bool(CONFIG_SECTION, "shared_auto", true); }

void sharedmusic_set_auto_enabled(bool on) {
	config_set_bool(CONFIG_SECTION, "shared_auto", on);
	config_save();
	if (on) {
		sharedmusic_check_now();
	}
}

void sharedmusic_get_folder(char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	const char *saved = config_get(CONFIG_SECTION, "shared_folder", "");
	// One plain folder name at the root of the card, nothing that climbs out.
	if (!saved || !saved[0] || strchr(saved, '/') || strchr(saved, '\\') || saved[0] == '.') {
		saved = SHAREDMUSIC_DEFAULT_FOLDER;
	}
	snprintf(out, size, "%s", saved);
}

void sharedmusic_get_status(sharedmusic_status_t *out) {
	if (!out) {
		return;
	}
	pthread_mutex_lock(&lock);
	*out = status;
	pthread_mutex_unlock(&lock);
}

void sharedmusic_set_listener(sharedmusic_listener_t l) {
	pthread_mutex_lock(&lock);
	listener = l;
	pthread_mutex_unlock(&lock);
}

void sharedmusic_check_now(void) {
	pthread_mutex_lock(&lock);
	wake_asked = true;
	pthread_cond_signal(&wake);
	pthread_mutex_unlock(&lock);
}

static void set_error(const char *msg) {
	pthread_mutex_lock(&lock);
	snprintf(status.last_error, sizeof(status.last_error), "%s", msg ? msg : "");
	pthread_mutex_unlock(&lock);
}

static void set_current(const char *name) {
	pthread_mutex_lock(&lock);
	snprintf(status.current, sizeof(status.current), "%s", name ? name : "");
	pthread_mutex_unlock(&lock);
}

static bool network_ready(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t st;
	wifi_get_status(&st);
	return st.state == WIFI_STATE_CONNECTED && st.ip[0] != '\0';
#endif
}

static bool card_ready(void) {
#ifdef HOST_BUILD
	return true;
#else
	return storage_sd_ready() && storage_sd_writable();
#endif
}

// ---------------------------------------------------------------------------
// Paths
// ---------------------------------------------------------------------------

// Turns the server's relative path ("Artist/Album/01 Song.flac") into one that
// is safe on a FAT/exFAT card: no absolute path, no "." or ".." component,
// none of the characters FAT refuses, no trailing dots or spaces in a
// component. False when nothing usable is left.
static bool sanitize_relative_path(const char *in, char *out, size_t size) {
	size_t o = 0;
	const char *p = in;
	if (!p || size == 0) {
		return false;
	}
	out[0] = '\0';

	while (*p) {
		while (*p == '/' || *p == '\\') {
			p++;
		}
		if (!*p) {
			break;
		}
		const char *start = p;
		while (*p && *p != '/' && *p != '\\') {
			p++;
		}
		size_t len = (size_t)(p - start);

		char seg[256];
		size_t s = 0;
		for (size_t i = 0; i < len && s < sizeof(seg) - 1 && s < 200; i++) {
			unsigned char c = (unsigned char)start[i];
			if (c < 0x20 || strchr(":*?\"<>|", c)) {
				c = '_';
			}
			seg[s++] = (char)c;
		}
		while (s > 0 && (seg[s - 1] == '.' || seg[s - 1] == ' ')) {
			s--;
		}
		size_t lead = 0;
		while (lead < s && seg[lead] == ' ') {
			lead++;
		}
		seg[s] = '\0';
		const char *clean = seg + lead;
		if (!clean[0] || strcmp(clean, ".") == 0 || strcmp(clean, "..") == 0) {
			if (len == 1 && start[0] == '.') {
				continue; // "./" is harmless; drop it
			}
			return false; // ".." or a component that is nothing but dots
		}
		int n = snprintf(out + o, size - o, "%s%s", o ? "/" : "", clean);
		if (n < 0 || (size_t)n >= size - o) {
			return false;
		}
		o += (size_t)n;
	}
	return o > 0;
}

// mkdir -p for every directory above `path`.
static bool make_parent_dirs(const char *path) {
	char buf[PATH_LEN];
	snprintf(buf, sizeof(buf), "%s", path);
	for (char *p = buf + 1; *p; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
			return false;
		}
		*p = '/';
	}
	return true;
}

// "dir/Song.flac" taken by a different file: "dir/Song (2).flac", and so on.
static bool alternative_name(const char *path, char *out, size_t size) {
	const char *slash = strrchr(path, '/');
	const char *dot = strrchr(path, '.');
	if (!dot || (slash && dot < slash)) {
		dot = path + strlen(path);
	}
	for (int n = 2; n < 100; n++) {
		int w = snprintf(out, size, "%.*s (%d)%s", (int)(dot - path), path, n, dot);
		if (w < 0 || (size_t)w >= size) {
			return false;
		}
		if (access(out, F_OK) != 0) {
			return true;
		}
	}
	return false;
}

static long long free_space(const char *dir) {
	struct statvfs vfs;
	if (statvfs(dir, &vfs) != 0) {
		return -1;
	}
	return (long long)vfs.f_bavail * (long long)vfs.f_frsize;
}

// ---------------------------------------------------------------------------
// Talking to the server
// ---------------------------------------------------------------------------

static void ack(long long id, const char *what) {
	char url[AIPLAYLIST_URL_MAX + AIPLAYLIST_DEVICE_ID_MAX * 3 + 64];
	if (!aiplaylist_server_url_for("/library/ack", true, url, sizeof(url))) {
		return;
	}
	char body[160];
	snprintf(body, sizeof(body), "{\"items\":[{\"id\":%lld,\"status\":\"%s\"}]}", id, what);

	char auth[AIPLAYLIST_ACCESS_KEY_MAX + 32];
	http_req_t req = {
		.method = "POST",
		.extra_headers = aiplaylist_auth_header(auth, sizeof(auth)),
		.body = body,
		.content_type = "application/json",
		.allow_empty_body = true,
	};
	char *resp = NULL;
	int code = 0;
	if (!http_request(url, &req, &resp, NULL, 4096, ACK_TIMEOUT_SECS, &code) || code < 200 || code >= 300) {
		fprintf(stderr, "sharedmusic: ack of %lld (%s) failed, HTTP %d\n", id, what, code);
	}
	free(resp);
}

typedef enum {
	FETCH_OK,
	FETCH_FAILED,	  // this file; the next may do better
	FETCH_STOP,		  // the connection or the card: no point going on
} fetch_result_t;

static fetch_result_t download_file(long long id, const char *dest, long long size, const char *sha256_expected,
									char *err, size_t err_size) {
	char path[64];
	snprintf(path, sizeof(path), "/api/library/files/%lld", id);
	char url[AIPLAYLIST_URL_MAX + 64];
	if (!aiplaylist_server_url_for(path, false, url, sizeof(url))) {
		snprintf(err, err_size, "Server URL not configured");
		return FETCH_STOP;
	}

	char part[PATH_LEN + 8];
	snprintf(part, sizeof(part), "%s.part", dest);

	http_stream_t *st = calloc(1, sizeof(*st));
	char *buf = malloc(DL_CHUNK);
	if (!st || !buf) {
		free(st);
		free(buf);
		snprintf(err, err_size, "Out of memory");
		return FETCH_STOP;
	}

	char auth[AIPLAYLIST_ACCESS_KEY_MAX + 32];
	const char *hdr = aiplaylist_auth_header(auth, sizeof(auth));
	if (!http_stream_open_ex(st, url, hdr ? hdr : "", FILE_TIMEOUT_SECS)) {
		const char *why = http_last_error();
		snprintf(err, err_size, "%s", why && why[0] ? why : "Could not download from server");
		free(st);
		free(buf);
		return FETCH_FAILED;
	}

	FILE *f = fopen(part, "wb");
	if (!f) {
		snprintf(err, err_size, "Could not write to the card: %s", strerror(errno));
		http_stream_close(st);
		free(st);
		free(buf);
		return FETCH_STOP;
	}

	sha256_ctx hash;
	sha256_init(&hash);
	long long done = 0;
	fetch_result_t result = FETCH_OK;
	for (;;) {
		int n = http_stream_read(st, buf, DL_CHUNK);
		if (n < 0) {
			snprintf(err, err_size, "Download interrupted");
			result = FETCH_STOP;
			break;
		}
		if (n == 0) {
			break;
		}
		if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
			snprintf(err, err_size, "Could not write to the card: %s", strerror(errno));
			result = FETCH_STOP;
			break;
		}
		sha256_update(&hash, buf, (size_t)n);
		done += n;
	}
	http_stream_close(st);
	free(st);
	free(buf);

	if (fclose(f) != 0 && result == FETCH_OK) {
		snprintf(err, err_size, "Could not write to the card: %s", strerror(errno));
		result = FETCH_STOP;
	}
	if (result == FETCH_OK && size > 0 && done != size) {
		snprintf(err, err_size, "Download incomplete");
		result = FETCH_FAILED;
	}
	if (result == FETCH_OK && sha256_expected && strlen(sha256_expected) == 64) {
		char got[SHA256_HEX_LEN];
		sha256_final_hex(&hash, got);
		if (strcasecmp(got, sha256_expected) != 0) {
			snprintf(err, err_size, "Downloaded file is corrupt");
			result = FETCH_FAILED;
		}
	}
	if (result == FETCH_OK && rename(part, dest) != 0) {
		snprintf(err, err_size, "Could not save file: %s", strerror(errno));
		result = FETCH_STOP;
	}
	if (result != FETCH_OK) {
		remove(part);
	}
	return result;
}

// One check: pages through what the server offers until nothing is left.
// Returns false with `err` filled when something stopped it.
static bool run_check(int *downloaded_out, int *skipped_out, char *err, size_t err_size) {
	const char *root = storage_sd_root();
	char folder[128];
	sharedmusic_get_folder(folder, sizeof(folder));

	char list_url[AIPLAYLIST_URL_MAX + AIPLAYLIST_DEVICE_ID_MAX * 3 + 64];
	if (!aiplaylist_server_url_for("/library/pending", true, list_url, sizeof(list_url))) {
		snprintf(err, err_size, "Server URL not configured");
		return false;
	}
	char auth[AIPLAYLIST_ACCESS_KEY_MAX + 32];
	const char *auth_hdr = aiplaylist_auth_header(auth, sizeof(auth));

	int downloaded = 0;
	int skipped = 0;
	bool ok = true;
	int failed_in_a_row = 0;

	// Paged by id, so a file that failed (and stays on offer for next time)
	// is not handed back again within this check.
	long long after = 0;
	for (int page = 0; page < MAX_PAGES && ok; page++) {
		char page_url[sizeof(list_url) + 32];
		snprintf(page_url, sizeof(page_url), "%s?after=%lld", list_url, after);
		char *resp = NULL;
		int code = 0;
		bool got = http_get_ex(page_url, auth_hdr, true, &resp, NULL, LIST_BODY_LIMIT, LIST_TIMEOUT_SECS, &code);
		if (!got || code < 200 || code >= 300) {
			if (code == 404) {
				snprintf(err, err_size, "Server does not support shared music (update AI Playlist Server)");
			} else {
				aiplaylist_describe_http_error(err, err_size, code, resp, "Could not reach server");
			}
			free(resp);
			ok = false;
			break;
		}

		json_doc_t doc;
		if (!resp || !json_parse(resp, &doc)) {
			free(resp);
			snprintf(err, err_size, "Invalid JSON from server");
			ok = false;
			break;
		}

		int root_tok = json_root(&doc);
		int arr = json_get(&doc, root_tok, "tracks");
		int count = (arr >= 0 && doc.toks[arr].type == JSON_ARRAY) ? json_len(&doc, arr) : 0;
		if (count == 0) {
			json_free(&doc);
			free(resp);
			break;
		}

		pthread_mutex_lock(&lock);
		status.total += count;
		pthread_mutex_unlock(&lock);

		long long page_start = after;
		for (int i = 0; i < count && ok; i++) {
			int item = json_at(&doc, arr, i);
			long long id = json_obj_llong(&doc, item, "id", 0);
			char rel_raw[PATH_LEN] = "";
			char sha[80] = "";
			char artist[256] = "";
			char title[512] = "";
			json_obj_str(&doc, item, "path", rel_raw, sizeof(rel_raw));
			json_obj_str(&doc, item, "sha256", sha, sizeof(sha));
			json_obj_str(&doc, item, "artist", artist, sizeof(artist));
			json_obj_str(&doc, item, "title", title, sizeof(title));
			long long size = json_obj_llong(&doc, item, "size", 0);

			pthread_mutex_lock(&lock);
			status.done++;
			pthread_mutex_unlock(&lock);

			if (id <= 0) {
				continue;
			}
			if (id > after) {
				after = id;
			}

			char rel[PATH_LEN];
			char dest[PATH_LEN];
			if (!sanitize_relative_path(rel_raw, rel, sizeof(rel)) ||
				snprintf(dest, sizeof(dest), "%s/%s/%s", root, folder, rel) >= (int)sizeof(dest)) {
				fprintf(stderr, "sharedmusic: refusing path \"%s\"\n", rel_raw);
				ack(id, "rejected");
				continue;
			}

			// Already on the card: the same file in its place, or the same
			// song anywhere in the library.
			struct stat sb;
			bool in_place = stat(dest, &sb) == 0 && S_ISREG(sb.st_mode);
			if (in_place && (size <= 0 || (long long)sb.st_size == size)) {
				ack(id, "present");
				skipped++;
				continue;
			}
			char existing[PATH_LEN];
			if (artist[0] && title[0] &&
				library_find_track_by_artist_title(artist, title, existing, sizeof(existing)) &&
				access(existing, F_OK) == 0) {
				ack(id, "present");
				skipped++;
				continue;
			}
			if (in_place) {
				// Something else under that name: keep both.
				char alt[PATH_LEN];
				if (!alternative_name(dest, alt, sizeof(alt))) {
					ack(id, "rejected");
					continue;
				}
				snprintf(dest, sizeof(dest), "%s", alt);
			}

			if (!card_ready()) {
				snprintf(err, err_size, "SD card not available");
				ok = false;
				break;
			}
			if (!network_ready()) {
				snprintf(err, err_size, "Wi-Fi disconnected");
				ok = false;
				break;
			}

			char base_dir[PATH_LEN];
			snprintf(base_dir, sizeof(base_dir), "%s/%s", root, folder);
			mkdir(base_dir, 0755);
			long long space = free_space(base_dir);
			if (space >= 0 && size > 0 && space < size + FREE_SPACE_RESERVE) {
				snprintf(err, err_size, "Not enough free space on the card");
				ok = false;
				break;
			}
			if (!make_parent_dirs(dest)) {
				snprintf(err, err_size, "Could not create folder: %s", strerror(errno));
				ok = false;
				break;
			}

			const char *slash = strrchr(rel, '/');
			set_current(slash ? slash + 1 : rel);

			char dl_err[SHAREDMUSIC_ERR_MAX] = "";
			fetch_result_t r = download_file(id, dest, size, sha, dl_err, sizeof(dl_err));
			if (r == FETCH_OK) {
				printf("sharedmusic: fetched %s\n", dest);
				ack(id, "downloaded");
				downloaded++;
				failed_in_a_row = 0;
				pthread_mutex_lock(&lock);
				status.downloaded = downloaded;
				pthread_mutex_unlock(&lock);
			} else {
				fprintf(stderr, "sharedmusic: %s: %s\n", rel, dl_err);
				snprintf(err, err_size, "%s", dl_err);
				// Not acknowledged: the server offers it again next time.
				if (r == FETCH_STOP || ++failed_in_a_row >= 3) {
					ok = false;
				}
			}
			pthread_mutex_lock(&lock);
			status.skipped = skipped;
			pthread_mutex_unlock(&lock);
		}

		json_free(&doc);
		free(resp);

		// A server that ignores ?after= would hand the same page back forever.
		if (after <= page_start) {
			break;
		}
	}

	set_current(NULL);
	*downloaded_out = downloaded;
	*skipped_out = skipped;
	if (ok) {
		err[0] = '\0';
	}
	return ok;
}

// ---------------------------------------------------------------------------
// The worker
// ---------------------------------------------------------------------------

static void *worker(void *arg) {
	(void)arg;
	thread_be_low_priority("sharedmusic");

	int wait_secs = FIRST_CHECK_DELAY_SECS;
	for (;;) {
		pthread_mutex_lock(&lock);
		struct timespec until;
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += wait_secs;
		while (!wake_asked) {
			if (pthread_cond_timedwait(&wake, &lock, &until) == ETIMEDOUT) {
				break;
			}
		}
		bool manual = wake_asked;
		wake_asked = false;
		pthread_mutex_unlock(&lock);

		wait_secs = SHAREDMUSIC_INTERVAL_SECS;

		if (!manual && !sharedmusic_auto_enabled()) {
			continue;
		}
		if (!aiplaylist_is_configured()) {
			if (manual) {
				set_error("Configure Server URL first");
			}
			continue;
		}
		const char *why_not = NULL;
		if (!network_ready()) {
			why_not = "Wi-Fi not connected";
		} else if (!card_ready()) {
			why_not = "SD card not available";
		} else if (library_scan_running()) {
			why_not = "Library is being scanned";
		}
		if (why_not) {
			if (manual) {
				set_error(why_not);
				sharedmusic_listener_t l;
				pthread_mutex_lock(&lock);
				l = listener;
				pthread_mutex_unlock(&lock);
				if (l) {
					l(0, 0, why_not, true);
				}
			}
			// Wi-Fi off is the normal case: wait the full interval. A busy
			// library or a card in use is soon over.
			if (network_ready()) {
				wait_secs = RETRY_SECS;
			}
			continue;
		}

		pthread_mutex_lock(&lock);
		status.running = true;
		status.done = 0;
		status.total = 0;
		status.downloaded = 0;
		status.skipped = 0;
		status.current[0] = '\0';
		pthread_mutex_unlock(&lock);

		int downloaded = 0;
		int skipped = 0;
		char err[SHAREDMUSIC_ERR_MAX] = "";
		bool ok = run_check(&downloaded, &skipped, err, sizeof(err));

		pthread_mutex_lock(&lock);
		status.running = false;
		status.downloaded = downloaded;
		status.skipped = skipped;
		status.last_check = (long)time(NULL);
		snprintf(status.last_error, sizeof(status.last_error), "%s", ok ? "" : err);
		sharedmusic_listener_t l = listener;
		pthread_mutex_unlock(&lock);

		printf("sharedmusic: check done, %d fetched, %d already here%s%s\n", downloaded, skipped, ok ? "" : ", ",
			   ok ? "" : err);
		if (l) {
			l(downloaded, skipped, ok ? NULL : err, manual);
		}
	}
	return NULL;
}

void sharedmusic_start(void) {
	pthread_mutex_lock(&lock);
	if (started) {
		pthread_mutex_unlock(&lock);
		return;
	}
	started = true;
	pthread_mutex_unlock(&lock);

	pthread_t th;
	if (pthread_create(&th, NULL, worker, NULL) != 0) {
		pthread_mutex_lock(&lock);
		started = false;
		pthread_mutex_unlock(&lock);
		return;
	}
	pthread_detach(th);
}
