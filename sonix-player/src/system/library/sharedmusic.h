#ifndef SHAREDMUSIC_H
#define SHAREDMUSIC_H

#include <stdbool.h>
#include <stddef.h>

// Shared music from the AI Playlist Server.
//
// Music files -- or archives of them (zip, rar, 7z, tar...) -- uploaded to the
// AI Playlist Server are unpacked there into one shared collection. Every
// player connected to that server fetches what it does not already have into
// <card>/<folder>/ (folder: "Shared Music" unless [ai_playlist] shared_folder
// says otherwise) and the new files are added to the library with a Detect
// changes run.
//
// "Already have" is decided twice: the server leaves out what this device has
// already taken or reported, and the songs whose artist and title its last
// library sync already listed; and the device skips a file that is already in
// place at the same size, or whose artist and title are already in the index.
//
// The server side of it:
//
//   GET  /api/devices/{id}/library/pending   what this device should fetch
//   GET  /api/library/files/{fileId}         one file
//   POST /api/devices/{id}/library/ack       what became of each one
//
// A worker thread checks a minute after start, then every
// SHAREDMUSIC_INTERVAL_SECS while Wi-Fi is up, when [ai_playlist]
// shared_auto is on (the default). sharedmusic_check_now() asks for a check at
// once, whether the setting is on or not.

#define SHAREDMUSIC_INTERVAL_SECS (15 * 60)
#define SHAREDMUSIC_DEFAULT_FOLDER "Shared Music"
#define SHAREDMUSIC_ERR_MAX 192

typedef struct {
	bool running;	  // a check or a download is under way
	int done;		  // files dealt with so far in this check
	int total;		  // files the server offered in this check
	int downloaded;	  // in the last (or current) check
	int skipped;	  // already on the card, in the last (or current) check
	long last_check;  // time() the last check finished, 0 for never
	char current[128]; // the file being fetched, for the status row
	char last_error[SHAREDMUSIC_ERR_MAX];
} sharedmusic_status_t;

// Starts the worker thread. Safe to call more than once.
void sharedmusic_start(void);

bool sharedmusic_auto_enabled(void);
void sharedmusic_set_auto_enabled(bool on);

// The folder at the root of the card the files go into.
void sharedmusic_get_folder(char *out, size_t size);

// Wakes the worker for a check now. Ignored while one is running.
void sharedmusic_check_now(void);

void sharedmusic_get_status(sharedmusic_status_t *out);

// Called on the worker thread at the end of every check: how many files came
// down, how many were already there, and the error that stopped it, or NULL.
// `manual` is whether sharedmusic_check_now() asked for it. The listener posts
// whatever it does to the interface thread.
typedef void (*sharedmusic_listener_t)(int downloaded, int skipped, const char *error, bool manual);
void sharedmusic_set_listener(sharedmusic_listener_t listener);

#endif /* SHAREDMUSIC_H */
