#include "plex.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/core/config.h"
#include "src/system/core/lang.h"
#include "src/system/device/sysinfo.h"
#include "src/system/net/http.h"
#include "src/system/streaming/plexsession.h"

#define PLEX_TV_DEFAULT "https://plex.tv"
#define PLEX_LINK_URL "https://plex.tv/link/?pin=%s"

#define HEADERS_MAX (PLEX_TOKEN_MAX + 768)
#define REQUEST_TIMEOUT_SECS 20
#define PROBE_TIMEOUT_SECS 4
#define REPLY_MAX_BYTES (4 * 1024 * 1024)

static bool connected;
static volatile bool announce_player;

static char plex_tv[PLEX_BASE_URL_MAX];

static __thread char last_error[256];

const char *plex_last_error(void) { return last_error; }

void plex_set_error(const char *text) { snprintf(last_error, sizeof(last_error), "%s", text ? text : ""); }

static void set_status_error(int status) {
	if (status == 401) {
		plex_set_error(tr("plex_session_expired"));
	} else {
		snprintf(last_error, sizeof(last_error), tr("plex_answered_with"), status);
	}
}

static void make_client_id(char *out, size_t size) {
	unsigned char raw[16] = {0};
	FILE *f = fopen("/dev/urandom", "rb");
	bool ok = f && fread(raw, 1, sizeof(raw), f) == sizeof(raw);
	if (f) {
		fclose(f);
	}
	if (!ok) {
		out[0] = '\0';
		return;
	}
	size_t used = 0;
	for (size_t i = 0; i < sizeof(raw) && used + 3 <= size; i++) {
		used += (size_t)snprintf(out + used, size - used, "%02x", raw[i]);
	}
}

void plex_init(void) {
	snprintf(plex_tv, sizeof(plex_tv), "%s", config_get("plex", "account_url", PLEX_TV_DEFAULT));

	pthread_mutex_lock(&plex_session_lock);
	plex_session_load();
	if (!plex_session.client_id[0]) {
		make_client_id(plex_session.client_id, sizeof(plex_session.client_id));
		plex_session_save();
	}
	bool signed_in = plex_session.token[0] != '\0';
	pthread_mutex_unlock(&plex_session_lock);
	printf("plex: %s\n", signed_in ? "saved session" : "no session");
}

bool plex_logged_in(void) {
	pthread_mutex_lock(&plex_session_lock);
	bool yes = plex_session.token[0] != '\0';
	pthread_mutex_unlock(&plex_session_lock);
	return yes;
}

void plex_logout(void) {
	pthread_mutex_lock(&plex_session_lock);
	char client_id[PLEX_ID_MAX];
	snprintf(client_id, sizeof(client_id), "%s", plex_session.client_id);
	memset(&plex_session, 0, sizeof(plex_session));
	snprintf(plex_session.client_id, sizeof(plex_session.client_id), "%s", client_id);
	connected = false;
	plex_session_save();
	pthread_mutex_unlock(&plex_session_lock);
}

static void copy_field(const char *field, char *out, size_t size) {
	pthread_mutex_lock(&plex_session_lock);
	snprintf(out, size, "%s", field);
	pthread_mutex_unlock(&plex_session_lock);
}

void plex_client_id(char *out, size_t size) { copy_field(plex_session.client_id, out, size); }

const char *plex_device_name(void) {
	const char *name = sysinfo_device_name();
	return name[0] ? name : PLEX_PRODUCT;
}

void plex_announce_player(bool announce) { announce_player = announce; }

void plex_server_id(char *out, size_t size) { copy_field(plex_session.server_id, out, size); }

void plex_server_address(char *protocol, size_t protocol_size, char *address, size_t address_size, int *port) {
	char url[PLEX_BASE_URL_MAX];
	copy_field(plex_session.base_url, url, sizeof(url));
	protocol[0] = '\0';
	address[0] = '\0';
	*port = 0;
	char *host = strstr(url, "://");
	if (!host) {
		return;
	}
	*host = '\0';
	host += 3;
	host[strcspn(host, "/")] = '\0';
	char *colon = strrchr(host, ':');
	*port = strcmp(url, "https") == 0 ? 443 : 80;
	if (colon) {
		*colon = '\0';
		*port = atoi(colon + 1);
	}
	snprintf(protocol, protocol_size, "%s", url);
	snprintf(address, address_size, "%s", host);
}

long plex_library_id(void) {
	char id[sizeof(plex_session.library_id)];
	copy_field(plex_session.library_id, id, sizeof(id));
	return strtol(id, NULL, 10);
}

