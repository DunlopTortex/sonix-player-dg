#include "plexcontroller.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/gui.h"
#include "src/gui/streaming/plexplay.h"
#include "src/system/audio/audio.h"
#include "src/system/core/utils.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/plexcontrol.h"
#include "src/system/streaming/plexqueue.h"
#include "src/system/streaming/plexremote.h"
#include "src/system/streaming/plextimeline.h"

#define TICK_MS 250
#define STOPPED_SETTLE_MS 2000
#define STEP_FORWARD_SECS 30
#define STEP_BACK_SECS 10
#define EXTEND_WHEN_LEFT 10

#define LIBRARY_URI "server://%s/com.plexapp.plugins.library%s"

// ---------------------------------------------------------------------------
// GUI thread state
// ---------------------------------------------------------------------------

static plexqueue_t remote_queue;
static unsigned remote_serial; // of the player's queue made from remote_queue
static long extended_around;   // the item the queue was last read around

// What to do once the track starts.
static struct {
	long track_id;
	double seek_secs;
	bool pause;
} on_start;

static uint32_t last_active;
static bool was_active;

static bool plays_remote_queue(void) { return remote_queue.count > 0 && remote_serial == plexplay_queue_serial(); }

// The position in remote_queue of a track, or -1.
static int remote_index(long track_id) {
	for (int i = 0; plays_remote_queue() && i < remote_queue.count; i++) {
		if (remote_queue.items[i].id == track_id) {
			return i;
		}
	}
	return -1;
}

static bool is_shuffled(playback_mode_t mode) { return mode == PLAYBACK_MODE_SHUFFLE || mode == PLAYBACK_MODE_SHUFFLE_REPEAT; }

static int repeat_number(playback_mode_t mode) {
	if (mode == PLAYBACK_MODE_REPEAT_ONE) {
		return 1;
	}
	return mode == PLAYBACK_MODE_REPEAT_ALL || mode == PLAYBACK_MODE_SHUFFLE_REPEAT ? 2 : 0;
}

// ---------------------------------------------------------------------------
// reading queues, on a thread of its own
// ---------------------------------------------------------------------------

typedef struct {
	plexcontrol_command_t command;
	long centre;
} job_t;

typedef struct {
	job_t job;
	bool ok;
	plexqueue_t queue;
	char error[192];
} loaded_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static job_t pending;
static bool have_pending;

static void loaded_async(void *user);

static bool read_queue(const job_t *job, plexqueue_t *out) {
	const plexcontrol_command_t *command = &job->command;
	if (command->action == PLEXCONTROL_REFRESH_QUEUE) {
		return plexqueue_read(command->queue_id, job->centre, false, out);
	}
	if (command->queue_id > 0) {
		return plexqueue_read(command->queue_id, 0, true, out);
	}
	char uri[sizeof(command->uri)];
	snprintf(uri, sizeof(uri), "%s", command->uri);
	if (!uri[0]) {
		char server[PLEX_ID_MAX];
		plex_server_id(server, sizeof(server));
		snprintf(uri, sizeof(uri), LIBRARY_URI, server, command->key);
	}
	return plexqueue_create(uri, command->key, command->shuffle == 1, out);
}

static void *loader_main(void *arg) {
	(void)arg;
	thread_be_background("plex queue");
	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_pending) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending;
		have_pending = false;
		pthread_mutex_unlock(&job_lock);

		loaded_t *loaded = calloc(1, sizeof(*loaded));
		if (!loaded) {
			continue;
		}
		loaded->job = job;
		loaded->ok = read_queue(&job, &loaded->queue);
		snprintf(loaded->error, sizeof(loaded->error), "%s", plex_last_error());
		if (!gui_post(loaded_async, loaded)) {
			plexqueue_free(&loaded->queue);
			free(loaded);
		}
	}
	return NULL;
}

// Asks for a queue. A refresh never takes the place of a request to play.
static void request_queue(const job_t *job) {
	pthread_mutex_lock(&job_lock);
	bool keeps_other = have_pending && pending.command.action == PLEXCONTROL_PLAY_MEDIA && job->command.action == PLEXCONTROL_REFRESH_QUEUE;
	if (!keeps_other) {
		pending = *job;
		have_pending = true;
		pthread_cond_signal(&job_ready);
	}
	pthread_mutex_unlock(&job_lock);
}

