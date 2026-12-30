#include "plexsession.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "src/system/core/config.h"

#define SESSION_FILE "plex_session.ini"

static const struct {
	const char *key;
	size_t offset;
	size_t size;
} FIELDS[] = {
#define FIELD(name) {#name, offsetof(plex_session_t, name), sizeof(((plex_session_t *)0)->name)}
	FIELD(client_id), FIELD(token), FIELD(server_id), FIELD(server_name), FIELD(server_token), FIELD(base_url), FIELD(library_id),
#undef FIELD
};
#define FIELD_COUNT (sizeof(FIELDS) / sizeof(FIELDS[0]))

pthread_mutex_t plex_session_lock = PTHREAD_MUTEX_INITIALIZER;
plex_session_t plex_session;

static bool session_path(char *out, size_t size) {
	const char *config = config_path();
	if (!config || !config[0]) {
		return false;
	}
	const char *slash = strrchr(config, '/');
	int dir_len = slash ? (int)(slash - config) + 1 : 0;
	return (size_t)snprintf(out, size, "%.*s" SESSION_FILE, dir_len, config) < size;
}

void plex_session_save(void) {
	char path[600];
	char tmp[640];
	if (!session_path(path, sizeof(path))) {
		return;
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);

	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	FILE *f = fd >= 0 ? fdopen(fd, "w") : NULL;
	if (!f) {
		if (fd >= 0) {
			close(fd);
		}
		fprintf(stderr, "plex: cannot write %s\n", tmp);
		return;
	}
	for (size_t i = 0; i < FIELD_COUNT; i++) {
		fprintf(f, "%s=%s\n", FIELDS[i].key, (const char *)&plex_session + FIELDS[i].offset);
	}
	if (fclose(f) != 0 || rename(tmp, path) != 0) {
		fprintf(stderr, "plex: the session was not saved\n");
		remove(tmp);
	}
}

void plex_session_load(void) {
	char path[600];
	FILE *f = session_path(path, sizeof(path)) ? fopen(path, "r") : NULL;
	if (!f) {
		return;
	}
	char line[PLEX_TOKEN_MAX + 64];
	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		char *equals = strchr(line, '=');
		if (!equals) {
			continue;
		}
		*equals = '\0';
		for (size_t i = 0; i < FIELD_COUNT; i++) {
			if (strcmp(line, FIELDS[i].key) == 0) {
				snprintf((char *)&plex_session + FIELDS[i].offset, FIELDS[i].size, "%s", equals + 1);
			}
		}
	}
	fclose(f);
}