void plex_select_server(const plex_server_t *server) {
	pthread_mutex_lock(&plex_session_lock);
	snprintf(plex_session.server_id, sizeof(plex_session.server_id), "%s", server->id);
	snprintf(plex_session.server_name, sizeof(plex_session.server_name), "%s", server->name);
	plex_session.server_token[0] = '\0';
	plex_session.base_url[0] = '\0';
	plex_session.library_id[0] = '\0';
	connected = false;
	plex_session_save();
	pthread_mutex_unlock(&plex_session_lock);
}

void plex_select_library(long id, const char *name) {
	pthread_mutex_lock(&plex_session_lock);
	snprintf(plex_session.library_id, sizeof(plex_session.library_id), "%ld", id);
	plex_session_save();
	pthread_mutex_unlock(&plex_session_lock);
	printf("plex: library %ld (%s)\n", id, name ? name : "");
}

// ---------------------------------------------------------------------------
// requests
// ---------------------------------------------------------------------------

static void build_headers(const char *token, int offset, int count, char *out, size_t size) {
	char client_id[PLEX_ID_MAX];
	copy_field(plex_session.client_id, client_id, sizeof(client_id));

	int used = snprintf(out, size,
						"Accept: application/json\r\n"
						"X-Plex-Product: " PLEX_PRODUCT "\r\n"
						"X-Plex-Version: %s\r\n"
						"X-Plex-Platform: " PLEX_PLATFORM "\r\n"
						"X-Plex-Device: %s\r\n"
						"X-Plex-Device-Name: %s\r\n"
						"X-Plex-Client-Identifier: %s\r\n"
						"X-Plex-Session-Identifier: %s\r\n",
						sysinfo_os_version(), plex_device_name(), plex_device_name(), client_id, client_id);
	if (announce_player && used > 0 && (size_t)used < size) {
		used += snprintf(out + used, size - (size_t)used, "X-Plex-Provides: client,player,pubsub-player\r\n");
	}
	if (token && token[0] && used > 0 && (size_t)used < size) {
		used += snprintf(out + used, size - (size_t)used, "X-Plex-Token: %s\r\n", token);
	}
	if (count > 0 && used > 0 && (size_t)used < size) {
		snprintf(out + used, size - (size_t)used, "X-Plex-Container-Start: %d\r\nX-Plex-Container-Size: %d\r\n", offset, count);
	}
}

typedef struct {
	const char *method;
	const char *url;
	const char *token;
	const char *body;
	int offset;
	int count;
	int timeout_secs;
} call_t;

// Returns the reply body, which the caller frees, or NULL. `status` is 0 when no server answered.
static char *call(const call_t *c, int *status) {
	char headers[HEADERS_MAX];
	build_headers(c->token, c->offset, c->count, headers, sizeof(headers));

	http_req_t req = {
		.method = c->method,
		.extra_headers = headers,
		.body = c->body || strcmp(c->method, "GET") == 0 ? c->body : "",
		.want_error_body = true,
		.allow_empty_body = true,
		.http_1_1 = true,
	};
	char *body = NULL;
	*status = 0;
	if (!http_request(c->url, &req, &body, NULL, REPLY_MAX_BYTES, c->timeout_secs, status)) {
		free(body);
		return NULL;
	}
	return body;
}

static bool is_success(int status) { return status >= 200 && status < 300; }

// Calls plex.tv. Returns the body of a successful reply, which the caller frees, or NULL.
static char *account_text(const char *method, const char *path, const char *body, int *status) {
	char url[PLEX_BASE_URL_MAX + 384];
	char token[PLEX_TOKEN_MAX];
	snprintf(url, sizeof(url), "%s%s", plex_tv, path);
	copy_field(plex_session.token, token, sizeof(token));

	call_t c = {.method = method, .url = url, .token = token, .body = body, .timeout_secs = REQUEST_TIMEOUT_SECS};
	char *text = call(&c, status);
	if (!text) {
		const char *why = http_last_error();
		plex_set_error(why && why[0] ? why : tr("plex_cannot_reach"));
		return NULL;
	}
	if (!is_success(*status)) {
		set_status_error(*status);
		free(text);
		return NULL;
	}
	return text;
}

char *plex_account_request(const char *method, const char *path) {
	int status = 0;
	plex_set_error("");
	return account_text(method, path, NULL, &status);
}

// Calls plex.tv and parses the reply. On success the caller frees `text` and `doc`.
static bool account_call(const char *method, const char *path, const char *body, char **text, json_doc_t *doc, int *status) {
	*text = account_text(method, path, body, status);
	if (!*text) {
		return false;
	}
	if (!json_parse(*text, doc)) {
		plex_set_error(tr("plex_unreadable_reply"));
		free(*text);
		return false;
	}
	return true;
}

