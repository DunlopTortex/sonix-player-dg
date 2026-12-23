#ifndef FWUPDATE_H
#define FWUPDATE_H

#include <stdbool.h>

// The "Update firmware" card: from the internet (ota.h) or from the card
// (firmware.h), over a dimmed page.
//
//   choice      Via internet / From SD / Cancel
//   internet    checking -> the newest release, its notes and an Update
//               button, or why there is none -> the download with a progress
//               bar -> recovery, exactly as from the card
//   from SD     the file on the card, or a notice that there is none
//
// The screen stays on while the card is open.

void fwupdate_show(void);

// The same card straight at "install this file?", for one the SonixLink app
// has just put on the card. Installing it takes a tap here, on the player:
// anything on the network can send a file.
void fwupdate_offer(void);

// Whether the battery can carry an update. Says why on the screen when not.
bool fwupdate_battery_ok(void);

#endif /* FWUPDATE_H */
