#include "plexremote.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/net/http.h"
#include "src/system/net/wifi.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/plexcontrol.h"

#define CHECK_SECS 5
#define RETRY_SECS 60
#define REFRESH_SECS 3600

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static bool enabled;
static bool restart; // registers again at once
static char status_text[256];

static void set_status(const char *text) {
	pthread_mutex_lock(&lock);
	snprintf(status_text, sizeof(status_text), "%s", text);
	pthread_mutex_unlock(&lock);
}

void plexremote_status(char *out, size_t size) {
	bool active = plexremote_active();
	pthread_mutex_lock(&lock);
	snprintf(out, size, "%s", active ? status_text : "");
	pthread_mutex_unlock(&lock);
}

// ---------------------------------------------------------------------------
// registration
// ---------------------------------------------------------------------------

// Finds the account's numeric id for the device `client_id` in plex.tv's device list, or 0.
static long find_device(const char *xml, const char *client_id) {
	char wanted[PLEX_ID_MAX + 32];
	snprintf(wanted, sizeof(wanted), " clientIdentifier=\"%s\"", client_id);
	for (const char *device = strstr(xml, "<Device "); device; device = strstr(device + 1, "<Device ")) {
		const char *end = strchr(device, '>');
		const char *match = strstr(device, wanted);
		const char *id = strstr(device, " id=\"");
		if (end && match && match < end && id && id < end) {
			return strtol(id + 5, NULL, 10);
		}
	}
	return 0;
}

// True when plex.tv lists `client_id` as a player with a connection.
static bool is_listed(const char *client_id) {
	char *text = plex_account_request("GET", "/api/v2/resources?includeHttps=1");
	json_doc_t doc;
	if (!text || !json_parse(text, &doc)) {
		free(text);
		return false;
	}
	bool listed = false;
	int root = json_root(&doc);
	for (int i = 0; i < json_len(&doc, root) && !listed; i++) {
		int device = json_at(&doc, root, i);
		char id[PLEX_ID_MAX];
		char provides[128];
		listed = json_obj_str(&doc, device, "clientIdentifier", id, sizeof(id)) && strcmp(id, client_id) == 0 &&
				 json_obj_str(&doc, device, "provides", provides, sizeof(provides)) && strstr(provides, "player") &&
				 json_len(&doc, json_get(&doc, device, "connections")) > 0;
	}
	json_free(&doc);
	free(text);
	return listed;
}

// Publishes `address` as this player's connection. Sets the status text. Blocks.
static bool publish(const char *address) {
	char client_id[PLEX_ID_MAX];
	plex_client_id(client_id, sizeof(client_id));

	char *devices = plex_account_request("GET", "/devices.xml");
	if (!devices) {
		set_status(plex_last_error());
		return false;
	}
	long device = find_device(devices, client_id);
	free(devices);
	if (device == 0) {
		printf("plexremote: the account does not list this device\n");
		set_status(tr("plex_remote_not_listed"));
		return false;
	}

	char uri[96];
	char encoded[256];
	char path[320];
	snprintf(uri, sizeof(uri), "http://%s:%d", address, PLEXCONTROL_PORT);
	http_url_encode(uri, encoded, sizeof(encoded));
	snprintf(path, sizeof(path), "/devices/%ld?Connection%%5B%%5D%%5Buri%%5D=%s", device, encoded);
	char *reply = plex_account_request("PUT", path);
	if (!reply) {
		set_status(plex_last_error());
		return false;
	}
	free(reply);

	bool listed = is_listed(client_id);
	printf("plexremote: published %s, %s\n", uri, listed ? "listed as a player" : "not listed as a player");
	char text[sizeof(status_text)];
	snprintf(text, sizeof(text), listed ? tr("plex_remote_ready") : tr("plex_remote_not_listed"), address);
	set_status(text);
	return listed;
}

// ---------------------------------------------------------------------------
// background thread
// ---------------------------------------------------------------------------

static int64_t now_secs(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return now.tv_sec;
}

// Waits for a change, or for CHECK_SECS while active. Returns true when registration must start again.
static bool wait_for_change(bool active) {
	struct timespec until;
	clock_gettime(CLOCK_REALTIME, &until);
	until.tv_sec += CHECK_SECS;
	pthread_mutex_lock(&lock);
	if (!restart) {
		if (active) {
			pthread_cond_timedwait(&changed, &lock, &until);
		} else {
			pthread_cond_wait(&changed, &lock);
		}
	}
	bool again = restart;
	restart = false;
	pthread_mutex_unlock(&lock);
	return again;
}

static void *run(void *arg) {
	(void)arg;
	thread_be_low_priority("plex remote");
	char published[64] = "";
	int64_t due = 0;
	for (;;) {
		bool active = plexremote_active();
		char address[64] = "";
		if (!active) {
			plexcontrol_stop();
			published[0] = '\0';
		} else if (!plexcontrol_start()) {
			char text[sizeof(status_text)];
			snprintf(text, sizeof(text), tr("plex_remote_port_busy"), PLEXCONTROL_PORT);
			set_status(text);
		} else if (!wifi_local_address(address, sizeof(address))) {
			published[0] = '\0';
			set_status(tr("enable_wi_fi_first"));
		} else if (strcmp(address, published) != 0 || now_secs() >= due) {
			if (!published[0]) {
				set_status(tr("plex_remote_registering"));
			}
			due = now_secs() + (publish(address) ? REFRESH_SECS : RETRY_SECS);
			snprintf(published, sizeof(published), "%s", address);
		}
		if (wait_for_change(active)) {
			published[0] = '\0';
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// switch
// ---------------------------------------------------------------------------

void plexremote_sync(void) {
	pthread_mutex_lock(&lock);
	restart = true;
	pthread_cond_signal(&changed);
	pthread_mutex_unlock(&lock);
}

bool plexremote_enabled(void) {
	pthread_mutex_lock(&lock);
	bool on = enabled;
	pthread_mutex_unlock(&lock);
	return on;
}

bool plexremote_active(void) { return plexremote_enabled() && plex_logged_in(); }

void plexremote_set_enabled(bool on) {
	pthread_mutex_lock(&lock);
	enabled = on;
	status_text[0] = '\0';
	pthread_mutex_unlock(&lock);
	plex_announce_player(on);
	config_set_int("plex", "remote_enabled", on ? 1 : 0);
	config_save();
	plexremote_sync();
}

void plexremote_init(void) {
	enabled = config_get_int("plex", "remote_enabled", 0) != 0;
	plex_announce_player(enabled);
	pthread_t thread;
	if (pthread_create(&thread, NULL, run, NULL) == 0) {
		pthread_detach(thread);
	}
}
