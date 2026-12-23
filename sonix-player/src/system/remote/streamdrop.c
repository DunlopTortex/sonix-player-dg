#include "streamdrop.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include "src/system/device/system.h"
#include "src/system/playback/playlist.h"

#define STREAM_PARENT ".local"
#define STREAM_NAME "sonixlink-stream"

// The longest path handed to the player (its own buffers are 512).
#define STREAM_PATH_MAX 512

// The longest file name kept, in bytes. FAT allows 255 UTF-16 units; the rest
// of the path has to fit in STREAM_PATH_MAX beside it.
#define STREAM_NAME_MAX 200

// Left free on the card: the databases and the thumbnails live there too.
#define STREAM_HEADROOM (16ull * 1024 * 1024)

// A session nothing has arrived for in this long was abandoned: the app was
// closed, or the phone left the network.
#define STREAM_ABANDONED_MS 120000

struct streamdrop_file {
	int fd;
	char path[STREAM_PATH_MAX];
};

// Guards the names below. Never held across anything that touches the card.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static char stream_root[STREAM_PATH_MAX];
static char incoming[STREAMDROP_SESSION_MAX];
static uint32_t incoming_ms;
static int incoming_open; // files being written right now
static char playing[STREAMDROP_SESSION_MAX];
static bool sweep_due = true; // the first tick clears what the last run left

// While the card is out, or shared with a computer, its mount point is a folder
// on the internal storage. Nothing is to be written there.
static bool card_ready(void) {
#ifdef HOST_BUILD
	return stream_root[0] != '\0'; // any folder can stand in for the card
#else
	return stream_root[0] && storage_sd_ready();
#endif
}

static uint32_t now_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint32_t)(ts.tv_sec * 1000u + ts.tv_nsec / 1000000u);
}

void streamdrop_set_root(const char *sd_root) {
	pthread_mutex_lock(&lock);
	stream_root[0] = '\0';
	if (sd_root && sd_root[0]) {
		size_t n = strlen(sd_root);
		while (n > 1 && sd_root[n - 1] == '/') {
			n--;
		}
		snprintf(stream_root, sizeof(stream_root), "%.*s/" STREAM_PARENT "/" STREAM_NAME, (int)n, sd_root);
	}
	sweep_due = true;
	pthread_mutex_unlock(&lock);
}

// Set once at startup, before any thread that reads it.
const char *streamdrop_dir(void) { return stream_root[0] ? stream_root : NULL; }

bool streamdrop_owns(const char *path) {
	size_t n = strlen(stream_root);
	return path && n && strncmp(path, stream_root, n) == 0 && path[n] == '/';
}

// A session names a folder, so it is held to characters that cannot be a path.
static bool session_ok(const char *session) {
	if (!session || !session[0] || strlen(session) >= STREAMDROP_SESSION_MAX) {
		return false;
	}
	for (const char *p = session; *p; p++) {
		if (!isalnum((unsigned char)*p) && *p != '-') {
			return false;
		}
	}
	return true;
}

// The phone's name for a file, made into one FAT will take. The extension is
// kept whatever happens: the decoder is chosen by it.
static bool clean_name(const char *name, char *out, size_t size) {
	while (*name == '.' || *name == ' ') {
		name++; // a leading dot would hide it, and hides it from the player too
	}
	const char *ext = strrchr(name, '.');
	if (!ext || ext == name || !playlist_is_playable_file(name)) {
		return false;
	}
	size_t ext_len = strlen(ext);
	size_t base_len = (size_t)(ext - name);
	if (ext_len + 1 >= size) {
		return false;
	}
	size_t room = size - 1 - ext_len;
	if (base_len > room) {
		base_len = room;
		// Not in the middle of a UTF-8 character.
		while (base_len > 0 && ((unsigned char)name[base_len] & 0xC0) == 0x80) {
			base_len--;
		}
	}
	memcpy(out, name, base_len);
	memcpy(out + base_len, ext, ext_len + 1);
	for (char *p = out; *p; p++) {
		if ((unsigned char)*p < 0x20 || strchr("/\\:*?\"<>|", *p)) {
			*p = '_';
		}
	}
	return playlist_is_playable_file(out);
}

static bool make_dir(const char *path) { return mkdir(path, 0777) == 0 || errno == EEXIST; }

static streamdrop_result_t result_of_errno(void) {
	switch (errno) {
	case ENOSPC:
		return STREAMDROP_FULL;
	case EROFS:
	case EACCES:
	case ENOENT:
		return STREAMDROP_NO_CARD;
	default:
		return STREAMDROP_IO_ERROR;
	}
}

