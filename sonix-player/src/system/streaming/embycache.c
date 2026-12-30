#include "embycache.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/lang.h"
#include "src/system/core/md5.h"
#include "src/system/core/utils.h"
#include "src/system/decode/growfile.h"
#include "src/system/net/http.h"
#include "src/system/streaming/streamturn.h"

#define FETCH_TIMEOUT_SECS 20
#define FETCH_CHUNK 32768
#define PRUNE_MAX_ENTRIES 512

static char cache_dir[512];
static __thread char last_error[192];

const char *embycache_last_error(void) { return last_error; }

static void set_error(const char *what) { snprintf(last_error, sizeof(last_error), "%s", what ? what : ""); }

static void register_abandon_once(void) {
	static bool done;
	if (!done) {
		done = true;
		streamturn_register_abandon(embycache_abandon_all);
	}
}

void embycache_set_root(const char *sd_root) {
	register_abandon_once();
	if (!sd_root || !*sd_root) {
		cache_dir[0] = '\0';
		return;
	}
	snprintf(cache_dir, sizeof(cache_dir), "%s/%s", sd_root, EMBYCACHE_DIR);
}

bool embycache_ready(void) { return cache_dir[0] != '\0'; }

static const char *extension_for(const char *mime) {
	if (!mime || !*mime) {
		return "mp3";
	}
	if (strstr(mime, "flac")) {
		return "flac";
	}
	if (strstr(mime, "mpeg") || strstr(mime, "mp3")) {
		return "mp3";
	}
	if (strstr(mime, "mp4") || strstr(mime, "m4a") || strstr(mime, "aac")) {
		return "m4a";
	}
	if (strstr(mime, "opus")) {
		return "opus";
	}
	if (strstr(mime, "ogg") || strstr(mime, "vorbis")) {
		return "ogg";
	}
	if (strstr(mime, "wavpack")) {
		return "wv";
	}
	if (strstr(mime, "wav")) {
		return "wav";
	}
	return "mp3";
}

// Converts an arbitrary Emby item ID into a safe filename stem (no slashes,
// dots, or FAT-illegal characters).
static void safe_stem(const char *item_id, char *out, size_t size) {
	if (!item_id || !item_id[0]) {
		snprintf(out, size, "0");
		return;
	}
	size_t len = strlen(item_id);
	bool clean = len > 0 && len <= 48;
	for (size_t i = 0; clean && i < len; i++) {
		unsigned char c = (unsigned char)item_id[i];
		clean = isalnum(c) || c == '-' || c == '_';
	}
	if (clean) {
		snprintf(out, size, "%s", item_id);
		return;
	}
	char hex[33];
	md5_hex(item_id, len, hex);
	snprintf(out, size, "%s", hex);
}

void embycache_path(const char *item_id, const char *mime, char *out, size_t size) {
	if (!out || size == 0) {
		return;
	}
	if (!embycache_ready() || !item_id || !item_id[0]) {
		out[0] = '\0';
		return;
	}
	char stem[64];
	safe_stem(item_id, stem, sizeof(stem));
	snprintf(out, size, "%.400s/%s.%s", cache_dir, stem, extension_for(mime));
}

static void marker_path(const char *path, char *out, size_t size) {
	snprintf(out, size, "%.500s.incompleto", path);
}

bool embycache_has(const char *item_id, const char *mime, char *out, size_t size) {
	char path[512];
	embycache_path(item_id, mime, path, sizeof(path));
	if (!path[0]) {
		return false;
	}
	char marker[544];
	marker_path(path, marker, sizeof(marker));
	struct stat unused;
	if (stat(marker, &unused) == 0) {
		return false;
	}
	struct stat st;
	if (stat(path, &st) != 0 || st.st_size == 0) {
		return false;
	}
	if (out && size) {
		snprintf(out, size, "%s", path);
	}
	return true;
}

bool embycache_find(const char *item_id, char *out, size_t size) {
	static const char *const MIMES[] = {
		"audio/flac", "audio/mpeg", "audio/mp4", "audio/ogg", "audio/opus", "audio/wav", "audio/x-wavpack",
	};
	for (size_t i = 0; i < sizeof(MIMES) / sizeof(MIMES[0]); i++) {
		if (embycache_has(item_id, MIMES[i], out, size)) {
			return true;
		}
	}
	if (out && size) {
		out[0] = '\0';
	}
	return false;
}