// ---------------------------------------------------------------------------
// sign-in
// ---------------------------------------------------------------------------

bool plex_login_begin(plex_login_t *out) {
	memset(out, 0, sizeof(*out));
	plex_set_error("");

	char *text = NULL;
	json_doc_t doc;
	int status = 0;
	if (!account_call("POST", "/api/v2/pins", "strong=false", &text, &doc, &status)) {
		return false;
	}
	int root = json_root(&doc);
	out->id = json_obj_long(&doc, root, "id", 0);
	out->expires_secs = (int)json_obj_long(&doc, root, "expiresIn", 900);
	json_obj_str(&doc, root, "code", out->code, sizeof(out->code));
	json_free(&doc);
	free(text);

	if (out->id <= 0 || !out->code[0]) {
		plex_set_error(tr("plex_unreadable_reply"));
		return false;
	}
	snprintf(out->url, sizeof(out->url), PLEX_LINK_URL, out->code);
	return true;
}

plex_login_state_t plex_login_poll(const plex_login_t *login) {
	plex_set_error("");
	char path[64];
	snprintf(path, sizeof(path), "/api/v2/pins/%ld", login->id);

	char *text = NULL;
	json_doc_t doc;
	int status = 0;
	if (!account_call("GET", path, NULL, &text, &doc, &status)) {
		if (status == 404) {
			return PLEX_LOGIN_EXPIRED;
		}
		return status == 0 ? PLEX_LOGIN_PENDING : PLEX_LOGIN_ERROR;
	}
	char token[PLEX_TOKEN_MAX];
	bool authorised = json_obj_str(&doc, json_root(&doc), "authToken", token, sizeof(token)) && token[0];
	json_free(&doc);
	free(text);
	if (!authorised) {
		return PLEX_LOGIN_PENDING;
	}

	pthread_mutex_lock(&plex_session_lock);
	snprintf(plex_session.token, sizeof(plex_session.token), "%s", token);
	plex_session_save();
	pthread_mutex_unlock(&plex_session_lock);
	return PLEX_LOGIN_OK;
}

// ---------------------------------------------------------------------------
// servers
// ---------------------------------------------------------------------------

#define RESOURCES_PATH "/api/v2/resources?includeHttps=1&includeRelay=1"

static bool is_server(const json_doc_t *doc, int device) {
	char provides[128];
	return json_obj_str(doc, device, "provides", provides, sizeof(provides)) && strstr(provides, "server");
}

int plex_servers(plex_server_t *out, int max) {
	plex_set_error("");
	char *text = NULL;
	json_doc_t doc;
	int status = 0;
	if (!account_call("GET", RESOURCES_PATH, NULL, &text, &doc, &status)) {
		return -1;
	}
	int root = json_root(&doc);
	int count = 0;
	// Two passes: the account's own servers first, then the shared ones.
	for (int shared = 0; shared < 2; shared++) {
		for (int i = 0; i < json_len(&doc, root) && count < max; i++) {
			int device = json_at(&doc, root, i);
			bool owned = json_obj_bool(&doc, device, "owned", false);
			if (!is_server(&doc, device) || owned == (shared == 1)) {
				continue;
			}
			json_obj_str(&doc, device, "clientIdentifier", out[count].id, sizeof(out[count].id));
			json_obj_str(&doc, device, "name", out[count].name, sizeof(out[count].name));
			count++;
		}
	}
	json_free(&doc);
	free(text);
	return count;
}

// True when the server at `url` identifies itself as `server_id`. Sends no token.
static bool probe(const char *url, const char *server_id) {
	char identity[PLEX_BASE_URL_MAX + 16];
	snprintf(identity, sizeof(identity), "%s/identity", url);
	call_t c = {.method = "GET", .url = identity, .timeout_secs = PROBE_TIMEOUT_SECS};
	int status = 0;
	char *text = call(&c, &status);
	json_doc_t doc;
	if (!text || !is_success(status) || !json_parse(text, &doc)) {
		free(text);
		return false;
	}
	char id[PLEX_ID_MAX];
	bool same = json_str(&doc, json_path(&doc, json_root(&doc), "MediaContainer.machineIdentifier"), id, sizeof(id)) && strcmp(id, server_id) == 0;
	json_free(&doc);
	free(text);
	return same;
}

