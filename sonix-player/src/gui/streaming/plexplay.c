#include "plexplay.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/gui.h"
#include "src/gui/shell/switcher.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/plexcache.h"
#include "src/system/streaming/plexreport.h"
#include "src/system/streaming/radio.h"
#include "src/system/streaming/streamturn.h"

#define PREFETCH_AHEAD 2
#define WATCH_MS 1000
#define RETRY_MS 5000
#define ATTEMPTS_MAX 3
#define TRACK_PATH_MAX 512

// ---------------------------------------------------------------------------
// the queued tracks, shared with the fetch thread
// ---------------------------------------------------------------------------

typedef struct {
	plex_item_t item;
	// GUI thread only.
	int failures;
	uint32_t failed_at;
	bool started;
} queued_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wanted_changed = PTHREAD_COND_INITIALIZER;
static queued_t *queued;
static int queued_count;
static unsigned queue_serial;
static long wanted_id;

// GUI thread only.
static bool waiting;

// Finds a queued track by id. Call with the lock held or from the GUI thread.
static queued_t *find_queued(long id) {
	for (int i = 0; i < queued_count; i++) {
		if (queued[i].item.id == id) {
			return &queued[i];
		}
	}
	return NULL;
}

static void note_failure(queued_t *track) {
	track->started = false;
	track->failures++;
	track->failed_at = lv_tick_get();
}

static void want_track(long id) {
	pthread_mutex_lock(&lock);
	if (wanted_id != id) {
		wanted_id = id;
		pthread_cond_signal(&wanted_changed);
	}
	pthread_mutex_unlock(&lock);
}

static bool is_wanted(long id) {
	pthread_mutex_lock(&lock);
	bool wanted = wanted_id == id;
	pthread_mutex_unlock(&lock);
	return wanted;
}

// Clears the request for `id`. False when another track is wanted by now.
static bool take_wanted(long id) {
	pthread_mutex_lock(&lock);
	bool wanted = wanted_id == id;
	if (wanted) {
		wanted_id = 0;
	}
	pthread_mutex_unlock(&lock);
	return wanted;
}

// ---------------------------------------------------------------------------
// resuming once a track has arrived
// ---------------------------------------------------------------------------

static bool current_queue_path(char *out, size_t size) {
	int index = playlist_current_index();
	return index >= 0 && playlist_path_at(index, out, size);
}

static void resume_if_waiting(void) {
	char path[TRACK_PATH_MAX];
	if (!waiting || wifitransfer_get_enabled() || !current_queue_path(path, sizeof(path)) || !plexcache_owns(path) || !plexcache_playable(path)) {
		return;
	}
	waiting = false;
	device_state_play_queue_index(playlist_current_index());
	player_refresh_now_playing();
}

typedef struct {
	long id;
	bool ok;
	char error[192];
} fetched_t;

static void fetched_async(void *user) {
	fetched_t *result = user;
	queued_t *track = find_queued(result->id);
	if (track && result->ok) {
		track->started = true;
		resume_if_waiting();
	} else if (track) {
		note_failure(track);
		char path[TRACK_PATH_MAX];
		bool holds_playback = waiting && current_queue_path(path, sizeof(path)) && plexcache_track_id(path) == result->id;
		if (holds_playback && track->failures >= ATTEMPTS_MAX) {
			waiting = false;
			gui_notify_popup(result->error[0] ? result->error : tr("download_failed"));
		}
	}
	free(result);
}

static void cover_async(void *user) {
	char path[TRACK_PATH_MAX];
	audio_get_current_file(path, sizeof(path));
	if (plexcache_track_id(path) == (long)(intptr_t)user) {
		player_refresh_now_playing();
	}
}

static void post_fetched(long id, bool ok) {
	fetched_t *result = calloc(1, sizeof(*result));
	if (!result) {
		return;
	}
	result->id = id;
	result->ok = ok;
	snprintf(result->error, sizeof(result->error), "%s", plexcache_last_error());
	if (!gui_post(fetched_async, result)) {
		free(result);
	}
}

// ---------------------------------------------------------------------------
// the fetch thread
// ---------------------------------------------------------------------------