static bool ensure_dir(void) {
	if (!embycache_ready()) {
		return false;
	}
	char path[512];
	snprintf(path, sizeof(path), "%s", cache_dir);
	for (char *p = path + 1; *p; p++) {
		if (*p != '/') {
			continue;
		}
		*p = '\0';
		mkdir(path, 0777);
		*p = '/';
	}
	if (mkdir(path, 0777) != 0 && errno != EEXIST) {
		fprintf(stderr, "embycache: cannot create %s: %s\n", path, strerror(errno));
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// measuring and pruning
// ---------------------------------------------------------------------------

typedef struct {
	char name[80];
	long size;
	long atime;
} entry_t;

static int scan(entry_t *out, int max, long *total_out) {
	long total = 0;
	int count = 0;

	DIR *d = opendir(cache_dir);
	if (!d) {
		if (total_out) {
			*total_out = 0;
		}
		return 0;
	}

	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.') {
			continue;
		}
		char path[640];
		if ((size_t)snprintf(path, sizeof(path), "%s/%s", cache_dir, e->d_name) >= sizeof(path)) {
			continue;
		}
		struct stat st;
		if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
			continue;
		}
		total += (long)st.st_size;

		char stem[640];
		snprintf(stem, sizeof(stem), "%.500s/%.79s", cache_dir, e->d_name);
		char *dot = strrchr(stem + strlen(cache_dir) + 1, '.');
		if (dot) {
			*dot = '\0';
		}
		if (growfile_prefix_is_growing(stem)) {
			continue;
		}
		if (out && count < max && strlen(e->d_name) < sizeof(out[0].name)) {
			snprintf(out[count].name, sizeof(out[count].name), "%.79s", e->d_name);
			out[count].size = (long)st.st_size;
			out[count].atime = (long)st.st_atime;
			count++;
		}
	}
	closedir(d);

	if (total_out) {
		*total_out = total;
	}
	return count;
}

long embycache_bytes(void) {
	if (!embycache_ready()) {
		return 0;
	}
	long total = 0;
	scan(NULL, 0, &total);
	return total;
}

static void prune(long keep_room_for) {
	entry_t *entries = malloc(sizeof(*entries) * PRUNE_MAX_ENTRIES);
	if (!entries) {
		return;
	}

	long total = 0;
	int count = scan(entries, PRUNE_MAX_ENTRIES, &total);
	if (total + keep_room_for <= EMBYCACHE_MAX_BYTES) {
		free(entries);
		return;
	}

	for (int i = 0; i < count; i++) {
		int oldest = i;
		for (int k = i + 1; k < count; k++) {
			if (entries[k].atime < entries[oldest].atime) {
				oldest = k;
			}
		}
		entry_t tmp = entries[i];
		entries[i] = entries[oldest];
		entries[oldest] = tmp;
	}

	for (int i = 0; i < count && total + keep_room_for > EMBYCACHE_MAX_BYTES; i++) {
		char path[640];
		snprintf(path, sizeof(path), "%.500s/%.79s", cache_dir, entries[i].name);
		if (remove(path) == 0) {
			total -= entries[i].size;
		}
	}

	free(entries);
}

static bool is_recent_stem(const char *stem);

static pthread_mutex_t protected_lock = PTHREAD_MUTEX_INITIALIZER;
static char protected_paths[EMBYCACHE_PROTECTED_MAX][512];
static int protected_count;

void embycache_set_protected(const char *const *paths, int count) {
	pthread_mutex_lock(&protected_lock);
	protected_count = 0;
	for (int i = 0; i < count && protected_count < EMBYCACHE_PROTECTED_MAX; i++) {
		if (paths[i] && paths[i][0]) {
			snprintf(protected_paths[protected_count++], sizeof(protected_paths[0]), "%s", paths[i]);
		}
	}
	pthread_mutex_unlock(&protected_lock);
}

