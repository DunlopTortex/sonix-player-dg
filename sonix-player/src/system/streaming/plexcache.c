#include "plexcache.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/decode/growfile.h"
#include "src/system/net/http.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/streamturn.h"

#define FETCH_TIMEOUT_SECS 20
#define FETCH_CHUNK 32768
#define COVER_PX 480
#define COVER_MAX_BYTES (4 * 1024 * 1024)
#define PATH_MAX_LEN 512
#define SIDECAR_MAX_LEN (PATH_MAX_LEN + 32)
#define SLOW_START_SECS 2

static char cache_dir[400];

static __thread char last_error[192];

const char *plexcache_last_error(void) { return last_error; }

static void set_error(const char *what) { snprintf(last_error, sizeof(last_error), "%s", what ? what : ""); }

// ---------------------------------------------------------------------------
// paths
// ---------------------------------------------------------------------------

void plexcache_set_root(const char *sd_root) {
	static bool registered;
	if (!registered) {
		registered = true;
		streamturn_register_abandon(plexcache_abandon_all);
	}
	if (!sd_root || !*sd_root) {
		cache_dir[0] = '\0';
		return;
	}
	snprintf(cache_dir, sizeof(cache_dir), "%s/%s", sd_root, PLEXCACHE_DIR);
}

bool plexcache_ready(void) { return cache_dir[0] != '\0'; }

const char *plexcache_dir(void) { return cache_dir[0] ? cache_dir : NULL; }

void plexcache_path(const plex_item_t *track, char *out, size_t size) {
	out[0] = '\0';
	if (plexcache_ready()) {
		snprintf(out, size, "%s/%ld.%s", cache_dir, track->id, track->extension);
	}
}

bool plexcache_owns(const char *path) {
	size_t length = strlen(cache_dir);
	return path && length > 0 && strncmp(path, cache_dir, length) == 0 && path[length] == '/';
}

long plexcache_track_id(const char *path) {
	if (!plexcache_owns(path)) {
		return 0;
	}
	char *end = NULL;
	long id = strtol(strrchr(path, '/') + 1, &end, 10);
	return *end == '.' && id > 0 ? id : 0;
}

static void sidecar_path(const char *path, const char *suffix, char *out, size_t size) { snprintf(out, size, "%s.%s", path, suffix); }

static void cover_path(const char *path, char *out, size_t size) {
	const char *dot = strrchr(path, '.');
	snprintf(out, size, "%.*s.jpg", dot ? (int)(dot - path) : (int)strlen(path), path);
}

static bool file_has_content(const char *path) {
	struct stat st;
	return stat(path, &st) == 0 && st.st_size > 0;
}

bool plexcache_complete(const char *path) {
	char marker[SIDECAR_MAX_LEN];
	sidecar_path(path, "partial", marker, sizeof(marker));
	return access(marker, F_OK) != 0 && file_has_content(path);
}

static bool plays_while_growing(const char *path) { return has_extension(path, ".flac") || has_extension(path, ".mp3"); }

static bool ensure_dir(void) {
	char path[sizeof(cache_dir)];
	snprintf(path, sizeof(path), "%s", cache_dir);
	for (char *p = path + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			mkdir(path, 0777);
			*p = '/';
		}
	}
	return mkdir(path, 0777) == 0 || errno == EEXIST;
}

// ---------------------------------------------------------------------------
// size limit
// ---------------------------------------------------------------------------

static pthread_mutex_t protected_lock = PTHREAD_MUTEX_INITIALIZER;
static char protected_paths[PLEXCACHE_PROTECTED_MAX][PATH_MAX_LEN];
static int protected_count;

void plexcache_set_protected(const char *const *paths, int count) {
	pthread_mutex_lock(&protected_lock);
	protected_count = 0;
	for (int i = 0; i < count && protected_count < PLEXCACHE_PROTECTED_MAX; i++) {
		snprintf(protected_paths[protected_count++], PATH_MAX_LEN, "%s", paths[i]);
	}
	pthread_mutex_unlock(&protected_lock);
}

static bool is_protected(const char *path) {
	pthread_mutex_lock(&protected_lock);
	bool found = false;
	for (int i = 0; i < protected_count && !found; i++) {
		found = strcmp(protected_paths[i], path) == 0;
	}
	pthread_mutex_unlock(&protected_lock);
	return found || growfile_is_growing(path);
}

