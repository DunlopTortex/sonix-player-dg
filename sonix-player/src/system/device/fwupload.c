#include "fwupload.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/statvfs.h>
#include <unistd.h>

#include "src/system/core/sha256.h"
#include "src/system/device/firmware.h"
#include "src/system/device/ota.h"
#include "src/system/device/system.h"

// Left free on the card beside the file.
#define SPACE_MARGIN (8ull * 1024 * 1024)

// Where an ISO 9660 image says that it is one.
#define ISO_MAGIC_AT 32769
#define ISO_MAGIC "CD001"
#define ISO_MAGIC_LEN 5

struct fwupload {
	int fd;
	uint64_t expected, done;
	sha256_ctx sha;
	char sha256[SHA256_HEX_LEN];
	char magic[ISO_MAGIC_LEN];
	char root[512];
	char stem[64];
	char part_path[620];
};

// The network thread is the only one that uploads.
static bool uploading;

static fwupload_result_t result_of_errno(void) {
	return errno == ENOSPC ? FWUPLOAD_FULL : errno == EROFS || errno == ENOENT ? FWUPLOAD_NO_CARD : FWUPLOAD_IO_ERROR;
}

fwupload_result_t fwupload_open(const char *name, uint64_t bytes, const char *sha256, fwupload_t **out) {
	*out = NULL;
	const char *stem = firmware_update_stem();
	char wanted[80];
	snprintf(wanted, sizeof(wanted), "%s.upt", stem ? stem : "");
	if (!stem || !name || strcasecmp(name, wanted) != 0 || bytes < ISO_MAGIC_AT + ISO_MAGIC_LEN) {
		return FWUPLOAD_WRONG_FILE;
	}
	if (!sha256 || strlen(sha256) != SHA256_HEX_LEN - 1 ||
		strspn(sha256, "0123456789abcdefABCDEF") != SHA256_HEX_LEN - 1) {
		return FWUPLOAD_CORRUPT;
	}
	if (uploading || ota_busy()) {
		return FWUPLOAD_BUSY;
	}
	// Not just the path: see do_download() in ota.c.
	const char *root = storage_sd_root();
	if (!root || !*root || !storage_sd_ready()) {
		return FWUPLOAD_NO_CARD;
	}
	struct statvfs fs;
	if (statvfs(root, &fs) == 0) {
		uint64_t available = (uint64_t)fs.f_bavail * (uint64_t)fs.f_frsize;
		if (available < SPACE_MARGIN || bytes > available - SPACE_MARGIN) {
			return FWUPLOAD_FULL;
		}
	}

	fwupload_t *up = calloc(1, sizeof(*up));
	if (!up) {
		return FWUPLOAD_IO_ERROR;
	}
	up->expected = bytes;
	snprintf(up->sha256, sizeof(up->sha256), "%s", sha256);
	snprintf(up->root, sizeof(up->root), "%s", root);
	snprintf(up->stem, sizeof(up->stem), "%s", stem);
	snprintf(up->part_path, sizeof(up->part_path), "%s/%s.upt.part", up->root, up->stem);
	sha256_init(&up->sha);
	up->fd = open(up->part_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
	if (up->fd < 0) {
		fwupload_result_t why = result_of_errno();
		fprintf(stderr, "firmware: cannot create %s: %s\n", up->part_path, strerror(errno));
		free(up);
		return why;
	}
	uploading = true;
	*out = up;
	return FWUPLOAD_OK;
}

bool fwupload_write(fwupload_t *up, const void *data, size_t len) {
	const char *at = data;
	for (size_t i = 0; i < ISO_MAGIC_LEN; i++) {
		uint64_t where = ISO_MAGIC_AT + i;
		if (where >= up->done && where - up->done < len) {
			up->magic[i] = at[where - up->done];
		}
	}
	sha256_update(&up->sha, data, len);
	up->done += len;
	while (len > 0) {
		ssize_t n = write(up->fd, at, len);
		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n <= 0) {
			if (n == 0) {
				errno = EIO;
			}
			return false;
		}
		at += n;
		len -= (size_t)n;
	}
	return true;
}

void fwupload_abort(fwupload_t *up) {
	close(up->fd);
	unlink(up->part_path);
	free(up);
	uploading = false;
}

fwupload_result_t fwupload_finish(fwupload_t *up) {
	char hex[SHA256_HEX_LEN];
	sha256_final_hex(&up->sha, hex);
	fwupload_result_t why = FWUPLOAD_OK;
	if (up->done != up->expected || strcasecmp(hex, up->sha256) != 0) {
		why = FWUPLOAD_CORRUPT;
	} else if (memcmp(up->magic, ISO_MAGIC, ISO_MAGIC_LEN) != 0) {
		why = FWUPLOAD_WRONG_FILE;
	} else if (fsync(up->fd) != 0) {
		why = result_of_errno();
	}
	if (why != FWUPLOAD_OK) {
		printf("firmware: the uploaded file was refused (%d)\n", (int)why);
		fwupload_abort(up);
		return why;
	}

	char final_path[600];
	snprintf(final_path, sizeof(final_path), "%s/%s.upt", up->root, up->stem);
	bool closed = close(up->fd) == 0;
	if (closed) {
		firmware_update_files_remove(up->root, up->stem);
	}
	if (!closed || rename(up->part_path, final_path) != 0) {
		unlink(up->part_path);
		why = FWUPLOAD_IO_ERROR;
	} else {
		sync();
		printf("firmware: %s uploaded (%llu bytes, sha256 matches)\n", final_path, (unsigned long long)up->done);
	}
	free(up);
	uploading = false;
	return why;
}