static bool is_protected_stem(const char *stem) {
	size_t len = strlen(stem);
	pthread_mutex_lock(&protected_lock);
	bool match = false;
	for (int i = 0; i < protected_count && !match; i++) {
		match = strncmp(protected_paths[i], stem, len) == 0;
	}
	pthread_mutex_unlock(&protected_lock);
	return match;
}

static void clear_files(bool keep_playing) {
	if (!embycache_ready()) {
		return;
	}
	DIR *d = opendir(cache_dir);
	if (!d) {
		return;
	}
	int removed = 0;
	struct dirent *e;
	while ((e = readdir(d)) != NULL) {
		if (e->d_name[0] == '.') {
			continue;
		}
		char path[640];
		if ((size_t)snprintf(path, sizeof(path), "%s/%s", cache_dir, e->d_name) >= sizeof(path)) {
			continue;
		}
		if (keep_playing) {
			char stem[640];
			snprintf(stem, sizeof(stem), "%.500s/%.79s", cache_dir, e->d_name);
			char *dot = strrchr(stem + strlen(cache_dir) + 1, '.');
			if (dot) {
				*dot = '\0';
			}
			if (growfile_prefix_is_growing(stem) || is_protected_stem(stem) || is_recent_stem(stem)) {
				continue;
			}
		}
		if (remove(path) == 0) {
			removed++;
		}
	}
	closedir(d);
	printf("embycache: cleared (%d files)\n", removed);
}

void embycache_clear(void) { clear_files(false); }

static int played_since_clear;

#define RECENT_MAX 8
static pthread_mutex_t recent_lock = PTHREAD_MUTEX_INITIALIZER;
static char recent_paths[RECENT_MAX][512];
static int recent_next;

static bool is_recent_stem(const char *stem) {
	size_t len = strlen(stem);
	pthread_mutex_lock(&recent_lock);
	bool match = false;
	for (int i = 0; i < RECENT_MAX && !match; i++) {
		match = recent_paths[i][0] && strncmp(recent_paths[i], stem, len) == 0;
	}
	pthread_mutex_unlock(&recent_lock);
	return match;
}

void embycache_note_played(const char *path) {
	if (!embycache_ready()) {
		return;
	}
	if (path && path[0]) {
		pthread_mutex_lock(&recent_lock);
		snprintf(recent_paths[recent_next], sizeof(recent_paths[0]), "%s", path);
		recent_next = (recent_next + 1) % RECENT_MAX;
		pthread_mutex_unlock(&recent_lock);
	}
	played_since_clear++;
	if (played_since_clear < EMBYCACHE_CLEAR_EVERY) {
		return;
	}
	played_since_clear = 0;
	clear_files(true);
}

void embycache_clear_on_exit(void) {
	if (!embycache_ready()) {
		return;
	}
	printf("embycache: shutting down, clearing the cache\n");
	clear_files(false);
}

// ---------------------------------------------------------------------------
// sidecars & identity
// ---------------------------------------------------------------------------

const char *embycache_dir(void) { return cache_dir[0] ? cache_dir : NULL; }

bool embycache_owns(const char *path) {
	return path && cache_dir[0] && strncmp(path, cache_dir, strlen(cache_dir)) == 0;
}

static bool read_tag(const char *path, const char *key, char *out, size_t size) {
	if (!out || size == 0) {
		return false;
	}
	out[0] = '\0';

	char tags[544];
	snprintf(tags, sizeof(tags), "%.500s.tags", path);
	FILE *f = fopen(tags, "r");
	if (!f) {
		return false;
	}

	size_t key_len = strlen(key);
	char line[512];
	bool found = false;
	while (!found && fgets(line, sizeof(line), f)) {
		if (strncmp(line, key, key_len) != 0 || line[key_len] != '=') {
			continue;
		}
		char *value = line + key_len + 1;
		char *end = value + strlen(value);
		while (end > value && (end[-1] == '\n' || end[-1] == '\r')) {
			*--end = '\0';
		}
		snprintf(out, size, "%s", value);
		found = out[0] != '\0';
	}
	fclose(f);
	return found;
}