static bool is_private_address(const char *address) {
	int a = 0;
	int b = 0;
	if (sscanf(address, "%d.%d.", &a, &b) != 2) {
		return false;
	}
	return a == 10 || (a == 192 && b == 168) || (a == 172 && b >= 16 && b <= 31);
}

typedef enum {
	ROUTE_LOCAL_HTTPS = 0,
	ROUTE_LOCAL_HTTP,
	ROUTE_REMOTE,
	ROUTE_RELAY,
	ROUTE_COUNT,
} route_t;

// Writes the URL `connection` offers for `route`. False when it offers none.
static bool route_url(const json_doc_t *doc, int connection, route_t route, char *out, size_t size) {
	bool local = json_obj_bool(doc, connection, "local", false);
	bool relay = json_obj_bool(doc, connection, "relay", false);

	if (route == ROUTE_LOCAL_HTTP) {
		char address[64];
		long port = json_obj_long(doc, connection, "port", 0);
		if (!local || relay || !json_obj_str(doc, connection, "address", address, sizeof(address)) || port <= 0 || !is_private_address(address)) {
			return false;
		}
		snprintf(out, size, "http://%s:%ld", address, port);
		return true;
	}

	route_t offered = relay ? ROUTE_RELAY : local ? ROUTE_LOCAL_HTTPS : ROUTE_REMOTE;
	return offered == route && json_obj_str(doc, connection, "uri", out, size) && strncmp(out, "https://", 8) == 0;
}

static bool find_route(const json_doc_t *doc, int device, const char *server_id, char *out, size_t size) {
	int connections = json_get(doc, device, "connections");
	bool https_required = json_obj_bool(doc, device, "httpsRequired", false);
	for (int route = 0; route < ROUTE_COUNT; route++) {
		if (route == ROUTE_LOCAL_HTTP && https_required) {
			continue;
		}
		for (int i = 0; i < json_len(doc, connections); i++) {
			if (route_url(doc, json_at(doc, connections, i), (route_t)route, out, size) && probe(out, server_id)) {
				return true;
			}
		}
	}
	return false;
}

static bool choose_first_server(void) {
	plex_server_t *servers = calloc(PLEX_SERVERS_MAX, sizeof(*servers));
	if (!servers) {
		plex_set_error(tr("out_of_memory"));
		return false;
	}
	int count = plex_servers(servers, PLEX_SERVERS_MAX);
	if (count > 0) {
		plex_select_server(&servers[0]);
	} else if (count == 0) {
		plex_set_error(tr("plex_no_server"));
	}
	free(servers);
	return count > 0;
}

// Asks plex.tv how to reach the chosen server and keeps the first route that answers.
static bool discover(const char *server_id) {
	char *text = NULL;
	json_doc_t doc;
	int status = 0;
	if (!account_call("GET", RESOURCES_PATH, NULL, &text, &doc, &status)) {
		return false;
	}
	char url[PLEX_BASE_URL_MAX] = "";
	char token[PLEX_TOKEN_MAX] = "";
	bool found = false;
	int root = json_root(&doc);
	for (int i = 0; i < json_len(&doc, root) && !found; i++) {
		int device = json_at(&doc, root, i);
		char id[PLEX_ID_MAX];
		if (!is_server(&doc, device) || !json_obj_str(&doc, device, "clientIdentifier", id, sizeof(id)) || strcmp(id, server_id) != 0) {
			continue;
		}
		json_obj_str(&doc, device, "accessToken", token, sizeof(token));
		found = find_route(&doc, device, server_id, url, sizeof(url));
	}
	json_free(&doc);
	free(text);

	if (!found) {
		plex_set_error(tr("plex_server_unreachable"));
		return false;
	}

	pthread_mutex_lock(&plex_session_lock);
	bool still_chosen = strcmp(plex_session.server_id, server_id) == 0;
	if (still_chosen) {
		snprintf(plex_session.base_url, sizeof(plex_session.base_url), "%s", url);
		snprintf(plex_session.server_token, sizeof(plex_session.server_token), "%s", token);
		connected = true;
		plex_session_save();
	}
	pthread_mutex_unlock(&plex_session_lock);
	printf("plex: connected through %s\n", url);
	return still_chosen;
}