// Writes the tags of every queued track, stopping when the queue is replaced.
static void write_queue_tags(unsigned serial) {
	for (int i = 0;; i++) {
		pthread_mutex_lock(&lock);
		bool more = serial == queue_serial && i < queued_count;
		plex_item_t track;
		if (more) {
			track = queued[i].item;
		}
		pthread_mutex_unlock(&lock);
		if (!more) {
			return;
		}
		plexcache_write_tags(&track);
	}
}

static void fetch_track(const plex_item_t *track) {
	streamturn_wait_idle();
	if (!is_wanted(track->id)) {
		return;
	}
	bool ok = plexcache_start(track);
	if (!take_wanted(track->id) && !ok) {
		return;
	}
	post_fetched(track->id, ok);
	if (ok && plexcache_write_cover(track)) {
		gui_post(cover_async, (void *)(intptr_t)track->id);
	}
}

static void *fetch_main(void *arg) {
	(void)arg;
	thread_be_background("plex fetch");
	unsigned tagged_serial = 0;
	for (;;) {
		pthread_mutex_lock(&lock);
		while (wanted_id == 0 && tagged_serial == queue_serial) {
			pthread_cond_wait(&wanted_changed, &lock);
		}
		unsigned serial = queue_serial;
		long id = wanted_id;
		queued_t *found = id ? find_queued(id) : NULL;
		plex_item_t track;
		if (found) {
			track = found->item;
		} else {
			wanted_id = 0;
		}
		pthread_mutex_unlock(&lock);

		if (found) {
			fetch_track(&track);
		}
		if (serial != tagged_serial) {
			write_queue_tags(serial);
			tagged_serial = serial;
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// playback hooks
// ---------------------------------------------------------------------------

static void downloading_async(void *user) {
	(void)user;
	gui_notify_popup("downloading");
}

static void download_failed_async(void *user) {
	(void)user;
	gui_notify_popup("download_failed");
}

static void slow_start_async(void *user) {
	if (!waiting) {
		return;
	}
	char message[128];
	snprintf(message, sizeof(message), tr("stream_slow_connection"), (int)(intptr_t)user);
	gui_notify_popup(message);
}

static void on_slow_start(int seconds) { gui_post(slow_start_async, (void *)(intptr_t)seconds); }

// Answers whether `path` can play now, and fetches it when it cannot.
static bool prepare_track(const char *path) {
	if (!plexcache_owns(path) || plexcache_playable(path)) {
		waiting = false;
		return true;
	}
	long id = plexcache_track_id(path);
	queued_t *track = find_queued(id);
	if (!track) {
		waiting = false;
		gui_post(download_failed_async, NULL);
		return false;
	}
	plexcache_set_network_wanted(true);
	waiting = true;
	track->failures = 0;
	track->started = false;
	device_state_stop();
	if (plexcache_downloading_id() != id) {
		streamturn_abandon_all();
	}
	want_track(id);
	gui_post(downloading_async, NULL);
	return false;
}

// The first track of the window that still has to be fetched, or 0.
static long next_to_fetch(void) {
	int current = playlist_current_index();
	int count = playlist_count();
	for (int i = current; current >= 0 && i <= current + PREFETCH_AHEAD && i < count; i++) {
		char path[TRACK_PATH_MAX];
		if (!playlist_path_at(i, path, sizeof(path)) || !plexcache_owns(path) || plexcache_complete(path)) {
			continue;
		}
		long id = plexcache_track_id(path);
		queued_t *track = find_queued(id);
		bool downloading = plexcache_downloading_id() == id;
		if (!track || (downloading && plexcache_playable(path))) {
			continue;
		}
		if (track->started && !downloading) {
			note_failure(track);
		}
		bool resting = track->failures >= ATTEMPTS_MAX || (track->failures > 0 && lv_tick_elaps(track->failed_at) < RETRY_MS);
		if (!resting) {
			return id;
		}
		if (waiting && i == current) {
			return 0;
		}
	}
	return 0;
}

static void protect_queue(void) {
	static char paths[PLEXCACHE_PROTECTED_MAX][TRACK_PATH_MAX];
	const char *pointers[PLEXCACHE_PROTECTED_MAX];
	int count = 0;
	int total = playlist_count();
	for (int i = playlist_current_index(); i >= 0 && i < total && count < PLEXCACHE_PROTECTED_MAX; i++) {
		if (playlist_path_at(i, paths[count], sizeof(paths[0]))) {
			pointers[count] = paths[count];
			count++;
		}
	}
	plexcache_set_protected(pointers, count);
}

static void report_playback(void) {
	device_state_t state;
	device_state_get(&state);
	long id = state.live ? 0 : plexcache_track_id(state.current_file);
	plexreport_state_t now = state.status == AUDIO_STATUS_PLAYING ? PLEXREPORT_PLAYING : state.status == AUDIO_STATUS_PAUSED ? PLEXREPORT_PAUSED : PLEXREPORT_STOPPED;
	plexreport_update(id, now, (int)state.progress_current_secs, (int)state.progress_total_secs);
}

static void watch_cb(lv_timer_t *timer) {
	(void)timer;
	report_playback();
	if (queued_count == 0) {
		return;
	}

	char path[TRACK_PATH_MAX];
	bool ours = !playlist_is_library_backed() && current_queue_path(path, sizeof(path)) && plexcache_owns(path);
	if (!ours || wifitransfer_get_enabled()) {
		waiting = false;
		plexcache_set_protected(NULL, 0);
		plexcache_set_network_wanted(false);
		want_track(0);
		return;
	}
	protect_queue();
	resume_if_waiting();
	long next = next_to_fetch();
	if (next != 0 || !waiting) {
		want_track(next);
	}
	plexcache_set_network_wanted(next != 0 || waiting);
}

// ---------------------------------------------------------------------------
// starting and favourites
// ---------------------------------------------------------------------------

static void replace_queue(queued_t *items, int count) {
	pthread_mutex_lock(&lock);
	free(queued);
	queued = items;
	queued_count = count;
	queue_serial++;
	wanted_id = 0;
	pthread_cond_signal(&wanted_changed);
	pthread_mutex_unlock(&lock);
}

typedef struct {
	queued_t *tracks;
	char (*paths)[TRACK_PATH_MAX];
	const char **pointers;
	int count;
	int start;
} playable_t;

// Collects the playable tracks among `items`. The caller frees `paths` and `pointers`. False when out of memory.
static bool collect_playable(const plex_item_t *items, int count, int index, playable_t *out) {
	memset(out, 0, sizeof(*out));
	out->tracks = calloc((size_t)count, sizeof(*out->tracks));
	out->paths = malloc((size_t)count * sizeof(*out->paths));
	out->pointers = malloc((size_t)count * sizeof(*out->pointers));
	if (!out->tracks || !out->paths || !out->pointers) {
		free(out->tracks);
		free(out->paths);
		free(out->pointers);
		return false;
	}
	for (int i = 0; i < count; i++) {
		if (!items[i].playable) {
			continue;
		}
		if (i == index) {
			out->start = out->count;
		}
		out->tracks[out->count].item = items[i];
		plexcache_path(&items[i], out->paths[out->count], sizeof(out->paths[0]));
		out->pointers[out->count] = out->paths[out->count];
		out->count++;
	}
	return true;
}

bool plexplay_load(const plex_item_t *items, int count, int index) {
	if (index < 0 || index >= count || !items[index].playable) {
		gui_notify_popup("plex_format_unsupported");
		return false;
	}
	if (!plexcache_ready()) {
		gui_notify_popup("download_no_card");
		return false;
	}
	playable_t playable;
	if (!collect_playable(items, count, index, &playable)) {
		gui_notify_popup("out_of_memory");
		return false;
	}
	plexcache_write_tags(&items[index]);
	replace_queue(playable.tracks, playable.count);
	device_state_play_list(playable.pointers, playable.count, playable.start);
	free(playable.paths);
	free(playable.pointers);
	player_refresh_now_playing();
	return true;
}

void plexplay_start(const plex_item_t *items, int count, int index) {
	if (plexplay_load(items, count, index)) {
		switch_screen(player_screen);
	}
}

// Takes every track but the current one out of the player's queue.
static bool keep_current_only(void) {
	int count = playlist_count();
	int current = playlist_current_index();
	if (count <= 1) {
		return count == 1;
	}
	int *others = malloc((size_t)count * sizeof(*others));
	if (!others) {
		return false;
	}
	int total = 0;
	for (int i = 0; i < count; i++) {
		if (i != current) {
			others[total++] = i;
		}
	}
	bool removed = playlist_remove(others, total);
	free(others);
	return removed;
}

bool plexplay_update(const plex_item_t *items, int count, int index) {
	playable_t playable;
	if (index < 0 || index >= count || items[index].id != plexplay_current(NULL) || !collect_playable(items, count, index, &playable)) {
		return false;
	}
	bool kept = keep_current_only();
	for (int i = 0; kept && i < playable.count; i++) {
		if (i != playable.start) {
			playlist_insert_at(playable.pointers[i], i);
		}
	}
	free(playable.paths);
	free(playable.pointers);
	if (!kept) {
		free(playable.tracks);
		return false;
	}
	replace_queue(playable.tracks, playable.count);
	device_state_queue_changed();
	return true;
}

long plexplay_current(bool *is_waiting) {
	char path[TRACK_PATH_MAX];
	char loaded[TRACK_PATH_MAX];
	audio_get_current_file(loaded, sizeof(loaded));
	bool ours = !radio_is_active() && !playlist_is_library_backed() && current_queue_path(path, sizeof(path)) && plexcache_owns(path);
	ours = ours && (waiting || !loaded[0] || strcmp(loaded, path) == 0);
	if (is_waiting) {
		*is_waiting = ours && waiting;
	}
	return ours ? plexcache_track_id(path) : 0;
}

unsigned plexplay_queue_serial(void) { return queue_serial; }

bool plexplay_jump(long track_id) {
	int count = playlist_count();
	for (int i = 0; plexplay_current(NULL) != 0 && i < count; i++) {
		char path[TRACK_PATH_MAX];
		if (playlist_path_at(i, path, sizeof(path)) && plexcache_track_id(path) == track_id) {
			device_state_play_queue_index(i);
			player_refresh_now_playing();
			return true;
		}
	}
	return false;
}

void plexplay_stop(void) {
	waiting = false;
	device_state_stop();
	player_refresh_now_playing();
}

void plexplay_reset(void) {
	char path[TRACK_PATH_MAX];
	if (current_queue_path(path, sizeof(path)) && plexcache_owns(path)) {
		device_state_stop();
		playlist_clear();
	}
	waiting = false;
	plexcache_set_network_wanted(false);
	replace_queue(NULL, 0);
}

bool plexplay_is_favourite(const char *path) {
	pthread_mutex_lock(&lock);
	const queued_t *track = find_queued(plexcache_track_id(path));
	bool favourite = track && track->item.favourite;
	pthread_mutex_unlock(&lock);
	return favourite;
}

static void mark_favourite(long id, bool favourite) {
	pthread_mutex_lock(&lock);
	for (int i = 0; i < queued_count; i++) {
		if (queued[i].item.id == id) {
			queued[i].item.favourite = favourite;
		}
	}
	pthread_mutex_unlock(&lock);
}

static void favourite_failed_async(void *user) {
	(void)user;
	player_refresh_now_playing();
	gui_notify_popup("plex_favourite_failed");
}

static void favourite_done(long track_id, bool wanted, bool ok) {
	if (!ok) {
		mark_favourite(track_id, !wanted);
		gui_post(favourite_failed_async, NULL);
	}
}

void plexplay_toggle_favourite(const char *path) {
	long id = plexcache_track_id(path);
	if (id == 0) {
		return;
	}
	bool wanted = !plexplay_is_favourite(path);
	mark_favourite(id, wanted);
	plexreport_favourite(id, wanted, favourite_done);
}

void plexplay_init(void) {
	pthread_t thread;
	if (pthread_create(&thread, NULL, fetch_main, NULL) == 0) {
		pthread_detach(thread);
	}
	plexcache_set_slow_start_cb(on_slow_start);
	device_state_add_prepare_cb(prepare_track);
	lv_timer_create(watch_cb, WATCH_MS, NULL);
}
