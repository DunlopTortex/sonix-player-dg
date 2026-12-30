#ifndef PLEXREPORT_H
#define PLEXREPORT_H

#include <stdbool.h>

// Tells the Plex server what is playing and what is a favourite, from its own thread.

typedef enum {
	PLEXREPORT_STOPPED = 0,
	PLEXREPORT_PLAYING,
	PLEXREPORT_PAUSED,
} plexreport_state_t;

// The current playback state. `track_id` is 0 when no Plex track is loaded.
// Call about once a second from the GUI thread; only changes and periodic
// updates reach the server.
void plexreport_update(long track_id, plexreport_state_t state, int position_secs, int duration_secs);

// Sets or clears the track's favourite rating. `done` runs on the report thread.
typedef void (*plexreport_favourite_cb)(long track_id, bool wanted, bool ok);
void plexreport_favourite(long track_id, bool wanted, plexreport_favourite_cb done);

#endif /* PLEXREPORT_H */