bool embycache_item_id(const char *path, char *out, size_t size) {
	if (!embycache_owns(path)) {
		if (out && size) {
			out[0] = '\0';
		}
		return false;
	}
	if (read_tag(path, "emby_id", out, size)) {
		return true;
	}
	// Fallback: stem of the filename if sidecar hasn't been written yet.
	const char *name = strrchr(path, '/');
	name = name ? name + 1 : path;
	const char *dot = strchr(name, '.');
	size_t len = dot ? (size_t)(dot - name) : strlen(name);
	if (len == 0) {
		return false;
	}
	if (out && size) {
		snprintf(out, size, "%.*s", (int)len, name);
	}
	return true;
}

bool embycache_album_id(const char *path, char *out, size_t size) {
	if (!embycache_owns(path)) {
		if (out && size) {
			out[0] = '\0';
		}
		return false;
	}
	return read_tag(path, "album_id", out, size);
}

void embycache_write_sidecars(const char *path, const emby_track_t *track, const char *cover_url) {
	if (!embycache_ready() || !path || !path[0] || !track) {
		return;
	}
	ensure_dir();

	char tags[544];
	snprintf(tags, sizeof(tags), "%.500s.tags", path);

	char tags_tmp[560];
	snprintf(tags_tmp, sizeof(tags_tmp), "%s.tmp", tags);
	FILE *f = fopen(tags_tmp, "w");
	if (f) {
		fprintf(f, "title=%s\n", track->title);
		fprintf(f, "artist=%s\n", track->artist);
		fprintf(f, "album=%s\n", track->album);
		fprintf(f, "album_id=%s\n", track->album_id);
		fprintf(f, "emby_id=%s\n", track->id);
		fprintf(f, "track=%d\n", track->track_number);
		if (track->disc_number > 0) {
			fprintf(f, "disc=%d\n", track->disc_number);
		}
		if (track->year > 0) {
			fprintf(f, "year=%d\n", track->year);
		}
		fclose(f);
		if (rename(tags_tmp, tags) != 0) {
			remove(tags_tmp);
		}
	}

	if (!cover_url || !*cover_url) {
		return;
	}

	char cover[544];
	const char *dot = strrchr(path, '.');
	snprintf(cover, sizeof(cover), "%.*s.jpg", dot ? (int)(dot - path) : (int)strlen(path), path);

	struct stat st;
	if (stat(cover, &st) == 0 && st.st_size > 0) {
		return;
	}

	char *body = NULL;
	size_t len = 0;
	if (!http_get(cover_url, &body, &len, 4 * 1024 * 1024, FETCH_TIMEOUT_SECS) || !body) {
		return;
	}

	FILE *img = fopen(cover, "wb");
	if (img) {
		fwrite(body, 1, len, img);
		fclose(img);
	}
	free(body);
}

// ---------------------------------------------------------------------------
// downloading
// ---------------------------------------------------------------------------

typedef struct {
	char item_id[EMBY_ID_MAX];
	char path[512];
	char marker[544];
	http_stream_t stream;
	FILE *f;
	long done;
	long total;
	unsigned generation;
} download_t;

static unsigned generation = 1;
static pthread_mutex_t gen_lock = PTHREAD_MUTEX_INITIALIZER;

static void (*slow_start_cb)(int seconds);

void embycache_set_slow_start_cb(void (*cb)(int seconds)) { slow_start_cb = cb; }
void embycache_wait_idle(void) { streamturn_wait_idle(); }

static pthread_mutex_t active_lock = PTHREAD_MUTEX_INITIALIZER;
static http_stream_t *active_stream;
static char active_item_id[EMBY_ID_MAX];

bool embycache_downloading(char *out, size_t size) {
	pthread_mutex_lock(&active_lock);
	bool busy = active_item_id[0] != '\0';
	if (out && size) {
		snprintf(out, size, "%s", active_item_id);
	}
	pthread_mutex_unlock(&active_lock);
	return busy;
}

static volatile bool network_wanted;

void embycache_set_network_wanted(bool wanted) { network_wanted = wanted; }
bool embycache_network_wanted(void) { return network_wanted; }