static void refresh_queue(long centre) {
	job_t job = {.command = {.action = PLEXCONTROL_REFRESH_QUEUE, .queue_id = remote_queue.id}, .centre = centre};
	request_queue(&job);
}

// ---------------------------------------------------------------------------
// queues that have arrived
// ---------------------------------------------------------------------------

static void adopt_queue(plexqueue_t *queue) {
	plexqueue_free(&remote_queue);
	remote_queue = *queue;
	memset(queue, 0, sizeof(*queue));
	remote_serial = plexplay_queue_serial();
}

static void play_queue(plexqueue_t *queue, const plexcontrol_command_t *command) {
	playback_mode_t mode = playlist_get_mode();
	if (is_shuffled(mode)) {
		playlist_set_mode(mode == PLAYBACK_MODE_SHUFFLE_REPEAT ? PLAYBACK_MODE_REPEAT_ALL : PLAYBACK_MODE_NORMAL);
	}
	if (!plexplay_load(queue->items, queue->count, queue->selected)) {
		return;
	}
	on_start.track_id = queue->items[queue->selected].id;
	on_start.seek_secs = (double)command->offset_ms / 1000.0;
	on_start.pause = command->paused;
	extended_around = 0;
	adopt_queue(queue);
	printf("plexcontroller: playing queue %ld, %d tracks\n", remote_queue.id, remote_queue.count);
}

static void update_queue(plexqueue_t *queue) {
	long track = plexplay_current(NULL);
	int previous = remote_index(track);
	if (previous < 0 || queue->id != remote_queue.id) {
		return;
	}
	int index = -1;
	for (int i = 0; i < queue->count; i++) {
		bool same_item = queue->item_ids[i] == remote_queue.item_ids[previous];
		if (same_item || (index < 0 && queue->items[i].id == track)) {
			index = i;
		}
	}
	if (index >= 0 && plexplay_update(queue->items, queue->count, index)) {
		adopt_queue(queue);
		printf("plexcontroller: queue %ld now has %d tracks\n", remote_queue.id, remote_queue.count);
	}
}

static void tick(void);

static void loaded_async(void *user) {
	loaded_t *loaded = user;
	bool wants_play = loaded->job.command.action == PLEXCONTROL_PLAY_MEDIA;
	if (!loaded->ok) {
		fprintf(stderr, "plexcontroller: cannot read the queue: %s\n", loaded->error);
		if (wants_play) {
			gui_notify_popup(loaded->error);
		}
	} else if (wants_play) {
		play_queue(&loaded->queue, &loaded->job.command);
	} else {
		update_queue(&loaded->queue);
	}
	plexqueue_free(&loaded->queue);
	free(loaded);
	tick();
}

// ---------------------------------------------------------------------------
// commands
// ---------------------------------------------------------------------------

static void seek_to(double seconds) {
	bool waiting = false;
	long track = plexplay_current(&waiting);
	if (seconds < 0) {
		seconds = 0;
	}
	if (waiting || on_start.track_id == track) {
		on_start.track_id = track;
		on_start.seek_secs = seconds;
	} else {
		device_state_seek(seconds);
	}
}

static void step_by(double seconds) {
	double position = 0;
	double total = 0;
	audio_get_progress(&position, &total);
	seek_to(position + seconds);
}

static void set_playing(bool playing) {
	bool waiting = false;
	long track = plexplay_current(&waiting);
	if (waiting || on_start.track_id == track) {
		if (on_start.track_id != track) {
			on_start.seek_secs = 0;
		}
		on_start.track_id = track;
		on_start.pause = !playing;
	} else if ((audio_get_status() == AUDIO_STATUS_PLAYING) != playing) {
		player_key_play_pause();
	}
}

