#ifndef PLEXCONTROL_H
#define PLEXCONTROL_H

#include <stdbool.h>

// The HTTP service Plex apps on the local network use to identify this player
// and ask what it is playing. Playback commands are refused.

#define PLEXCONTROL_PORT 32500

// Starts serving. True when already running. False when the port is not available.
bool plexcontrol_start(void);

// Stops serving and waits for the service thread to end.
void plexcontrol_stop(void);

#endif /* PLEXCONTROL_H */