streamdrop_result_t streamdrop_begin(const char *session, uint64_t bytes) {
	if (!session_ok(session)) {
		return STREAMDROP_BAD_REQUEST;
	}
	if (!card_ready()) {
		return STREAMDROP_NO_CARD;
	}

	pthread_mutex_lock(&lock);
	bool busy = incoming_open > 0 && strcmp(incoming, session) != 0;
	bool in_use = strcmp(playing, session) == 0;
	pthread_mutex_unlock(&lock);
	if (busy) {
		return STREAMDROP_BUSY;
	}
	if (in_use) {
		return STREAMDROP_BAD_REQUEST;
	}

	// The parent folder first, and nothing above it: without a card there is
	// nothing to make it in.
	char path[STREAM_PATH_MAX + STREAMDROP_SESSION_MAX + 2];
	snprintf(path, sizeof(path), "%s", stream_root);
	*strrchr(path, '/') = '\0';
	if (!make_dir(path) || !make_dir(stream_root)) {
		return result_of_errno();
	}

	struct statvfs fs;
	if (statvfs(stream_root, &fs) == 0) {
		uint64_t available = (uint64_t)fs.f_bavail * (uint64_t)fs.f_frsize;
		if (available < STREAM_HEADROOM || bytes > available - STREAM_HEADROOM) {
			return STREAMDROP_FULL;
		}
	}

	snprintf(path, sizeof(path), "%s/%s", stream_root, session);
	if (!make_dir(path)) {
		return result_of_errno();
	}

	pthread_mutex_lock(&lock);
	snprintf(incoming, sizeof(incoming), "%s", session);
	incoming_ms = now_ms();
	sweep_due = true; // an earlier session that never finished
	pthread_mutex_unlock(&lock);
	return STREAMDROP_OK;
}

streamdrop_result_t streamdrop_open(const char *session, int index, const char *name, streamdrop_file_t **out) {
	*out = NULL;
	char clean[STREAM_NAME_MAX + 1];
	if (!session_ok(session) || index < 0 || index >= STREAMDROP_FILES_MAX || !name ||
		!clean_name(name, clean, sizeof(clean))) {
		return STREAMDROP_BAD_REQUEST;
	}
	pthread_mutex_lock(&lock);
	bool known = strcmp(incoming, session) == 0;
	pthread_mutex_unlock(&lock);
	if (!known) {
		return STREAMDROP_BAD_REQUEST;
	}
	if (!card_ready()) {
		return STREAMDROP_NO_CARD;
	}

	streamdrop_file_t *file = calloc(1, sizeof(*file));
	if (!file) {
		return STREAMDROP_IO_ERROR;
	}
	int n = snprintf(file->path, sizeof(file->path), "%s/%s/%03d", stream_root, session, index);
	if (n < 0 || (size_t)n + 1 + strlen(clean) >= sizeof(file->path)) {
		free(file);
		return STREAMDROP_BAD_REQUEST;
	}
	if (!make_dir(file->path)) {
		streamdrop_result_t why = result_of_errno();
		free(file);
		return why;
	}
	snprintf(file->path + n, sizeof(file->path) - (size_t)n, "/%s", clean);
	file->fd = open(file->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (file->fd < 0) {
		streamdrop_result_t why = result_of_errno();
		fprintf(stderr, "stream: cannot write %s: %s\n", file->path, strerror(errno));
		free(file);
		return why;
	}

	pthread_mutex_lock(&lock);
	incoming_open++;
	incoming_ms = now_ms();
	pthread_mutex_unlock(&lock);
	*out = file;
	return STREAMDROP_OK;
}

bool streamdrop_write(streamdrop_file_t *file, const void *data, size_t len) {
	const char *at = data;
	while (len > 0) {
		ssize_t n = write(file->fd, at, len);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			fprintf(stderr, "stream: %s: %s\n", file->path, n < 0 ? strerror(errno) : "nothing written");
			return false;
		}
		at += n;
		len -= (size_t)n;
	}
	return true;
}

static bool file_done(streamdrop_file_t *file, bool keep) {
	if (close(file->fd) != 0) {
		keep = false;
	}
	if (!keep) {
		unlink(file->path);
	}
	free(file);
	pthread_mutex_lock(&lock);
	incoming_open--;
	incoming_ms = now_ms();
	pthread_mutex_unlock(&lock);
	return keep;
}

bool streamdrop_finish(streamdrop_file_t *file) { return file_done(file, true); }
void streamdrop_abort(streamdrop_file_t *file) { file_done(file, false); }