void embycache_abandon_all(void) {
	pthread_mutex_lock(&gen_lock);
	generation++;
	pthread_mutex_unlock(&gen_lock);

	pthread_mutex_lock(&active_lock);
	if (active_stream) {
		http_stream_wake(active_stream);
	}
	pthread_mutex_unlock(&active_lock);
}

static unsigned current_generation(void) {
	pthread_mutex_lock(&gen_lock);
	unsigned value = generation;
	pthread_mutex_unlock(&gen_lock);
	return value;
}

static void clear_active(const char *item_id) {
	pthread_mutex_lock(&active_lock);
	if (strcmp(active_item_id, item_id) == 0) {
		active_item_id[0] = '\0';
	}
	pthread_mutex_unlock(&active_lock);
}

static void download_end(download_t *d, bool ok) {
	pthread_mutex_lock(&active_lock);
	if (active_stream == &d->stream) {
		active_stream = NULL;
	}
	if (strcmp(active_item_id, d->item_id) == 0) {
		active_item_id[0] = '\0';
	}
	pthread_mutex_unlock(&active_lock);

	if (d->f) {
		if (fclose(d->f) != 0) {
			ok = false;
		}
		d->f = NULL;
	}
	http_stream_close(&d->stream);

	if (ok && d->total > 0 && d->done != d->total) {
		fprintf(stderr, "embycache: %s cut short at %ld of %ld bytes\n", d->item_id, d->done, d->total);
		ok = false;
	}
	if (ok && d->done == 0) {
		ok = false;
	}

	growfile_finish(d->path, ok);

	if (ok) {
		remove(d->marker);
		printf("embycache: %s complete (%ld KB)\n", d->item_id, d->done / 1024);
	} else {
		printf("embycache: %s not completed\n", d->item_id);
	}

	streamturn_release();
	free(d);
}

static bool download_pump(download_t *d, long until, bool *finished) {
	char buf[FETCH_CHUNK];
	*finished = false;

	while (d->done < until || until == 0) {
		if (current_generation() != d->generation) {
			return false;
		}
		int n = http_stream_read(&d->stream, buf, (int)sizeof(buf));
		if (n < 0) {
			return false;
		}
		if (n == 0) {
			*finished = true;
			return true;
		}
		if (fwrite(buf, 1, (size_t)n, d->f) != (size_t)n) {
			fprintf(stderr, "embycache: write failed (card full?)\n");
			return false;
		}
		fflush(d->f);
		d->done += n;
		growfile_progress(d->path, d->done);

		if (until == 0 && *finished) {
			break;
		}
	}
	return true;
}

static void *download_thread(void *arg) {
	thread_be_background("emby download");
	download_t *d = arg;
	bool finished = false;
	bool ok = download_pump(d, 0, &finished);
	download_end(d, ok && finished);
	return NULL;
}