static bool is_audio_name(const char *name) { return name[0] != '.' && !has_extension(name, ".tags") && !has_extension(name, ".jpg") && !has_extension(name, ".partial") && !has_extension(name, ".tmp"); }

// Finds the least recently used removable track and adds up the size of all of them.
static bool find_oldest(char *oldest, size_t size, long long *total) {
	*total = 0;
	oldest[0] = '\0';
	time_t oldest_time = 0;
	DIR *dir = opendir(cache_dir);
	if (!dir) {
		return false;
	}
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		char path[sizeof(cache_dir) + sizeof(entry->d_name) + 2];
		struct stat st;
		snprintf(path, sizeof(path), "%s/%s", cache_dir, entry->d_name);
		if (!is_audio_name(entry->d_name) || stat(path, &st) != 0) {
			continue;
		}
		*total += st.st_size;
		if (!is_protected(path) && (!oldest[0] || st.st_atime < oldest_time)) {
			oldest_time = st.st_atime;
			snprintf(oldest, size, "%s", path);
		}
	}
	closedir(dir);
	return oldest[0] != '\0';
}

static void make_room(long long wanted) {
	char oldest[sizeof(cache_dir) + 264];
	long long total = 0;
	while (find_oldest(oldest, sizeof(oldest), &total) && total + wanted > PLEXCACHE_MAX_BYTES) {
		if (remove(oldest) != 0) {
			return;
		}
	}
}

static void clear_files(void) {
	DIR *dir = plexcache_ready() ? opendir(cache_dir) : NULL;
	if (!dir) {
		return;
	}
	struct dirent *entry;
	while ((entry = readdir(dir)) != NULL) {
		if (entry->d_name[0] != '.') {
			char path[sizeof(cache_dir) + sizeof(entry->d_name) + 2];
			snprintf(path, sizeof(path), "%s/%s", cache_dir, entry->d_name);
			remove(path);
		}
	}
	closedir(dir);
}

void plexcache_clear(void) {
	plexcache_abandon_all();
	clear_files();
}

void plexcache_clear_on_exit(void) { clear_files(); }

// ---------------------------------------------------------------------------
// downloading
// ---------------------------------------------------------------------------

typedef struct {
	long track_id;
	int duration_secs;
	char path[PATH_MAX_LEN];
	char marker[SIDECAR_MAX_LEN];
	http_stream_t stream;
	FILE *file;
	long done;
	long total;
	unsigned generation;
	bool finished;
} download_t;

static pthread_mutex_t active_lock = PTHREAD_MUTEX_INITIALIZER;
static http_stream_t *active_stream;
static long active_track_id;
static bool active_buffered;
static unsigned generation = 1;

static volatile bool network_wanted;
static void (*slow_start_cb)(int seconds);

void plexcache_set_network_wanted(bool wanted) { network_wanted = wanted; }
bool plexcache_network_wanted(void) { return network_wanted; }
void plexcache_set_slow_start_cb(void (*cb)(int seconds)) { slow_start_cb = cb; }

long plexcache_downloading_id(void) {
	pthread_mutex_lock(&active_lock);
	long id = active_track_id;
	pthread_mutex_unlock(&active_lock);
	return id;
}

static bool is_buffered(long track_id) {
	pthread_mutex_lock(&active_lock);
	bool buffered = active_track_id == track_id && active_buffered;
	pthread_mutex_unlock(&active_lock);
	return buffered;
}

bool plexcache_playable(const char *path) { return plexcache_complete(path) || (plays_while_growing(path) && is_buffered(plexcache_track_id(path))); }

void plexcache_abandon_all(void) {
	pthread_mutex_lock(&active_lock);
	generation++;
	if (active_stream) {
		http_stream_wake(active_stream);
	}
	pthread_mutex_unlock(&active_lock);
}

static bool is_abandoned(const download_t *d) {
	pthread_mutex_lock(&active_lock);
	bool abandoned = generation != d->generation;
	pthread_mutex_unlock(&active_lock);
	return abandoned;
}

static void set_active(download_t *d, bool streaming) {
	pthread_mutex_lock(&active_lock);
	active_track_id = d ? d->track_id : 0;
	active_stream = d && streaming ? &d->stream : NULL;
	active_buffered = false;
	pthread_mutex_unlock(&active_lock);
}