static bool connect_server(void) {
	static pthread_mutex_t connect_lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&connect_lock);

	pthread_mutex_lock(&plex_session_lock);
	bool ready = connected;
	bool signed_in = plex_session.token[0] != '\0';
	char server_id[PLEX_ID_MAX];
	char base_url[PLEX_BASE_URL_MAX];
	snprintf(server_id, sizeof(server_id), "%s", plex_session.server_id);
	snprintf(base_url, sizeof(base_url), "%s", plex_session.base_url);
	pthread_mutex_unlock(&plex_session_lock);

	if (!ready && !signed_in) {
		plex_set_error(tr("plex_session_expired"));
	} else if (!ready && base_url[0] && probe(base_url, server_id)) {
		pthread_mutex_lock(&plex_session_lock);
		ready = connected = strcmp(plex_session.server_id, server_id) == 0;
		pthread_mutex_unlock(&plex_session_lock);
	} else if (!ready) {
		ready = server_id[0] || choose_first_server();
		if (ready) {
			plex_server_id(server_id, sizeof(server_id));
			ready = discover(server_id);
		}
	}
	pthread_mutex_unlock(&connect_lock);
	return ready;
}

// Drops the connection and its address, so the next request asks plex.tv for a new one.
static void forget_route(void) {
	pthread_mutex_lock(&plex_session_lock);
	connected = false;
	plex_session.base_url[0] = '\0';
	pthread_mutex_unlock(&plex_session_lock);
}

// Requests `path` from the server, reconnecting once when it does not answer or refuses the token.
static char *server_call(const char *method, const char *path, int offset, int count) {
	plex_set_error("");
	for (int attempt = 0; attempt < 2; attempt++) {
		if (!connect_server()) {
			return NULL;
		}
		char url[PLEX_BASE_URL_MAX + 1536];
		char token[PLEX_TOKEN_MAX];
		pthread_mutex_lock(&plex_session_lock);
		int length = snprintf(url, sizeof(url), "%s%s", plex_session.base_url, path);
		snprintf(token, sizeof(token), "%s", plex_session.server_token);
		pthread_mutex_unlock(&plex_session_lock);
		if (length < 0 || (size_t)length >= sizeof(url)) {
			plex_set_error(tr("plex_cannot_reach"));
			return NULL;
		}

		call_t c = {.method = method, .url = url, .token = token, .offset = offset, .count = count, .timeout_secs = REQUEST_TIMEOUT_SECS};
		int status = 0;
		char *text = call(&c, &status);
		if (text && is_success(status)) {
			return text;
		}
		free(text);
		if (status == 0) {
			plex_set_error(tr("plex_server_unreachable"));
		} else {
			set_status_error(status);
		}
		if (status != 0 && status != 401) {
			return NULL;
		}
		forget_route();
	}
	return NULL;
}

// Calls the server and parses the reply.
static bool parsed_call(const char *method, const char *path, int offset, int count, plex_reply_t *out) {
	memset(out, 0, sizeof(*out));
	out->text = server_call(method, path, offset, count);
	if (!out->text) {
		return false;
	}
	if (!json_parse(out->text, &out->doc)) {
		plex_set_error(tr("plex_unreadable_reply"));
		free(out->text);
		out->text = NULL;
		return false;
	}
	out->container = json_get(&out->doc, json_root(&out->doc), "MediaContainer");
	return true;
}

bool plex_get(const char *path, int offset, int count, plex_reply_t *out) { return parsed_call("GET", path, offset, count, out); }

bool plex_request(const char *method, const char *path, plex_reply_t *out) { return parsed_call(method, path, 0, 0, out); }

void plex_reply_free(plex_reply_t *reply) {
	if (reply->text) {
		json_free(&reply->doc);
		free(reply->text);
		reply->text = NULL;
	}
}

bool plex_send(const char *method, const char *path) {
	char *text = server_call(method, path, 0, 0);
	free(text);
	return text != NULL;
}

bool plex_url(const char *path, char *out, size_t size) {
	pthread_mutex_lock(&plex_session_lock);
	int length = snprintf(out, size, "%s%s%cX-Plex-Token=%s", plex_session.base_url, path, strchr(path, '?') ? '&' : '?', plex_session.server_token);
	bool ok = plex_session.base_url[0] && length > 0 && (size_t)length < size;
	pthread_mutex_unlock(&plex_session_lock);
	if (!ok) {
		out[0] = '\0';
	}
	return ok;
}

bool plex_cover_url(const char *thumb, int size_px, char *out, size_t size) {
	out[0] = '\0';
	if (!thumb || !thumb[0]) {
		return false;
	}
	char encoded[PLEX_URL_MAX];
	char path[PLEX_URL_MAX + 128];
	http_url_encode(thumb, encoded, sizeof(encoded));
	snprintf(path, sizeof(path), "/photo/:/transcode?width=%d&height=%d&minSize=1&upscale=1&format=jpeg&url=%s", size_px, size_px, encoded);
	return plex_url(path, out, size);
}
