#ifndef STREAMDROP_H
#define STREAMDROP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// "Stream to device": files the SonixLink app sends to be played once.
//
// They are copied whole to a hidden folder of the card, played from there as a
// queue of their own, and deleted when the player has finished with them:
//
//     <card>/.local/sonixlink-stream/<session>/<index>/<name>
//
// One session is one "Stream" tapped in the app. Each file has a folder of its
// own, so two files of the same name do not meet and an untagged one is still
// shown under the name it had on the phone.
//
// A session is kept while it is arriving and while the queue is playing it.
// Everything else under the folder is swept: a session the queue has moved on
// from, one that was cancelled or abandoned halfway, and whatever a flat
// battery left behind.
//
// Threading. The SonixLink worker receives the files and does the deleting; the
// interface only says which session it is playing.

#define STREAMDROP_SESSION_MAX 40
#define STREAMDROP_FILES_MAX 1000

// The card's root. Called once at startup.
void streamdrop_set_root(const char *sd_root);

// The folder everything is under, NULL without a card.
const char *streamdrop_dir(void);

// Whether `path` is one of these files: not something to remember across a
// reboot, to write into the history or to keep a waveform of.
bool streamdrop_owns(const char *path);

typedef enum {
	STREAMDROP_OK = 0,
	STREAMDROP_BAD_REQUEST, // a session, index or name that will not do
	STREAMDROP_BUSY,		// another session is arriving right now
	STREAMDROP_NO_CARD,		// nowhere to write, or not writable
	STREAMDROP_FULL,
	STREAMDROP_IO_ERROR,
} streamdrop_result_t;

// ---------------------------------------------------------------------------
// SonixLink's worker thread
// ---------------------------------------------------------------------------

// Opens a session that will hold `bytes` in all.
streamdrop_result_t streamdrop_begin(const char *session, uint64_t bytes);

// One file on its way in. Ended by exactly one of finish() and abort(), which
// free it; a file cut short is deleted.
typedef struct streamdrop_file streamdrop_file_t;
streamdrop_result_t streamdrop_open(const char *session, int index, const char *name, streamdrop_file_t **out);
bool streamdrop_write(streamdrop_file_t *file, const void *data, size_t len);
bool streamdrop_finish(streamdrop_file_t *file);
void streamdrop_abort(streamdrop_file_t *file);

// The session's files in order, one NUL-ended path after another in one block
// for the caller to free. Returns how many.
int streamdrop_collect(const char *session, char **out);

// Forgets a session that is arriving. One already playing is left alone.
void streamdrop_cancel(const char *session);

// Deletes what nobody needs any more. Costs nothing when there is nothing to do.
void streamdrop_tick(void);

// ---------------------------------------------------------------------------
// The interface
// ---------------------------------------------------------------------------

// The queue is now this session's, or (NULL) no session's.
void streamdrop_set_playing(const char *session);
bool streamdrop_is_playing(void);

// Deletes everything, playing or not. On the way to a power-off.
void streamdrop_clear_on_exit(void);

#endif // STREAMDROP_H