// Closes the download, marks the file complete or broken, releases the turn and frees `d`.
static void download_end(download_t *d, bool ok) {
	set_active(NULL, false);
	if (d->file && fclose(d->file) != 0) {
		ok = false;
	}
	http_stream_close(&d->stream);

	ok = ok && d->finished && d->done > 0 && (d->total <= 0 || d->done == d->total);
	if (ok) {
		remove(d->marker);
	}
	growfile_finish(d->path, ok);
	printf("plexcache: %ld %s at %ld KB\n", d->track_id, ok ? "complete" : "stopped", d->done / 1024);
	streamturn_release();
	free(d);
}

// Downloads until `until` bytes have arrived, or to the end when `until` is 0.
static bool download_pump(download_t *d, long until) {
	char buffer[FETCH_CHUNK];
	while (!d->finished && (until == 0 || d->done < until)) {
		if (is_abandoned(d)) {
			set_error(tr("download_cancelled"));
			return false;
		}
		int n = http_stream_read(&d->stream, buffer, (int)sizeof(buffer));
		if (n < 0) {
			set_error(tr("download_interrupted"));
			return false;
		}
		if (n == 0) {
			d->finished = true;
			break;
		}
		if (fwrite(buffer, 1, (size_t)n, d->file) != (size_t)n || fflush(d->file) != 0) {
			set_error(errno == ENOSPC ? tr("card_full") : tr("card_write_failed"));
			return false;
		}
		d->done += n;
		growfile_progress(d->path, d->done);
	}
	return true;
}

static void *download_thread(void *arg) {
	thread_be_background("plex download");
	download_t *d = arg;
	bool ok = download_pump(d, 0);
	download_end(d, ok);
	return NULL;
}

static double seconds_since(const struct timespec *start) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (double)(now.tv_sec - start->tv_sec) + (double)(now.tv_nsec - start->tv_nsec) / 1e9;
}

static long clamp_to_total(const download_t *d, double bytes) { return d->total > 0 && bytes > (double)d->total ? d->total : (long)bytes; }

// How many bytes must be on the card before playback starts, given the measured network rate.
static long prebuffer_bytes(const download_t *d, double network_rate) {
	double wanted = STREAM_PREBUFFER;
	if (d->total > 0 && d->duration_secs > 0) {
		double playback_rate = (double)d->total / d->duration_secs;
		double floor = playback_rate * STREAM_HEAD_SECS;
		double ceiling = playback_rate * STREAM_HEAD_MAX_SECS;
		double deficit = network_rate > 0 ? (double)d->total * (1.0 - network_rate / (playback_rate * 1.2)) : 0;
		double head = deficit > ceiling ? ceiling : deficit;
		wanted = wanted < floor ? floor : wanted;
		wanted = wanted < head ? head : wanted;
	}
	return clamp_to_total(d, wanted);
}

static bool download_head(download_t *d) {
	struct timespec start;
	clock_gettime(CLOCK_MONOTONIC, &start);
	if (!download_pump(d, clamp_to_total(d, STREAM_PROBE))) {
		return false;
	}
	double elapsed = seconds_since(&start);
	double rate = elapsed > 0.3 ? (double)d->done / elapsed : 0;

	bool whole = !plays_while_growing(d->path);
	long wanted = whole ? d->total : prebuffer_bytes(d, rate);
	if (rate > 0 && slow_start_cb && (double)(wanted - d->done) / rate >= SLOW_START_SECS) {
		slow_start_cb((int)((double)(wanted - d->done) / rate));
	}
	return download_pump(d, whole ? 0 : wanted);
}

static bool open_files(download_t *d) {
	FILE *marker = fopen(d->marker, "wb");
	bool marked = marker && fclose(marker) == 0;
	d->file = marked ? fopen(d->path, "wb") : NULL;
	if (!d->file) {
		set_error(errno == ENOSPC ? tr("card_full") : tr("card_write_failed"));
		return false;
	}
	return true;
}

static bool open_stream(download_t *d, const plex_item_t *track) {
	char part[sizeof(track->part_key) + 16];
	char url[PLEX_URL_MAX * 3];
	snprintf(part, sizeof(part), "%s%cdownload=1", track->part_key, strchr(track->part_key, '?') ? '&' : '?');
	if (!plex_url(part, url, sizeof(url)) || !http_stream_open(&d->stream, url, FETCH_TIMEOUT_SECS)) {
		const char *why = http_last_error();
		set_error(why && why[0] ? why : tr("download_failed"));
		return false;
	}
	d->total = d->stream.content_length;
	return true;
}

