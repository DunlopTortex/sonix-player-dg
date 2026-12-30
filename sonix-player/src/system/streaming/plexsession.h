#ifndef PLEXSESSION_H
#define PLEXSESSION_H

#include <pthread.h>

#include "src/system/streaming/plex.h"

// The saved Plex session, for plex.c only.

#define PLEX_TOKEN_MAX 1024
#define PLEX_BASE_URL_MAX 256

typedef struct {
	char client_id[PLEX_ID_MAX];
	char token[PLEX_TOKEN_MAX];
	char server_id[PLEX_ID_MAX];
	char server_name[PLEX_NAME_MAX];
	char server_token[PLEX_TOKEN_MAX];
	char base_url[PLEX_BASE_URL_MAX];
	char library_id[16];
} plex_session_t;

// Guards plex_session.
extern pthread_mutex_t plex_session_lock;
extern plex_session_t plex_session;

// Both are called with plex_session_lock held.
void plex_session_load(void);
void plex_session_save(void);

#endif /* PLEXSESSION_H */
