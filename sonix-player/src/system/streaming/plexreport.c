#include "plexreport.h"

#include <pthread.h>
#include <stdio.h>
#include <time.h>

#include "src/system/core/utils.h"
#include "src/system/streaming/plex.h"

#define REPORT_EVERY_SECS 10
#define QUEUE_MAX 8

typedef struct {
	char path[256];
	const char *method;
	plexreport_favourite_cb done;
	long track_id;
	bool wanted;
} message_t;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static message_t queue[QUEUE_MAX];
static int queue_head;
static int queue_count;
static bool started;

static void *report_main(void *arg) {
	(void)arg;
	thread_be_background("plex report");
	for (;;) {
		pthread_mutex_lock(&lock);
		while (queue_count == 0) {
			pthread_cond_wait(&ready, &lock);
		}
		message_t message = queue[queue_head];
		queue_head = (queue_head + 1) % QUEUE_MAX;
		queue_count--;
		pthread_mutex_unlock(&lock);

		bool ok = plex_send(message.method, message.path);
		if (!ok) {
			fprintf(stderr, "plex: report for %ld not sent: %s\n", message.track_id, plex_last_error());
		}
		if (message.done) {
			message.done(message.track_id, message.wanted, ok);
		}
	}
	return NULL;
}

static bool enqueue(const message_t *message) {
	pthread_mutex_lock(&lock);
	if (!started) {
		pthread_t thread;
		started = pthread_create(&thread, NULL, report_main, NULL) == 0;
		if (started) {
			pthread_detach(thread);
		}
	}
	bool queued = started && queue_count < QUEUE_MAX;
	if (queued) {
		queue[(queue_head + queue_count) % QUEUE_MAX] = *message;
		queue_count++;
		pthread_cond_signal(&ready);
	}
	pthread_mutex_unlock(&lock);
	return queued;
}

static void send_timeline(long track_id, plexreport_state_t state, int position_secs, int duration_secs) {
	static const char *const STATES[] = {"stopped", "playing", "paused"};
	message_t message = {.method = "POST", .track_id = track_id};
	snprintf(message.path, sizeof(message.path), "/:/timeline?ratingKey=%ld&key=%%2Flibrary%%2Fmetadata%%2F%ld&state=%s&time=%lld&duration=%lld", track_id, track_id, STATES[state], position_secs * 1000LL, duration_secs * 1000LL);
	enqueue(&message);
}

void plexreport_update(long track_id, plexreport_state_t state, int position_secs, int duration_secs) {
	static long last_id;
	static plexreport_state_t last_state;
	static int last_position;
	static int last_duration;
	static time_t last_sent;

	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);

	if (last_id != 0 && last_id != track_id && last_state != PLEXREPORT_STOPPED) {
		send_timeline(last_id, PLEXREPORT_STOPPED, last_position, last_duration);
	}

	bool changed = track_id != last_id || state != last_state;
	bool due = state == PLEXREPORT_PLAYING && now.tv_sec - last_sent >= REPORT_EVERY_SECS;
	bool never_started = track_id != last_id && state == PLEXREPORT_STOPPED;
	if (track_id != 0 && (changed || due) && !never_started) {
		bool ended = state == PLEXREPORT_STOPPED;
		send_timeline(track_id, state, ended ? last_position : position_secs, ended ? last_duration : duration_secs);
		last_sent = now.tv_sec;
	}

	last_id = track_id;
	last_state = state;
	if (state != PLEXREPORT_STOPPED) {
		last_position = position_secs;
		last_duration = duration_secs;
	}
}

void plexreport_favourite(long track_id, bool wanted, plexreport_favourite_cb done) {
	message_t message = {.method = "PUT", .track_id = track_id, .wanted = wanted, .done = done};
	snprintf(message.path, sizeof(message.path), "/:/rate?key=%ld&identifier=com.plexapp.plugins.library&rating=%d", track_id, wanted ? 10 : -1);
	if (!enqueue(&message) && done) {
		done(track_id, wanted, false);
	}
}
