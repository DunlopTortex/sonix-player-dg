#ifndef PLEXTIMELINE_H
#define PLEXTIMELINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What this player tells Plex apps about its playback. Safe from any thread.

typedef enum {
	PLEXTIMELINE_STOPPED = 0,
	PLEXTIMELINE_BUFFERING,
	PLEXTIMELINE_PLAYING,
	PLEXTIMELINE_PAUSED,
} plextimeline_state_t;

typedef struct {
	plextimeline_state_t state;
	long track_id; // 0 when no Plex track is loaded
	int64_t position_ms;
	int64_t duration_ms;
	int volume; // 0-100
	int repeat; // as Plex numbers it: 0 off, 1 the track, 2 the queue
	bool shuffle;
	bool has_next;
	long queue_id; // the Plex play queue being played, or 0
	long queue_version;
	long queue_item_id;
} plextimeline_t;

void plextimeline_publish(const plextimeline_t *timeline);

// Changes with everything published except playback moving on at its normal pace.
unsigned plextimeline_revision(void);

// Writes the reply to a timeline request.
void plextimeline_xml(long command_id, char *out, size_t size);

#endif /* PLEXTIMELINE_H */