static int by_name(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int streamdrop_collect(const char *session, char **out) {
	*out = NULL;
	if (!session_ok(session) || !stream_root[0]) {
		return 0;
	}
	char base[STREAM_PATH_MAX + STREAMDROP_SESSION_MAX + 2];
	snprintf(base, sizeof(base), "%s/%s", stream_root, session);
	DIR *dir = opendir(base);
	if (!dir) {
		return 0;
	}

	// The folders are numbered with leading zeros: in name order, they are in
	// the order the app chose.
	char *indices[STREAMDROP_FILES_MAX];
	int found = 0;
	struct dirent *de;
	while (found < STREAMDROP_FILES_MAX && (de = readdir(dir)) != NULL) {
		if (isdigit((unsigned char)de->d_name[0]) && (indices[found] = strdup(de->d_name)) != NULL) {
			found++;
		}
	}
	closedir(dir);
	qsort(indices, (size_t)found, sizeof(indices[0]), by_name);

	char *block = malloc((size_t)found * STREAM_PATH_MAX + 1);
	size_t at = 0;
	int count = 0;
	for (int i = 0; i < found; i++) {
		char folder[sizeof(base) + 260];
		snprintf(folder, sizeof(folder), "%s/%s", base, indices[i]);
		free(indices[i]);
		dir = block ? opendir(folder) : NULL;
		while (dir && (de = readdir(dir)) != NULL) {
			if (de->d_name[0] == '.' || !playlist_is_playable_file(de->d_name)) {
				continue;
			}
			int n = snprintf(block + at, STREAM_PATH_MAX, "%s/%s", folder, de->d_name);
			if (n > 0 && n < STREAM_PATH_MAX) {
				at += (size_t)n + 1;
				count++;
			}
			break;
		}
		if (dir) {
			closedir(dir);
		}
	}
	if (count == 0) {
		free(block);
		return 0;
	}
	*out = block;
	return count;
}

void streamdrop_cancel(const char *session) {
	pthread_mutex_lock(&lock);
	if (session && incoming[0] && strcmp(incoming, session) == 0) {
		incoming[0] = '\0';
		sweep_due = true;
	}
	pthread_mutex_unlock(&lock);
}

void streamdrop_set_playing(const char *session) {
	pthread_mutex_lock(&lock);
	snprintf(playing, sizeof(playing), "%s", session ? session : "");
	// From arriving to playing in one step: no sweep in between sees neither.
	if (session && strcmp(incoming, session) == 0) {
		incoming[0] = '\0';
	}
	sweep_due = true;
	pthread_mutex_unlock(&lock);
}

bool streamdrop_is_playing(void) {
	pthread_mutex_lock(&lock);
	bool yes = playing[0] != '\0';
	pthread_mutex_unlock(&lock);
	return yes;
}

// session/index/file: three levels and no more.
#define SWEEP_DEPTH 3

static int remove_tree(const char *path, int depth) {
	int removed = 0;
	DIR *dir = depth > 0 ? opendir(path) : NULL;
	if (dir) {
		struct dirent *de;
		while ((de = readdir(dir)) != NULL) {
			if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) {
				continue;
			}
			char child[STREAM_PATH_MAX + 600];
			if (snprintf(child, sizeof(child), "%s/%s", path, de->d_name) < (int)sizeof(child)) {
				removed += remove_tree(child, depth - 1);
			}
		}
		closedir(dir);
	}
	if (remove(path) != 0) {
		if (errno != ENOENT) {
			fprintf(stderr, "stream: cannot delete %s: %s\n", path, strerror(errno));
		}
		return removed;
	}
	return removed + (dir ? 0 : 1);
}

// Every session but the two named.
static void sweep(const char *keep_a, const char *keep_b) {
	DIR *dir = stream_root[0] ? opendir(stream_root) : NULL;
	if (!dir) {
		return;
	}
	int removed = 0;
	struct dirent *de;
	while ((de = readdir(dir)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0 || strcmp(de->d_name, keep_a) == 0 ||
			strcmp(de->d_name, keep_b) == 0) {
			continue;
		}
		char path[STREAM_PATH_MAX + 260];
		snprintf(path, sizeof(path), "%s/%s", stream_root, de->d_name);
		removed += remove_tree(path, SWEEP_DEPTH);
	}
	closedir(dir);
	if (removed > 0) {
		printf("stream: deleted %d file(s) no longer needed\n", removed);
	}
}

void streamdrop_tick(void) {
	pthread_mutex_lock(&lock);
	if (incoming[0] && incoming_open == 0 && (uint32_t)(now_ms() - incoming_ms) > STREAM_ABANDONED_MS) {
		printf("stream: session %s was abandoned\n", incoming);
		incoming[0] = '\0';
		sweep_due = true;
	}
	bool due = sweep_due && card_ready(); // with the card away it stays due
	if (due) {
		sweep_due = false;
	}
	char keep_incoming[STREAMDROP_SESSION_MAX], keep_playing[STREAMDROP_SESSION_MAX];
	snprintf(keep_incoming, sizeof(keep_incoming), "%s", incoming);
	snprintf(keep_playing, sizeof(keep_playing), "%s", playing);
	pthread_mutex_unlock(&lock);
	if (due) {
		sweep(keep_incoming, keep_playing);
	}
}

void streamdrop_clear_on_exit(void) { sweep("", ""); }
