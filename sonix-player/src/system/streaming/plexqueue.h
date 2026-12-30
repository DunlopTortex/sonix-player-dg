#ifndef PLEXQUEUE_H
#define PLEXQUEUE_H

#include <stdbool.h>

#include "src/system/streaming/plexlibrary.h"

// Play queues kept by the Plex server, which Plex apps build and edit.

typedef struct {
	long id;
	long version;
	int selected; // index of the track to play
	int count;
	bool partial; // the server's queue has more items
	plex_item_t *items;
	long *item_ids; // the queue's own id of each item
} plexqueue_t;

// Reads the part of queue `id` around item `centre`, or around the selected item when 0.
// `own` makes this player the queue's owner. Blocks. False on error, see plex_last_error().
bool plexqueue_read(long id, long centre, bool own, plexqueue_t *out);

// Makes a queue of what `uri` names, starting from the item `key` when not empty. Blocks.
bool plexqueue_create(const char *uri, const char *key, bool shuffle, plexqueue_t *out);

void plexqueue_free(plexqueue_t *queue);

#endif /* PLEXQUEUE_H */
