#ifndef PLEXREMOTE_H
#define PLEXREMOTE_H

#include <stdbool.h>
#include <stddef.h>

// Registers this player with the Plex account so that Plex apps on the same
// network list it, and runs the service they talk to (plexcontrol.h).

// Starts the background thread. Call once, after plex_init() and wifi_init().
void plexremote_init(void);

bool plexremote_enabled(void);
void plexremote_set_enabled(bool enabled);

// Re-reads the sign-in state. Call after signing in or out.
void plexremote_sync(void);

// True while the switch is on and an account is signed in.
bool plexremote_active(void);

// Writes the current state as translated text. Empty when not active.
void plexremote_status(char *out, size_t size);

#endif /* PLEXREMOTE_H */