static void skip_to(const plexcontrol_command_t *command) {
	long track = 0;
	if (command->queue_item_id > 0) {
		for (int i = 0; plays_remote_queue() && i < remote_queue.count; i++) {
			if (remote_queue.item_ids[i] == command->queue_item_id) {
				track = remote_queue.items[i].id;
			}
		}
	} else {
		sscanf(command->key, "/library/metadata/%ld", &track);
	}
	if (track == 0 || !plexplay_jump(track)) {
		fprintf(stderr, "plexcontroller: the track to skip to is not in the queue\n");
	}
}

static void set_parameters(const plexcontrol_command_t *command) {
	if (command->volume >= 0) {
		int volume = command->volume > 100 ? 100 : command->volume;
		device_state_change_volume_percent(volume - device_state_get_volume_percent());
		gui_notify_volume(device_state_get_volume_percent());
	}
	if (command->repeat < 0 && command->shuffle < 0) {
		return;
	}
	playback_mode_t mode = playlist_get_mode();
	bool shuffle = command->shuffle >= 0 ? command->shuffle == 1 : is_shuffled(mode);
	int repeat = command->repeat >= 0 ? command->repeat : repeat_number(mode);
	playback_mode_t wanted = shuffle ? PLAYBACK_MODE_SHUFFLE : PLAYBACK_MODE_NORMAL;
	if (repeat == 2) {
		wanted = shuffle ? PLAYBACK_MODE_SHUFFLE_REPEAT : PLAYBACK_MODE_REPEAT_ALL;
	} else if (repeat == 1 && command->shuffle != 1) {
		wanted = PLAYBACK_MODE_REPEAT_ONE;
	}
	if (wanted != mode) {
		playlist_set_mode(wanted);
		device_state_queue_changed();
		player_refresh_now_playing();
	}
}

// Commands that act on the Plex track being played.
static void control_playback(const plexcontrol_command_t *command) {
	bool waiting = false;
	bool playing = false;
	if (plexplay_current(&waiting) == 0) {
		return;
	}
	switch (command->action) {
	case PLEXCONTROL_PLAY:
		set_playing(true);
		break;
	case PLEXCONTROL_PAUSE:
		set_playing(false);
		break;
	case PLEXCONTROL_PLAY_PAUSE:
		playing = on_start.track_id != 0 || waiting ? !on_start.pause : audio_get_status() == AUDIO_STATUS_PLAYING;
		set_playing(!playing);
		break;
	case PLEXCONTROL_STOP:
		plexplay_stop();
		was_active = false;
		on_start.track_id = 0;
		break;
	case PLEXCONTROL_NEXT:
		player_key_next();
		break;
	case PLEXCONTROL_PREVIOUS:
		player_key_prev();
		break;
	case PLEXCONTROL_SKIP_TO:
		skip_to(command);
		break;
	case PLEXCONTROL_SEEK:
		seek_to((double)command->offset_ms / 1000.0);
		break;
	case PLEXCONTROL_STEP_FORWARD:
		step_by(STEP_FORWARD_SECS);
		break;
	case PLEXCONTROL_STEP_BACK:
		step_by(-STEP_BACK_SECS);
		break;
	default:
		break;
	}
}

static void command_async(void *user) {
	plexcontrol_command_t *command = user;
	job_t job = {.command = *command};
	switch (command->action) {
	case PLEXCONTROL_PLAY_MEDIA:
		request_queue(&job);
		break;
	case PLEXCONTROL_REFRESH_QUEUE:
		if (plays_remote_queue()) {
			refresh_queue(0);
		}
		break;
	case PLEXCONTROL_SET_PARAMETERS:
		set_parameters(command);
		break;
	default:
		control_playback(command);
		break;
	}
	free(command);
	tick();
}

static void other_server_async(void *user) {
	(void)user;
	gui_notify_popup("plex_remote_other_server");
}

