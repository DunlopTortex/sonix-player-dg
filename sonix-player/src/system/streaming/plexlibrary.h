#ifndef PLEXLIBRARY_H
#define PLEXLIBRARY_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/core/json.h"

// Browsing the music library of the connected Plex server.
//
// Every function blocks and returns the number of items written, or -1 on
// error, in which case plex_last_error() says why.

typedef enum {
	PLEX_ITEM_OTHER = 0,
	PLEX_ITEM_ARTIST,
	PLEX_ITEM_ALBUM,
	PLEX_ITEM_TRACK,
	PLEX_ITEM_PLAYLIST,
	PLEX_ITEM_LETTER,
	PLEX_ITEM_LIBRARY,
} plex_item_kind_t;

typedef struct {
	plex_item_kind_t kind;
	long id;
	long album_id; // tracks only
	char title[200];
	char artist[128];	// tracks and albums
	char album[200];	// tracks only
	char thumb[192];	// server path of the artwork
	char part_key[256]; // server path of the audio file, tracks only
	char extension[8];	// of the audio file, without the dot
	int duration;		// seconds
	int number;			// track number
	int year;
	int count;	// tracks in a playlist, items under a letter
	int offset; // letters only: position of the first item in the full list
	bool favourite;
	bool playable;
} plex_item_t;

#define PLEX_LETTERS_MAX 64

// Reads one entry of a reply's "Metadata" list.
void plex_parse_item(const json_doc_t *doc, int obj, plex_item_t *item);

int plex_libraries(plex_item_t *out, int max);

int plex_letters(plex_item_kind_t kind, plex_item_t *out, int max);
int plex_library_items(plex_item_kind_t kind, int offset, plex_item_t *out, int max);
int plex_recent_albums(int offset, plex_item_t *out, int max);
int plex_search(plex_item_kind_t kind, const char *query, int offset, plex_item_t *out, int max);
int plex_children(long id, int offset, plex_item_t *out, int max);
int plex_playlists(int offset, plex_item_t *out, int max);
int plex_playlist_items(long id, int offset, plex_item_t *out, int max);

#endif /* PLEXLIBRARY_H */
