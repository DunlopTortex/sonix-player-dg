#ifndef PLEXCONTROLLER_H
#define PLEXCONTROLLER_H

// Carries out what Plex apps ask of this player and tells them what it is playing.
// Call once from the GUI thread, after plexplay_init() and before plexremote_init().
void plexcontroller_init(void);

#endif /* PLEXCONTROLLER_H */