// Runs on the control service's thread.
static bool accept_command(const plexcontrol_command_t *command) {
	if (command->action == PLEXCONTROL_PLAY_MEDIA) {
		char server[PLEX_ID_MAX];
		plex_server_id(server, sizeof(server));
		if (command->server_id[0] && server[0] && strcmp(command->server_id, server) != 0) {
			fprintf(stderr, "plexcontroller: asked to play from a server that is not the chosen one\n");
			gui_post(other_server_async, NULL);
			return false;
		}
		if (command->queue_id <= 0 && !command->uri[0] && strncmp(command->key, "/library/", 9) != 0) {
			fprintf(stderr, "plexcontroller: asked to play without saying what\n");
			return false;
		}
	}
	plexcontrol_command_t *copy = malloc(sizeof(*copy));
	if (!copy) {
		return false;
	}
	*copy = *command;
	if (!gui_post(command_async, copy)) {
		free(copy);
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// following playback
// ---------------------------------------------------------------------------

// Seeks and pauses the track a command started, once it plays.
static void finish_start(long track, bool waiting) {
	if (on_start.track_id == 0 || waiting) {
		return;
	}
	if (on_start.track_id != track) {
		on_start.track_id = 0;
		return;
	}
	double position = 0;
	double total = 0;
	audio_get_progress(&position, &total);
	if (audio_get_status() != AUDIO_STATUS_PLAYING || total <= 0) {
		return;
	}
	on_start.track_id = 0;
	if (on_start.seek_secs > 0) {
		device_state_seek(on_start.seek_secs);
	}
	if (on_start.pause) {
		player_key_play_pause();
	}
}

// Reads more of a long queue when little of what was read is left.
static void extend_queue(long track) {
	int index = remote_index(track);
	if (index < 0 || !remote_queue.partial || playlist_count() - playlist_current_index() > EXTEND_WHEN_LEFT || is_shuffled(playlist_get_mode())) {
		return;
	}
	if (extended_around != remote_queue.item_ids[index]) {
		extended_around = remote_queue.item_ids[index];
		refresh_queue(extended_around);
	}
}

static plextimeline_state_t playback_state(long track, bool waiting) {
	if (track == 0) {
		return PLEXTIMELINE_STOPPED;
	}
	if (waiting) {
		return PLEXTIMELINE_BUFFERING;
	}
	audio_status_t status = audio_get_status();
	return status == AUDIO_STATUS_PLAYING ? PLEXTIMELINE_PLAYING : status == AUDIO_STATUS_PAUSED ? PLEXTIMELINE_PAUSED : PLEXTIMELINE_STOPPED;
}

static void publish(long track, plextimeline_state_t state) {
	playback_mode_t mode = playlist_get_mode();
	plextimeline_t timeline = {
		.state = state,
		.volume = device_state_get_volume_percent(),
		.repeat = repeat_number(mode),
		.shuffle = is_shuffled(mode),
	};
	if (state != PLEXTIMELINE_STOPPED) {
		double position = 0;
		double total = 0;
		if (state != PLEXTIMELINE_BUFFERING) {
			audio_get_progress(&position, &total);
		}
		int index = remote_index(track);
		timeline.track_id = track;
		timeline.position_ms = (int64_t)(position * 1000);
		timeline.duration_ms = index >= 0 ? remote_queue.items[index].duration * 1000LL : (int64_t)(total * 1000);
		timeline.has_next = !playlist_at_end() || timeline.repeat == 2;
		if (index >= 0) {
			timeline.queue_id = remote_queue.id;
			timeline.queue_version = remote_queue.version;
			timeline.queue_item_id = remote_queue.item_ids[index];
		}
	}
	plextimeline_publish(&timeline);
}

static void tick(void) {
	bool waiting = false;
	long track = plexplay_current(&waiting);
	finish_start(track, waiting);
	extend_queue(track);

	plextimeline_state_t state = playback_state(track, waiting);
	if (state != PLEXTIMELINE_STOPPED) {
		last_active = lv_tick_get();
		was_active = true;
	} else if (was_active && track != 0 && lv_tick_elaps(last_active) < STOPPED_SETTLE_MS) {
		return;
	} else {
		was_active = false;
	}
	publish(track, state);
}

static void tick_cb(lv_timer_t *timer) {
	(void)timer;
	if (plexremote_active()) {
		tick();
	}
}

void plexcontroller_init(void) {
	pthread_t thread;
	if (pthread_create(&thread, NULL, loader_main, NULL) != 0) {
		fprintf(stderr, "plexcontroller: cannot start the queue thread\n");
		return;
	}
	pthread_detach(thread);
	plexcontrol_set_handler(accept_command);
	lv_timer_create(tick_cb, TICK_MS, NULL);
}
