#ifndef PLEXLOGIN_H
#define PLEXLOGIN_H

#include "src/gui/shell/gui.h"

// The Plex sign-in page: a code to authorise from a phone.

// `on_signed_in` runs on the GUI thread once the account is linked.
void plexlogin_init(gui_config_t *cfg, void (*on_signed_in)(void));

// Opens the page and asks for a code.
void plexlogin_open(void);

#endif /* PLEXLOGIN_H */