bool embycache_start(const char *item_id, const char *url, const char *mime, int duration_secs, char *out,
					 size_t size) {
	if (!out || size == 0) {
		return false;
	}
	out[0] = '\0';
	set_error("");

	if (!embycache_ready()) {
		set_error(tr("download_no_card"));
		return false;
	}
	if (!item_id || !item_id[0] || !url || !*url) {
		set_error(tr("emby_no_track_address"));
		return false;
	}

	// Already cached under expected or any extension: no network needed.
	if (embycache_has(item_id, mime, out, size) || embycache_find(item_id, out, size)) {
		return true;
	}

	if (!ensure_dir()) {
		set_error(tr("cache_folder_failed"));
		return false;
	}

	// Check if this item is already growing.
	char guess_path[512];
	embycache_path(item_id, mime, guess_path, sizeof(guess_path));
	if (growfile_is_growing(guess_path)) {
		snprintf(out, size, "%.500s", guess_path);
		return true;
	}

	download_t *d = calloc(1, sizeof(*d));
	if (!d) {
		set_error(tr("out_of_memory"));
		return false;
	}
	snprintf(d->item_id, sizeof(d->item_id), "%s", item_id);

	streamturn_acquire();
	d->generation = current_generation();

	pthread_mutex_lock(&active_lock);
	snprintf(active_item_id, sizeof(active_item_id), "%s", d->item_id);
	pthread_mutex_unlock(&active_lock);

	char headers[768];
	emby_build_auth_headers(headers, sizeof(headers));
	if (!http_stream_open_ex(&d->stream, url, headers, FETCH_TIMEOUT_SECS)) {
		const char *why = http_last_error();
		set_error(why && why[0] ? why : tr("emby_cannot_reach"));
		clear_active(d->item_id);
		streamturn_release();
		free(d);
		return false;
	}

	// Prefer the real HTTP Content-Type from Emby so the decoder picks the
	// right codec even when Emby transcodes to MP3.
	const char *real_mime = d->stream.content_type[0] ? d->stream.content_type : mime;
	embycache_path(item_id, real_mime, d->path, sizeof(d->path));
	marker_path(d->path, d->marker, sizeof(d->marker));

	if (growfile_is_growing(d->path)) {
		http_stream_close(&d->stream);
		clear_active(d->item_id);
		streamturn_release();
		snprintf(out, size, "%.500s", d->path);
		free(d);
		return true;
	}

	d->total = d->stream.content_length;
	prune(d->total > 0 ? d->total : 0);

	FILE *marker = fopen(d->marker, "wb");
	if (marker) {
		fclose(marker);
	}

	d->f = fopen(d->path, "wb");
	if (!d->f) {
		set_error(errno == ENOSPC ? tr("card_full") : tr("card_write_failed"));
		http_stream_close(&d->stream);
		clear_active(d->item_id);
		streamturn_release();
		free(d);
		return false;
	}

	pthread_mutex_lock(&active_lock);
	active_stream = &d->stream;
	pthread_mutex_unlock(&active_lock);

	growfile_announce(d->path, d->total);

	long want = STREAM_PREBUFFER;
	if (d->total > 0 && d->total < want) {
		want = d->total;
	}
	long probe = want < STREAM_PROBE ? want : STREAM_PROBE;

	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	bool finished = false;
	if (!download_pump(d, probe, &finished)) {
		set_error(current_generation() != d->generation ? tr("download_cancelled") : tr("download_interrupted"));
		download_end(d, false);
		return false;
	}

	if (!finished && d->total > 0 && duration_secs > 0) {
		struct timespec t1;
		clock_gettime(CLOCK_MONOTONIC, &t1);
		double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
		double measured = elapsed > 0.3 ? d->done / elapsed : 0.0;
		double required = (double)d->total / duration_secs;

		if (required > 0) {
			long floor_bytes = (long)(required * STREAM_HEAD_SECS);
			if (floor_bytes > want) {
				want = floor_bytes;
			}
			if (want > d->total) {
				want = d->total;
			}
		}

		if (measured > 0 && required > 0) {
			double head = (double)d->total * (1.0 - measured / (required * 1.2));
			double cap = required * STREAM_HEAD_MAX_SECS;
			if (head > cap) {
				head = cap;
			}
			if (head > want) {
				want = (long)head;
			}
			if (want > d->total) {
				want = d->total;
			}
			int wait_secs = (int)((want - d->done) / measured);
			if (wait_secs >= 2 && slow_start_cb) {
				slow_start_cb(wait_secs);
			}
		}
	}

	if (!finished && d->done < want && !download_pump(d, want, &finished)) {
		set_error(current_generation() != d->generation ? tr("download_cancelled") : tr("download_interrupted"));
		download_end(d, false);
		return false;
	}

	if (finished) {
		snprintf(out, size, "%.500s", d->path);
		download_end(d, true);
		return true;
	}

	snprintf(out, size, "%.500s", d->path);
	long started_done = d->done;
	long started_total = d->total;

	pthread_t thread;
	if (pthread_create(&thread, NULL, download_thread, d) != 0) {
		set_error(tr("cannot_start_the_download"));
		download_end(d, false);
		out[0] = '\0';
		return false;
	}
	pthread_detach(thread);

	printf("embycache: %s starts at %ld KB of %ld KB\n", item_id, started_done / 1024,
		   started_total > 0 ? started_total / 1024 : 0);
	return true;
}
