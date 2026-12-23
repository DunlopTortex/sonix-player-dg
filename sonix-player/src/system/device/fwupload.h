#ifndef FWUPLOAD_H
#define FWUPLOAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// A firmware file sent over the network by the SonixLink app, put on the card
// under the name firmware.h looks for.
//
// It is written as "<stem>.upt.part" and takes its name only once it is whole:
// the length the sender announced, the SHA-256 it gave, and an ISO 9660 image,
// which every .upt is. The recovery kernel checks none of that itself.
//
// The file must be sent under this model's own name, for the reason given in
// firmware.c: the name is the only thing that says which player it is for.
//
// Nothing here installs anything. That is asked on the player's own screen.

typedef enum {
	FWUPLOAD_OK = 0,
	FWUPLOAD_WRONG_FILE, // not this model's file name, or not a firmware image
	FWUPLOAD_CORRUPT,	 // the SHA-256 does not match
	FWUPLOAD_BUSY,		 // another upload, or an update from the internet
	FWUPLOAD_NO_CARD,
	FWUPLOAD_FULL,
	FWUPLOAD_IO_ERROR,
} fwupload_result_t;

typedef struct fwupload fwupload_t;

// `sha256` is 64 hexadecimal digits, required.
fwupload_result_t fwupload_open(const char *name, uint64_t bytes, const char *sha256, fwupload_t **out);
// False when the card refused the data; errno says why.
bool fwupload_write(fwupload_t *up, const void *data, size_t len);
// Both release `up`. After anything but FWUPLOAD_OK nothing is left on the card.
fwupload_result_t fwupload_finish(fwupload_t *up);
void fwupload_abort(fwupload_t *up);

#endif /* FWUPLOAD_H */
