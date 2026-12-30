#include "plextimeline.h"

#include <pthread.h>
#include <stdio.h>
#include <time.h>

#include "src/system/streaming/plex.h"

#define JUMP_MS 2500

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static plextimeline_t current;
static int64_t published_at;
static unsigned revision;

static int64_t now_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// True when `next` is not where playback would have got to since the last publish.
static bool has_jumped(const plextimeline_t *next, int64_t now) {
	int64_t expected = current.position_ms + (current.state == PLEXTIMELINE_PLAYING ? now - published_at : 0);
	int64_t difference = next->position_ms - expected;
	return difference > JUMP_MS || difference < -JUMP_MS;
}

void plextimeline_publish(const plextimeline_t *timeline) {
	int64_t now = now_ms();
	pthread_mutex_lock(&lock);
	bool same = timeline->state == current.state && timeline->track_id == current.track_id && timeline->volume == current.volume &&
				timeline->repeat == current.repeat && timeline->shuffle == current.shuffle && timeline->has_next == current.has_next &&
				timeline->queue_id == current.queue_id && timeline->queue_version == current.queue_version &&
				timeline->queue_item_id == current.queue_item_id;
	if (!same || has_jumped(timeline, now)) {
		revision++;
	}
	current = *timeline;
	published_at = now;
	pthread_mutex_unlock(&lock);
}

unsigned plextimeline_revision(void) {
	pthread_mutex_lock(&lock);
	unsigned value = revision;
	pthread_mutex_unlock(&lock);
	return value;
}

// Writes the attributes that describe the loaded track, its server and its queue.
static void track_attributes(const plextimeline_t *t, char *out, size_t size) {
	char server[PLEX_ID_MAX];
	char protocol[8];
	char address[128];
	int port = 0;
	plex_server_id(server, sizeof(server));
	plex_server_address(protocol, sizeof(protocol), address, sizeof(address), &port);

	int used = snprintf(out, size,
						" time=\"%lld\" duration=\"%lld\" key=\"/library/metadata/%ld\" ratingKey=\"%ld\""
						" machineIdentifier=\"%s\" protocol=\"%s\" address=\"%s\" port=\"%d\"",
						(long long)t->position_ms, (long long)t->duration_ms, t->track_id, t->track_id, server, protocol, address, port);
	if (t->queue_id > 0 && used > 0 && (size_t)used < size) {
		snprintf(out + used, size - (size_t)used, " playQueueID=\"%ld\" playQueueVersion=\"%ld\" playQueueItemID=\"%ld\" containerKey=\"/playQueues/%ld\"", t->queue_id, t->queue_version, t->queue_item_id, t->queue_id);
	}
}

void plextimeline_xml(long command_id, char *out, size_t size) {
	static const char *const STATES[] = {"stopped", "buffering", "playing", "paused"};
	pthread_mutex_lock(&lock);
	plextimeline_t t = current;
	pthread_mutex_unlock(&lock);

	char track[768] = "";
	if (t.track_id > 0) {
		track_attributes(&t, track, sizeof(track));
	}
	snprintf(out, size,
			 "<?xml version=\"1.0\" encoding=\"UTF-8\"?><MediaContainer commandID=\"%ld\" location=\"navigation\">"
			 "<Timeline type=\"music\" itemType=\"music\" state=\"%s\" volume=\"%d\" shuffle=\"%d\" repeat=\"%d\"%s"
			 " controllable=\"volume,repeat,shuffle,skipPrevious,seekTo,stepBack,stepForward,stop,playPause%s\"/>"
			 "<Timeline type=\"video\" state=\"stopped\"/><Timeline type=\"photo\" state=\"stopped\"/></MediaContainer>",
			 command_id, STATES[t.state], t.volume, t.shuffle, t.repeat, track, t.has_next ? ",skipNext" : "");
}
