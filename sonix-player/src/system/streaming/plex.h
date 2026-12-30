#ifndef PLEX_H
#define PLEX_H

#include <stdbool.h>
#include <stddef.h>

#include "src/system/core/json.h"

// Plex account, server discovery and requests.
//
// Every function that talks to the network blocks: call them from a worker
// thread, never from the GUI thread.

#define PLEX_PRODUCT "Sonix Player"
#define PLEX_PLATFORM "Sonix OS"
#define PLEX_NAME_MAX 128
#define PLEX_ID_MAX 64
#define PLEX_URL_MAX 512
#define PLEX_SERVERS_MAX 16

typedef struct {
	char id[PLEX_ID_MAX];
	char name[PLEX_NAME_MAX];
} plex_server_t;

typedef struct {
	long id;
	char code[16];
	char url[128];
	int expires_secs;
} plex_login_t;

typedef enum {
	PLEX_LOGIN_PENDING = 0,
	PLEX_LOGIN_OK,
	PLEX_LOGIN_EXPIRED,
	PLEX_LOGIN_ERROR,
} plex_login_state_t;

// Loads the saved session. Call once at startup, after config_init().
void plex_init(void);

bool plex_logged_in(void);
void plex_logout(void);

// The reason the last call on this thread failed, translated. Empty on success.
const char *plex_last_error(void);
void plex_set_error(const char *text);

// Asks plex.tv for a sign-in code. Blocks.
bool plex_login_begin(plex_login_t *out);

// Asks whether the code has been authorised, saving the session on PLEX_LOGIN_OK. Blocks.
plex_login_state_t plex_login_poll(const plex_login_t *login);

// This player's identifier, the same across sign-ins.
void plex_client_id(char *out, size_t size);

// The name this player shows in Plex apps.
const char *plex_device_name(void);

// Whether requests describe this device to plex.tv as a player.
void plex_announce_player(bool announce);

// Sends a request to plex.tv. Returns the reply body, which the caller frees, or NULL. Blocks.
char *plex_account_request(const char *method, const char *path);

// Lists the account's servers. Returns the count, or -1 on error. Blocks.
int plex_servers(plex_server_t *out, int max);

// Switches server and forgets the chosen library.
void plex_select_server(const plex_server_t *server);

void plex_select_library(long id, const char *name);

// The saved choices. Empty or 0 when nothing is chosen.
void plex_server_id(char *out, size_t size);
long plex_library_id(void);

// The parts of the connected server's address. Empty and 0 when none is known.
void plex_server_address(char *protocol, size_t protocol_size, char *address, size_t address_size, int *port);

// GETs `path` from the server, connecting first when needed, and parses the reply.
// On success the caller frees both `text` and `doc` with plex_reply_free(). Blocks.
typedef struct {
	char *text;
	json_doc_t doc;
	int container; // the MediaContainer object
} plex_reply_t;

bool plex_get(const char *path, int offset, int count, plex_reply_t *out);
bool plex_request(const char *method, const char *path, plex_reply_t *out);
void plex_reply_free(plex_reply_t *reply);

// Sends a request whose reply body is ignored. Blocks.
bool plex_send(const char *method, const char *path);

// Builds an absolute URL carrying the access token. False when it does not fit
// or no server is connected.
bool plex_url(const char *path, char *out, size_t size);

// Builds the URL of `thumb` scaled to a square JPEG of `size_px`.
bool plex_cover_url(const char *thumb, int size_px, char *out, size_t size);

#endif /* PLEX_H */