bool plexcache_start(const plex_item_t *track) {
	set_error("");
	if (!plexcache_ready()) {
		set_error(tr("download_no_card"));
		return false;
	}
	char path[PATH_MAX_LEN];
	plexcache_path(track, path, sizeof(path));
	if (plexcache_playable(path)) {
		return true;
	}
	if (!ensure_dir()) {
		set_error(tr("cache_folder_failed"));
		return false;
	}
	download_t *d = calloc(1, sizeof(*d));
	if (!d) {
		set_error(tr("out_of_memory"));
		return false;
	}
	d->track_id = track->id;
	d->duration_secs = track->duration;
	snprintf(d->path, sizeof(d->path), "%s", path);
	sidecar_path(path, "partial", d->marker, sizeof(d->marker));

	streamturn_acquire();
	pthread_mutex_lock(&active_lock);
	d->generation = generation;
	active_track_id = d->track_id;
	pthread_mutex_unlock(&active_lock);

	if (!open_stream(d, track)) {
		set_active(NULL, false);
		streamturn_release();
		free(d);
		return false;
	}
	make_room(d->total > 0 ? d->total : 0);
	if (!open_files(d)) {
		download_end(d, false);
		return false;
	}
	set_active(d, true);
	growfile_announce(d->path, d->total);

	if (!download_head(d)) {
		download_end(d, false);
		return false;
	}
	if (d->finished) {
		download_end(d, true);
		return plexcache_complete(path);
	}
	pthread_mutex_lock(&active_lock);
	active_buffered = true;
	pthread_mutex_unlock(&active_lock);

	pthread_t thread;
	if (pthread_create(&thread, NULL, download_thread, d) != 0) {
		set_error(tr("cannot_start_the_download"));
		download_end(d, false);
		return false;
	}
	pthread_detach(thread);
	return true;
}

// ---------------------------------------------------------------------------
// tags and cover
// ---------------------------------------------------------------------------

static bool replace_file(const char *path, const void *data, size_t length) {
	char tmp[SIDECAR_MAX_LEN + 8];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) {
		return false;
	}
	bool ok = fwrite(data, 1, length, f) == length;
	ok = fclose(f) == 0 && ok;
	if (!ok || rename(tmp, path) != 0) {
		remove(tmp);
		return false;
	}
	return true;
}

void plexcache_write_tags(const plex_item_t *track) {
	if (!plexcache_ready() || !ensure_dir()) {
		return;
	}
	char path[PATH_MAX_LEN];
	char tags[SIDECAR_MAX_LEN];
	char text[sizeof(plex_item_t)];
	plexcache_path(track, path, sizeof(path));
	sidecar_path(path, "tags", tags, sizeof(tags));
	if (access(tags, F_OK) == 0) {
		return;
	}
	int length = snprintf(text, sizeof(text), "title=%s\nartist=%s\nalbum=%s\nalbum_id=%ld\ntrack=%d\n", track->title, track->artist, track->album, track->album_id, track->number);
	if (length > 0 && (size_t)length < sizeof(text)) {
		replace_file(tags, text, (size_t)length);
	}
}

long plexcache_album_id(const char *path) {
	if (!plexcache_owns(path)) {
		return 0;
	}
	char tags[SIDECAR_MAX_LEN];
	sidecar_path(path, "tags", tags, sizeof(tags));
	FILE *f = fopen(tags, "r");
	if (!f) {
		return 0;
	}
	long id = 0;
	char line[512];
	while (id == 0 && fgets(line, sizeof(line), f)) {
		sscanf(line, "album_id=%ld", &id);
	}
	fclose(f);
	return id;
}

bool plexcache_write_cover(const plex_item_t *track) {
	char path[PATH_MAX_LEN];
	char cover[SIDECAR_MAX_LEN];
	char url[PLEX_URL_MAX * 3];
	plexcache_path(track, path, sizeof(path));
	cover_path(path, cover, sizeof(cover));
	if (!path[0] || file_has_content(cover) || !plex_cover_url(track->thumb, COVER_PX, url, sizeof(url))) {
		return false;
	}
	char *body = NULL;
	size_t length = 0;
	bool ok = http_get(url, &body, &length, COVER_MAX_BYTES, FETCH_TIMEOUT_SECS) && length > 0 && replace_file(cover, body, length);
	free(body);
	return ok;
}
