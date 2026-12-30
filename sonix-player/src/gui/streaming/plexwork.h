#ifndef PLEXWORK_H
#define PLEXWORK_H

#include <stdbool.h>

// One background thread for the Plex pages' requests.

// Runs work(context) on the worker and then done(context) on the GUI thread.
// False when too many jobs are already waiting; neither function is called then.
bool plexwork_run(void (*work)(void *context), void (*done)(void *context), void *context);

#endif /* PLEXWORK_H */
