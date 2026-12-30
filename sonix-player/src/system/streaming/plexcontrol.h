#ifndef PLEXCONTROL_H
#define PLEXCONTROL_H

#include <stdbool.h>

// The HTTP service Plex apps on the local network use to identify this player,
// ask what it is playing (plextimeline.h) and control it.

#define PLEXCONTROL_PORT 32500

typedef enum {
	PLEXCONTROL_PLAY_MEDIA = 0,
	PLEXCONTROL_REFRESH_QUEUE,
	PLEXCONTROL_PLAY,
	PLEXCONTROL_PAUSE,
	PLEXCONTROL_PLAY_PAUSE,
	PLEXCONTROL_STOP,
	PLEXCONTROL_NEXT,
	PLEXCONTROL_PREVIOUS,
	PLEXCONTROL_SKIP_TO,
	PLEXCONTROL_SEEK,
	PLEXCONTROL_STEP_FORWARD,
	PLEXCONTROL_STEP_BACK,
	PLEXCONTROL_SET_PARAMETERS,
} plexcontrol_action_t;

// Text is empty, ids are 0 and numbers are -1 when the request leaves them out.
typedef struct {
	plexcontrol_action_t action;
	char server_id[64];
	char uri[640]; // what to make a queue of
	char key[192]; // the track to start from
	long queue_id;
	long queue_item_id;
	long offset_ms; // 0 when left out
	bool paused;
	int volume; // 0-100
	int repeat; // 0 off, 1 the track, 2 the queue
	int shuffle;
} plexcontrol_command_t;

// Runs on the service thread and must not block. False when the command cannot be carried out.
typedef bool (*plexcontrol_handler_t)(const plexcontrol_command_t *command);

// Call before the service starts.
void plexcontrol_set_handler(plexcontrol_handler_t handler);

// Starts serving. True when already running. False when the port is not available.
bool plexcontrol_start(void);

// Stops serving and waits for the service thread to end.
void plexcontrol_stop(void);

#endif /* PLEXCONTROL_H */
