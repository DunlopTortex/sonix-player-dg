#include "emby.h"

#include <ctype.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/config.h"
#include "src/system/core/json.h"
#include "src/system/core/lang.h"
#include "src/system/device/sysinfo.h"
#include "src/system/net/http.h"

#define EMBY_DEFAULT_PORT 8096
#define EMBY_TIMEOUT_SECS 20
#define EMBY_BODY_LIMIT (2 * 1024 * 1024)
#define EMBY_RECENT_LIMIT 50
#define EMBY_SHUFFLE_LIMIT 100
#define EMBY_TICKS_PER_SEC 10000000LL
#define EMBY_ART_PX 480

static pthread_mutex_t state_lock = PTHREAD_MUTEX_INITIALIZER;
static char saved_address[EMBY_ADDR_MAX];
static char saved_user_id[EMBY_ID_MAX];
static char saved_user_name[EMBY_NAME_MAX];
static char saved_token[EMBY_TOKEN_MAX];
static char saved_device_id[64];
static bool remote_enabled = true;

static __thread char last_error[256];

const char *emby_last_error(void) { return last_error; }

static void set_error(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void set_error(const char *fmt, ...) {
	va_list args;
	va_start(args, fmt);
	vsnprintf(last_error, sizeof(last_error), fmt, args);
	va_end(args);
}

static void clear_error(void) { last_error[0] = '\0'; }

// ---------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------

void emby_json_escape(const char *in, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	size_t o = 0;
	for (const unsigned char *p = (const unsigned char *)(in ? in : ""); *p && o + 2 < out_size; p++) {
		switch (*p) {
		case '"':
			if (o + 2 < out_size) {
				out[o++] = '\\';
				out[o++] = '"';
			}
			break;
		case '\\':
			if (o + 2 < out_size) {
				out[o++] = '\\';
				out[o++] = '\\';
			}
			break;
		case '\b':
			if (o + 2 < out_size) {
				out[o++] = '\\';
				out[o++] = 'b';
			}
			break;
		case '\f':
			if (o + 2 < out_size) {
				out[o++] = '\\';
				out[o++] = 'f';
			}
			break;
		case '\n':
			if (o + 2 < out_size) {
				out[o++] = '\\';
				out[o++] = 'n';
			}
			break;
		case '\r':
			if (o + 2 < out_size) {
				out[o++] = '\\';
				out[o++] = 'r';
			}
			break;
		case '\t':
			if (o + 2 < out_size) {
				out[o++] = '\\';
				out[o++] = 't';
			}
			break;
		default:
			if (*p < 0x20) {
				if (o + 6 < out_size) {
					o += (size_t)snprintf(out + o, out_size - o, "\\u%04x", *p);
				}
			} else {
				out[o++] = (char)*p;
			}
			break;
		}
	}
	out[o < out_size ? o : out_size - 1] = '\0';
}

bool emby_normalize_address(const char *raw, char *out, size_t out_size, char *err, size_t err_size) {
	if (out && out_size > 0) {
		out[0] = '\0';
	}
	if (err && err_size > 0) {
		err[0] = '\0';
	}
	if (!raw) {
		return true;
	}

	// Trim leading/trailing whitespace.
	while (*raw && isspace((unsigned char)*raw)) {
		raw++;
	}
	size_t raw_len = strlen(raw);
	while (raw_len > 0 && isspace((unsigned char)raw[raw_len - 1])) {
		raw_len--;
	}
	if (raw_len == 0) {
		return true;
	}

	char work[EMBY_ADDR_MAX + 16];
	if (raw_len >= sizeof(work) - 8) {
		if (err && err_size) {
			snprintf(err, err_size, "%s", tr("emby_invalid_address"));
		}
		return false;
	}

	// Check for scheme.
	const char *scheme_end = strstr(raw, "://");
	char scheme[16];
	const char *rest;
	size_t rest_len;

	if (scheme_end && (size_t)(scheme_end - raw) < raw_len) {
		size_t slen = (size_t)(scheme_end - raw);
		if (slen == 0 || slen >= sizeof(scheme)) {
			if (err && err_size) {
				snprintf(err, err_size, "%s", tr("emby_invalid_address"));
			}
			return false;
		}
		for (size_t i = 0; i < slen; i++) {
			scheme[i] = (char)tolower((unsigned char)raw[i]);
		}
		scheme[slen] = '\0';
		if (strcmp(scheme, "http") != 0 && strcmp(scheme, "https") != 0) {
			if (err && err_size) {
				snprintf(err, err_size, "%s", tr("emby_use_http_address"));
			}
			return false;
		}
		rest = scheme_end + 3;
		rest_len = raw_len - slen - 3;
	} else {
		snprintf(scheme, sizeof(scheme), "http");
		rest = raw;
		rest_len = raw_len;
	}

	if (rest_len >= sizeof(work)) {
		if (err && err_size) {
			snprintf(err, err_size, "%s", tr("emby_invalid_address"));
		}
		return false;
	}
	memcpy(work, rest, rest_len);
	work[rest_len] = '\0';

	// Reject whitespace or query/fragment inside authority/path.
	for (size_t i = 0; i < rest_len; i++) {
		unsigned char c = (unsigned char)work[i];
		if (isspace(c) || c == '?' || c == '#') {
			if (err && err_size) {
				snprintf(err, err_size, "%s", tr("emby_invalid_address"));
			}
			return false;
		}
	}

	// Split authority and path.
	char *slash = strchr(work, '/');
	char authority[256];
	char path[256];
	if (slash) {
		size_t alen = (size_t)(slash - work);
		if (alen >= sizeof(authority)) {
			if (err && err_size) {
				snprintf(err, err_size, "%s", tr("emby_invalid_address"));
			}
			return false;
		}
		memcpy(authority, work, alen);
		authority[alen] = '\0';
		snprintf(path, sizeof(path), "%s", slash);
	} else {
		snprintf(authority, sizeof(authority), "%s", work);
		path[0] = '\0';
	}

	// Parse host and optional port (including IPv6 [::1]:8096).
	char host[256];
	int port = -1;
	if (authority[0] == '[') {
		char *rb = strchr(authority, ']');
		if (!rb || rb == authority + 1) {
			if (err && err_size) {
				snprintf(err, err_size, "%s", tr("emby_invalid_address"));
			}
			return false;
		}
		size_t hlen = (size_t)(rb - authority + 1);
		memcpy(host, authority, hlen);
		host[hlen] = '\0';
		if (rb[1] == ':') {
			char *end = NULL;
			long p = strtol(rb + 2, &end, 10);
			if (!rb[2] || (end && *end) || p <= 0 || p > 65535) {
				if (err && err_size) {
					snprintf(err, err_size, "%s", tr("emby_invalid_address"));
				}
				return false;
			}
			port = (int)p;
		} else if (rb[1] != '\0') {
			if (err && err_size) {
				snprintf(err, err_size, "%s", tr("emby_invalid_address"));
			}
			return false;
		}
	} else {
		char *colon = strchr(authority, ':');
		if (colon) {
			// Ensure there isn't a second colon (invalid non-bracketed IPv6).
			if (strchr(colon + 1, ':')) {
				if (err && err_size) {
					snprintf(err, err_size, "%s", tr("emby_invalid_address"));
				}
				return false;
			}
			size_t hlen = (size_t)(colon - authority);
			memcpy(host, authority, hlen);
			host[hlen] = '\0';
			char *end = NULL;
			long p = strtol(colon + 1, &end, 10);
			if (!colon[1] || (end && *end) || p <= 0 || p > 65535) {
				if (err && err_size) {
					snprintf(err, err_size, "%s", tr("emby_invalid_address"));
				}
				return false;
			}
			port = (int)p;
		} else {
			snprintf(host, sizeof(host), "%s", authority);
		}
	}

	if (!host[0]) {
		if (err && err_size) {
			snprintf(err, err_size, "%s", tr("emby_host_required"));
		}
		return false;
	}

	// Strip trailing slashes and trailing "/emby" (case-insensitive).
	size_t plen = strlen(path);
	while (plen > 0 && path[plen - 1] == '/') {
		path[--plen] = '\0';
	}
	if (plen >= 5 && strcasecmp(path + plen - 5, "/emby") == 0) {
		path[plen - 5] = '\0';
		plen -= 5;
		while (plen > 0 && path[plen - 1] == '/') {
			path[--plen] = '\0';
		}
	}

	char port_str[16];
	if (port > 0) {
		snprintf(port_str, sizeof(port_str), ":%d", port);
	} else if (strcmp(scheme, "http") == 0) {
		snprintf(port_str, sizeof(port_str), ":%d", EMBY_DEFAULT_PORT);
	} else {
		port_str[0] = '\0';
	}

	if (out && out_size > 0) {
		int n = snprintf(out, out_size, "%s://%s%s%s", scheme, host, port_str, path);
		if (n < 0 || (size_t)n >= out_size) {
			if (err && err_size) {
				snprintf(err, err_size, "%s", tr("emby_invalid_address"));
			}
			out[0] = '\0';
			return false;
		}
	}
	return true;
}

const char *emby_expected_mime(const char *container) {
	if (!container || !*container) {
		return "audio/mpeg";
	}
	if (strcasecmp(container, "flac") == 0) {
		return "audio/flac";
	}
	if (strcasecmp(container, "mp3") == 0) {
		return "audio/mpeg";
	}
	if (strcasecmp(container, "m4a") == 0 || strcasecmp(container, "aac") == 0 || strcasecmp(container, "mp4") == 0 ||
		strcasecmp(container, "alac") == 0) {
		return "audio/mp4";
	}
	if (strcasecmp(container, "ogg") == 0 || strcasecmp(container, "oga") == 0) {
		return "audio/ogg";
	}
	if (strcasecmp(container, "opus") == 0) {
		return "audio/opus";
	}
	if (strcasecmp(container, "wav") == 0) {
		return "audio/wav";
	}
	if (strcasecmp(container, "wv") == 0 || strcasecmp(container, "wavpack") == 0) {
		return "audio/x-wavpack";
	}
	return "audio/mpeg";
}

static void generate_device_id(char *out, size_t size) {
	unsigned char rnd[16];
	FILE *f = fopen("/dev/urandom", "rb");
	bool ok = f && fread(rnd, 1, sizeof(rnd), f) == sizeof(rnd);
	if (f) {
		fclose(f);
	}
	if (!ok) {
		unsigned int seed = (unsigned int)time(NULL) ^ (unsigned int)getpid();
		for (size_t i = 0; i < sizeof(rnd); i++) {
			seed = seed * 1103515245u + 12345u;
			rnd[i] = (unsigned char)((seed >> 16) & 0xff);
		}
	}
	snprintf(out, size, "sonix-%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", rnd[0], rnd[1],
			 rnd[2], rnd[3], rnd[4], rnd[5], rnd[6], rnd[7], rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13],
			 rnd[14], rnd[15]);
}

const char *emby_device_name(void) {
	const char *name = sysinfo_device_name();
	if (name && name[0]) {
		return name;
	}
	return "Sonix Player";
}

// ---------------------------------------------------------------------------
// session & config
// ---------------------------------------------------------------------------

void emby_init(void) {
	pthread_mutex_lock(&state_lock);
	snprintf(saved_address, sizeof(saved_address), "%s", config_get("emby", "address", ""));
	snprintf(saved_user_id, sizeof(saved_user_id), "%s", config_get("emby", "user_id", ""));
	snprintf(saved_user_name, sizeof(saved_user_name), "%s", config_get("emby", "user_name", ""));
	snprintf(saved_token, sizeof(saved_token), "%s", config_get("emby", "token", ""));
	snprintf(saved_device_id, sizeof(saved_device_id), "%s", config_get("emby", "device_id", ""));
	if (!saved_device_id[0]) {
		generate_device_id(saved_device_id, sizeof(saved_device_id));
		config_set("emby", "device_id", saved_device_id);
		config_save();
	}
	remote_enabled = config_get_int("emby", "remote_enabled", 1) != 0;
	pthread_mutex_unlock(&state_lock);

	printf("emby: %s (%s)\n", emby_logged_in() ? "saved session" : "not set up",
		   saved_address[0] ? saved_address : "no server");
}

bool emby_logged_in(void) {
	pthread_mutex_lock(&state_lock);
	bool ok = saved_address[0] && saved_user_id[0] && saved_token[0];
	pthread_mutex_unlock(&state_lock);
	return ok;
}

const char *emby_address(void) { return saved_address; }
const char *emby_user_id(void) { return saved_user_id; }
const char *emby_display_name(void) { return saved_user_name; }
const char *emby_token(void) { return saved_token; }
const char *emby_device_id(void) { return saved_device_id; }

bool emby_remote_enabled(void) {
	pthread_mutex_lock(&state_lock);
	bool on = remote_enabled;
	pthread_mutex_unlock(&state_lock);
	return on;
}

void emby_set_remote_enabled(bool enabled) {
	pthread_mutex_lock(&state_lock);
	remote_enabled = enabled;
	pthread_mutex_unlock(&state_lock);
	config_set_int("emby", "remote_enabled", enabled ? 1 : 0);
	config_save();
}

void emby_logout(void) {
	pthread_mutex_lock(&state_lock);
	saved_user_id[0] = '\0';
	saved_user_name[0] = '\0';
	saved_token[0] = '\0';
	pthread_mutex_unlock(&state_lock);

	config_set("emby", "user_id", "");
	config_set("emby", "user_name", "");
	config_set("emby", "token", "");
	config_save();
	printf("emby: session closed\n");
}

static void snapshot_creds(char *addr, size_t addr_sz, char *uid, size_t uid_sz, char *tok, size_t tok_sz, char *dev,
						   size_t dev_sz) {
	pthread_mutex_lock(&state_lock);
	if (addr && addr_sz) {
		snprintf(addr, addr_sz, "%s", saved_address);
	}
	if (uid && uid_sz) {
		snprintf(uid, uid_sz, "%s", saved_user_id);
	}
	if (tok && tok_sz) {
		snprintf(tok, tok_sz, "%s", saved_token);
	}
	if (dev && dev_sz) {
		snprintf(dev, dev_sz, "%s", saved_device_id);
	}
	pthread_mutex_unlock(&state_lock);
}

static void build_headers_with(const char *device_id, const char *token, char *out, size_t out_size) {
	char esc_dev[128];
	emby_json_escape(emby_device_name(), esc_dev, sizeof(esc_dev));
	int n = snprintf(out, out_size,
					 "Accept: application/json\r\n"
					 "X-Emby-Authorization: MediaBrowser Client=\"Sonix Player\", Device=\"%s\", DeviceId=\"%s\", "
					 "Version=\"1.0\"\r\n",
					 esc_dev, device_id ? device_id : "");
	if (token && token[0] && n > 0 && (size_t)n < out_size) {
		snprintf(out + n, out_size - (size_t)n, "X-Emby-Token: %s\r\n", token);
	}
}

void emby_build_auth_headers(char *out, size_t out_size) {
	char tok[EMBY_TOKEN_MAX];
	char dev[64];
	snapshot_creds(NULL, 0, NULL, 0, tok, sizeof(tok), dev, sizeof(dev));
	build_headers_with(dev, tok, out, out_size);
}

void emby_art_url_from(const char *base_url, const char *token, const char *item_id, const char *tag, int max_px,
					   char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return;
	}
	out[0] = '\0';
	if (!base_url || !base_url[0] || !item_id || !item_id[0] || !tag || !tag[0]) {
		return;
	}
	char enc_id[192];
	char enc_tag[192];
	char enc_tok[384];
	http_url_encode(item_id, enc_id, sizeof(enc_id));
	http_url_encode(tag, enc_tag, sizeof(enc_tag));
	http_url_encode(token ? token : "", enc_tok, sizeof(enc_tok));
	if (max_px > 0) {
		snprintf(out, out_size, "%s/emby/Items/%s/Images/Primary?tag=%s&maxWidth=%d&maxHeight=%d&api_key=%s", base_url,
				 enc_id, enc_tag, max_px, max_px, enc_tok);
	} else {
		snprintf(out, out_size, "%s/emby/Items/%s/Images/Primary?tag=%s&api_key=%s", base_url, enc_id, enc_tag,
				 enc_tok);
	}
}

bool emby_stream_url(const char *item_id, char *out, size_t out_size) {
	if (!out || out_size == 0) {
		return false;
	}
	out[0] = '\0';
	if (!item_id || !item_id[0]) {
		return false;
	}
	char addr[EMBY_ADDR_MAX];
	char uid[EMBY_ID_MAX];
	char tok[EMBY_TOKEN_MAX];
	char dev[64];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), dev, sizeof(dev));
	if (!addr[0] || !uid[0] || !tok[0]) {
		return false;
	}
	char enc_id[192];
	char enc_uid[192];
	char enc_dev[192];
	char enc_tok[384];
	http_url_encode(item_id, enc_id, sizeof(enc_id));
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(dev, enc_dev, sizeof(enc_dev));
	http_url_encode(tok, enc_tok, sizeof(enc_tok));

	int n = snprintf(out, out_size,
					 "%s/emby/Audio/%s/universal?UserId=%s&DeviceId=%s"
					 "&Container=flac,mp3,aac,m4a,ogg,opus,wav,wv"
					 "&TranscodingContainer=mp3&TranscodingProtocol=http"
					 "&AudioCodec=mp3&MaxStreamingBitrate=320000&api_key=%s",
					 addr, enc_id, enc_uid, enc_dev, enc_tok);
	return n > 0 && (size_t)n < out_size;
}

// ---------------------------------------------------------------------------
// HTTP helper
// ---------------------------------------------------------------------------

static bool api_send(const char *base_url, const char *token, const char *device_id, const char *method,
					 const char *path, const char *json_body, bool allow_empty, char **out_body) {
	clear_error();
	if (out_body) {
		*out_body = NULL;
	}
	if (!base_url || !base_url[0]) {
		set_error("%s", tr("emby_not_configured"));
		return false;
	}

	char url[1280];
	int n = snprintf(url, sizeof(url), "%s%s", base_url, path);
	if (n <= 0 || (size_t)n >= sizeof(url)) {
		set_error("%s", tr("emby_invalid_address"));
		return false;
	}

	char headers[768];
	build_headers_with(device_id, token, headers, sizeof(headers));

	http_req_t req = {
		.method = method,
		.extra_headers = headers,
		.body = json_body,
		.body_len = json_body ? strlen(json_body) : 0,
		.content_type = json_body ? "application/json; charset=utf-8" : NULL,
		.want_error_body = true,
		.allow_empty_body = allow_empty,
	};

	char *body = NULL;
	size_t len = 0;
	int status = 0;
	if (!http_request(url, &req, &body, &len, EMBY_BODY_LIMIT, EMBY_TIMEOUT_SECS, &status)) {
		const char *why = http_last_error();
		set_error("%s", why && why[0] ? why : tr("emby_no_reply"));
		return false;
	}

	if (status == 401) {
		free(body);
		set_error("%s", tr("emby_wrong_credentials"));
		return false;
	}
	if (status < 200 || status >= 300) {
		free(body);
		set_error(tr("emby_answered_with"), status);
		return false;
	}

	if (out_body) {
		*out_body = body;
	} else {
		free(body);
	}
	return true;
}

static bool api_get(const char *path, char **out_body) {
	char addr[EMBY_ADDR_MAX];
	char tok[EMBY_TOKEN_MAX];
	char dev[64];
	snapshot_creds(addr, sizeof(addr), NULL, 0, tok, sizeof(tok), dev, sizeof(dev));
	if (!addr[0] || !tok[0]) {
		set_error("%s", tr("emby_not_configured"));
		return false;
	}
	return api_send(addr, tok, dev, "GET", path, NULL, false, out_body);
}

static bool api_post_empty_ok(const char *path, const char *json_body) {
	char addr[EMBY_ADDR_MAX];
	char tok[EMBY_TOKEN_MAX];
	char dev[64];
	snapshot_creds(addr, sizeof(addr), NULL, 0, tok, sizeof(tok), dev, sizeof(dev));
	if (!addr[0] || !tok[0]) {
		set_error("%s", tr("emby_not_configured"));
		return false;
	}
	return api_send(addr, tok, dev, "POST", path, json_body, true, NULL);
}

// ---------------------------------------------------------------------------
// sign-in
// ---------------------------------------------------------------------------

bool emby_login(const char *raw_address, const char *username, const char *password) {
	clear_error();

	char norm[EMBY_ADDR_MAX];
	char err[192];
	if (!emby_normalize_address(raw_address, norm, sizeof(norm), err, sizeof(err))) {
		set_error("%s", err[0] ? err : tr("emby_invalid_address"));
		return false;
	}
	if (!norm[0]) {
		set_error("%s", tr("emby_host_required"));
		return false;
	}

	// Trim username.
	while (username && *username && isspace((unsigned char)*username)) {
		username++;
	}
	char user[EMBY_NAME_MAX];
	snprintf(user, sizeof(user), "%s", username ? username : "");
	size_t ulen = strlen(user);
	while (ulen > 0 && isspace((unsigned char)user[ulen - 1])) {
		user[--ulen] = '\0';
	}
	if (!user[0]) {
		set_error("%s", tr("emby_username_required"));
		return false;
	}

	char esc_user[256];
	char esc_pass[256];
	emby_json_escape(user, esc_user, sizeof(esc_user));
	emby_json_escape(password ? password : "", esc_pass, sizeof(esc_pass));

	char payload[600];
	snprintf(payload, sizeof(payload), "{\"Username\":\"%s\",\"Pw\":\"%s\"}", esc_user, esc_pass);

	char dev[64];
	snapshot_creds(NULL, 0, NULL, 0, NULL, 0, dev, sizeof(dev));
	if (!dev[0]) {
		generate_device_id(dev, sizeof(dev));
	}

	char *body = NULL;
	if (!api_send(norm, "", dev, "POST", "/emby/Users/AuthenticateByName", payload, false, &body)) {
		return false;
	}

	json_doc_t doc;
	if (!json_parse(body, &doc)) {
		free(body);
		set_error("%s", tr("emby_unreadable_reply"));
		return false;
	}

	int root = json_root(&doc);
	char tok[EMBY_TOKEN_MAX] = "";
	char uid[EMBY_ID_MAX] = "";
	char uname[EMBY_NAME_MAX] = "";
	json_obj_str(&doc, root, "AccessToken", tok, sizeof(tok));
	int uobj = json_get(&doc, root, "User");
	if (uobj >= 0) {
		json_obj_str(&doc, uobj, "Id", uid, sizeof(uid));
		json_obj_str(&doc, uobj, "Name", uname, sizeof(uname));
	}
	json_free(&doc);
	free(body);

	if (!tok[0] || !uid[0]) {
		set_error("%s", tr("emby_no_login_token"));
		return false;
	}
	if (!uname[0]) {
		snprintf(uname, sizeof(uname), "%s", user);
	}

	pthread_mutex_lock(&state_lock);
	snprintf(saved_address, sizeof(saved_address), "%s", norm);
	snprintf(saved_user_id, sizeof(saved_user_id), "%s", uid);
	snprintf(saved_user_name, sizeof(saved_user_name), "%s", uname);
	snprintf(saved_token, sizeof(saved_token), "%s", tok);
	snprintf(saved_device_id, sizeof(saved_device_id), "%s", dev);
	pthread_mutex_unlock(&state_lock);

	config_set("emby", "address", norm);
	config_set("emby", "user_id", uid);
	config_set("emby", "user_name", uname);
	config_set("emby", "token", tok);
	config_set("emby", "device_id", dev);
	config_save();

	printf("emby: signed in as %s at %s\n", uname, norm);
	return true;
}

// ---------------------------------------------------------------------------
// JSON parsers
// ---------------------------------------------------------------------------

static int extract_items_array(const json_doc_t *doc) {
	int root = json_root(doc);
	if (root < 0) {
		return -1;
	}
	if (doc->toks[root].type == JSON_ARRAY) {
		return root;
	}
	return json_get(doc, root, "Items");
}

static void extract_artist_name(const json_doc_t *doc, int obj, char *out, size_t size) {
	out[0] = '\0';
	int arr = json_get(doc, obj, "Artists");
	if (arr >= 0 && doc->toks[arr].type == JSON_ARRAY) {
		int count = json_len(doc, arr);
		size_t pos = 0;
		for (int i = 0; i < count; i++) {
			char name[128] = "";
			if (!json_str(doc, json_at(doc, arr, i), name, sizeof(name)) || !name[0]) {
				continue;
			}
			if (pos > 0 && pos + 2 < size) {
				out[pos++] = ',';
				out[pos++] = ' ';
			}
			int wrote = snprintf(out + pos, size - pos, "%s", name);
			if (wrote > 0) {
				pos += (size_t)wrote;
				if (pos >= size) {
					pos = size - 1;
				}
			}
		}
		if (out[0]) {
			return;
		}
	}
	json_obj_str(doc, obj, "AlbumArtist", out, size);
}

static void extract_primary_tag(const json_doc_t *doc, int obj, char *out, size_t size) {
	out[0] = '\0';
	int tags = json_get(doc, obj, "ImageTags");
	if (tags >= 0) {
		json_obj_str(doc, tags, "Primary", out, size);
	}
}

static void extract_container(const json_doc_t *doc, int obj, char *out, size_t size) {
	out[0] = '\0';
	if (json_obj_str(doc, obj, "Container", out, size) && out[0]) {
		return;
	}
	int sources = json_get(doc, obj, "MediaSources");
	if (sources >= 0 && doc->toks[sources].type == JSON_ARRAY && json_len(doc, sources) > 0) {
		int s0 = json_at(doc, sources, 0);
		json_obj_str(doc, s0, "Container", out, size);
	}
}

static bool parse_track_obj(const json_doc_t *doc, int obj, const char *base_url, const char *token,
							const char *fixed_album_id, const char *fixed_album_title, const char *fixed_album_cover,
							emby_track_t *out) {
	memset(out, 0, sizeof(*out));
	if (!json_obj_str(doc, obj, "Id", out->id, sizeof(out->id)) || !out->id[0]) {
		return false;
	}
	json_obj_str(doc, obj, "Name", out->title, sizeof(out->title));
	if (!out->title[0]) {
		snprintf(out->title, sizeof(out->title), "%s", tr("emby_unknown"));
	}
	extract_artist_name(doc, obj, out->artist, sizeof(out->artist));
	out->disc_number = (int)json_obj_long(doc, obj, "ParentIndexNumber", 1);
	if (out->disc_number < 1) {
		out->disc_number = 1;
	}
	out->track_number = (int)json_obj_long(doc, obj, "IndexNumber", 0);
	if (out->track_number < 0) {
		out->track_number = 0;
	}
	long long ticks = json_obj_llong(doc, obj, "RunTimeTicks", 0);
	out->duration = ticks > 0 ? (int)((ticks + EMBY_TICKS_PER_SEC / 2) / EMBY_TICKS_PER_SEC) : 0;
	out->year = (int)json_obj_long(doc, obj, "ProductionYear", 0);
	if (out->year < 0) {
		out->year = 0;
	}
	extract_container(doc, obj, out->container, sizeof(out->container));

	if (fixed_album_id && fixed_album_id[0]) {
		snprintf(out->album_id, sizeof(out->album_id), "%s", fixed_album_id);
	} else {
		json_obj_str(doc, obj, "AlbumId", out->album_id, sizeof(out->album_id));
	}

	if (fixed_album_title && fixed_album_title[0]) {
		snprintf(out->album, sizeof(out->album), "%s", fixed_album_title);
	} else {
		json_obj_str(doc, obj, "Album", out->album, sizeof(out->album));
	}

	if (fixed_album_cover && fixed_album_cover[0]) {
		snprintf(out->cover, sizeof(out->cover), "%s", fixed_album_cover);
	} else {
		char tag[96] = "";
		char owner[EMBY_ID_MAX] = "";
		if (json_obj_str(doc, obj, "AlbumPrimaryImageTag", tag, sizeof(tag)) && tag[0] && out->album_id[0]) {
			snprintf(owner, sizeof(owner), "%s", out->album_id);
		} else {
			extract_primary_tag(doc, obj, tag, sizeof(tag));
			snprintf(owner, sizeof(owner), "%s", out->id);
		}
		emby_art_url_from(base_url, token, owner, tag, EMBY_ART_PX, out->cover, sizeof(out->cover));
	}
	return true;
}

int emby_parse_artists_json(const char *json, const char *base_url, const char *token, emby_artist_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(json, &doc)) {
		return -1;
	}
	int items = extract_items_array(&doc);
	if (items < 0) {
		json_free(&doc);
		return 0;
	}
	int len = json_len(&doc, items);
	int count = 0;
	for (int i = 0; i < len && count < max; i++) {
		int obj = json_at(&doc, items, i);
		if (obj < 0) {
			continue;
		}
		emby_artist_t a;
		memset(&a, 0, sizeof(a));
		if (!json_obj_str(&doc, obj, "Id", a.id, sizeof(a.id)) || !a.id[0]) {
			continue;
		}
		json_obj_str(&doc, obj, "Name", a.name, sizeof(a.name));
		if (!a.name[0]) {
			snprintf(a.name, sizeof(a.name), "%s", tr("emby_unknown_artist"));
		}
		a.album_count = (int)json_obj_long(&doc, obj, "AlbumCount", 0);
		a.song_count = (int)json_obj_long(&doc, obj, "SongCount", 0);
		if (a.album_count < 0) {
			a.album_count = 0;
		}
		if (a.song_count < 0) {
			a.song_count = 0;
		}
		char tag[96] = "";
		extract_primary_tag(&doc, obj, tag, sizeof(tag));
		emby_art_url_from(base_url, token, a.id, tag, EMBY_ART_PX, a.image, sizeof(a.image));
		out[count++] = a;
	}
	json_free(&doc);
	return count;
}

int emby_parse_albums_json(const char *json, const char *base_url, const char *token, emby_album_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(json, &doc)) {
		return -1;
	}
	int items = extract_items_array(&doc);
	if (items < 0) {
		json_free(&doc);
		return 0;
	}
	int len = json_len(&doc, items);
	int count = 0;
	for (int i = 0; i < len && count < max; i++) {
		int obj = json_at(&doc, items, i);
		if (obj < 0) {
			continue;
		}
		emby_album_t a;
		memset(&a, 0, sizeof(a));
		if (!json_obj_str(&doc, obj, "Id", a.id, sizeof(a.id)) || !a.id[0]) {
			continue;
		}
		json_obj_str(&doc, obj, "Name", a.title, sizeof(a.title));
		if (!a.title[0]) {
			snprintf(a.title, sizeof(a.title), "%s", tr("emby_unknown_album"));
		}
		extract_artist_name(&doc, obj, a.artist, sizeof(a.artist));
		a.year = (int)json_obj_long(&doc, obj, "ProductionYear", 0);
		a.track_count = (int)json_obj_long(&doc, obj, "ChildCount", 0);
		if (a.year < 0) {
			a.year = 0;
		}
		if (a.track_count < 0) {
			a.track_count = 0;
		}
		char tag[96] = "";
		extract_primary_tag(&doc, obj, tag, sizeof(tag));
		emby_art_url_from(base_url, token, a.id, tag, EMBY_ART_PX, a.cover, sizeof(a.cover));
		out[count++] = a;
	}
	json_free(&doc);
	return count;
}

int emby_parse_genres_json(const char *json, emby_genre_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(json, &doc)) {
		return -1;
	}
	int items = extract_items_array(&doc);
	if (items < 0) {
		json_free(&doc);
		return 0;
	}
	int len = json_len(&doc, items);
	int count = 0;
	for (int i = 0; i < len && count < max; i++) {
		int obj = json_at(&doc, items, i);
		if (obj < 0) {
			continue;
		}
		emby_genre_t g;
		memset(&g, 0, sizeof(g));
		if (!json_obj_str(&doc, obj, "Id", g.id, sizeof(g.id)) || !g.id[0]) {
			continue;
		}
		if (!json_obj_str(&doc, obj, "Name", g.name, sizeof(g.name)) || !g.name[0]) {
			continue;
		}
		out[count++] = g;
	}
	json_free(&doc);
	return count;
}

int emby_parse_playlists_json(const char *json, emby_playlist_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(json, &doc)) {
		return -1;
	}
	int items = extract_items_array(&doc);
	if (items < 0) {
		json_free(&doc);
		return 0;
	}
	int len = json_len(&doc, items);
	int count = 0;
	for (int i = 0; i < len && count < max; i++) {
		int obj = json_at(&doc, items, i);
		if (obj < 0) {
			continue;
		}
		emby_playlist_t p;
		memset(&p, 0, sizeof(p));
		if (!json_obj_str(&doc, obj, "Id", p.id, sizeof(p.id)) || !p.id[0]) {
			continue;
		}
		json_obj_str(&doc, obj, "Name", p.name, sizeof(p.name));
		if (!p.name[0]) {
			snprintf(p.name, sizeof(p.name), "%s", tr("emby_untitled_playlist"));
		}
		p.track_count = (int)json_obj_long(&doc, obj, "ChildCount", 0);
		if (p.track_count < 0) {
			p.track_count = 0;
		}
		out[count++] = p;
	}
	json_free(&doc);
	return count;
}

int emby_parse_tracks_json(const char *json, const char *base_url, const char *token, const char *fixed_album_id,
						   const char *fixed_album_title, const char *fixed_album_cover, emby_track_t *out, int max) {
	json_doc_t doc;
	if (!json_parse(json, &doc)) {
		return -1;
	}
	int items = extract_items_array(&doc);
	if (items < 0) {
		json_free(&doc);
		return 0;
	}
	int len = json_len(&doc, items);
	int count = 0;
	for (int i = 0; i < len && count < max; i++) {
		int obj = json_at(&doc, items, i);
		if (obj < 0) {
			continue;
		}
		if (parse_track_obj(&doc, obj, base_url, token, fixed_album_id, fixed_album_title, fixed_album_cover,
							&out[count])) {
			count++;
		}
	}
	json_free(&doc);
	return count;
}

// ---------------------------------------------------------------------------
// Library browsing endpoints
// ---------------------------------------------------------------------------

int emby_recent_albums(emby_album_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));

	int lim = max < EMBY_RECENT_LIMIT ? max : EMBY_RECENT_LIMIT;
	char path[512];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items/Latest?IncludeItemTypes=MusicAlbum&Limit=%d&Fields=ProductionYear,ChildCount,AlbumArtist",
			 enc_uid, lim);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_albums_json(body, addr, tok, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_artists(int offset, emby_artist_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));

	char path[512];
	snprintf(path, sizeof(path),
			 "/emby/Artists/AlbumArtists?UserId=%s&Recursive=true&SortBy=SortName&SortOrder=Ascending"
			 "&Fields=ItemCounts&StartIndex=%d&Limit=%d",
			 enc_uid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_artists_json(body, addr, tok, out, max);
	free(body);
	if (n == 0 && offset == 0) {
		snprintf(path, sizeof(path),
				 "/emby/Artists?UserId=%s&Recursive=true&SortBy=SortName&SortOrder=Ascending"
				 "&Fields=ItemCounts&StartIndex=%d&Limit=%d",
				 enc_uid, offset, max);
		if (!api_get(path, &body)) {
			return -1;
		}
		n = emby_parse_artists_json(body, addr, tok, out, max);
		free(body);
	}
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_albums(int offset, emby_album_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));

	char path[512];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?IncludeItemTypes=MusicAlbum&Recursive=true&SortBy=SortName&SortOrder=Ascending"
			 "&Fields=ProductionYear,ChildCount,AlbumArtist&StartIndex=%d&Limit=%d",
			 enc_uid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_albums_json(body, addr, tok, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_genres(int offset, emby_genre_t *out, int max) {
	char uid[EMBY_ID_MAX];
	snapshot_creds(NULL, 0, uid, sizeof(uid), NULL, 0, NULL, 0);
	char enc_uid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));

	char path[512];
	snprintf(path, sizeof(path),
			 "/emby/MusicGenres?UserId=%s&Recursive=true&SortBy=SortName&SortOrder=Ascending"
			 "&StartIndex=%d&Limit=%d",
			 enc_uid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_genres_json(body, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_artist_albums(const char *artist_id, int offset, emby_album_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192], enc_aid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(artist_id ? artist_id : "", enc_aid, sizeof(enc_aid));

	char path[640];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?IncludeItemTypes=MusicAlbum&Recursive=true&AlbumArtistIds=%s"
			 "&SortBy=ProductionYear,SortName&SortOrder=Ascending&Fields=ProductionYear,ChildCount,AlbumArtist"
			 "&StartIndex=%d&Limit=%d",
			 enc_uid, enc_aid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_albums_json(body, addr, tok, out, max);
	free(body);
	if (n == 0 && offset == 0) {
		snprintf(path, sizeof(path),
				 "/emby/Users/%s/Items?IncludeItemTypes=MusicAlbum&Recursive=true&ArtistIds=%s"
				 "&SortBy=ProductionYear,SortName&SortOrder=Ascending&Fields=ProductionYear,ChildCount,AlbumArtist"
				 "&StartIndex=%d&Limit=%d",
				 enc_uid, enc_aid, offset, max);
		if (!api_get(path, &body)) {
			return -1;
		}
		n = emby_parse_albums_json(body, addr, tok, out, max);
		free(body);
	}
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_genre_albums(const char *genre_id, int offset, emby_album_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192], enc_gid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(genre_id ? genre_id : "", enc_gid, sizeof(enc_gid));

	char path[640];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?IncludeItemTypes=MusicAlbum&Recursive=true&GenreIds=%s"
			 "&SortBy=SortName&SortOrder=Ascending&Fields=ProductionYear,ChildCount,AlbumArtist"
			 "&StartIndex=%d&Limit=%d",
			 enc_uid, enc_gid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_albums_json(body, addr, tok, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_playlists(int offset, emby_playlist_t *out, int max) {
	char uid[EMBY_ID_MAX];
	snapshot_creds(NULL, 0, uid, sizeof(uid), NULL, 0, NULL, 0);
	char enc_uid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));

	char path[512];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?IncludeItemTypes=Playlist&Recursive=true&SortBy=SortName&SortOrder=Ascending"
			 "&Fields=ChildCount&StartIndex=%d&Limit=%d",
			 enc_uid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_playlists_json(body, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_album_tracks(const char *album_id, const char *fallback_album_title, const char *fallback_album_cover,
					  int offset, emby_track_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192], enc_aid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(album_id ? album_id : "", enc_aid, sizeof(enc_aid));

	char path[640];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?ParentId=%s&IncludeItemTypes=Audio"
			 "&SortBy=ParentIndexNumber,IndexNumber,SortName&SortOrder=Ascending"
			 "&Fields=ProductionYear,AlbumArtist,MediaSources&StartIndex=%d&Limit=%d",
			 enc_uid, enc_aid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_tracks_json(body, addr, tok, album_id, fallback_album_title, fallback_album_cover, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_playlist_tracks(const char *playlist_id, int offset, emby_track_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192], enc_pid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(playlist_id ? playlist_id : "", enc_pid, sizeof(enc_pid));

	char path[640];
	snprintf(path, sizeof(path),
			 "/emby/Playlists/%s/Items?UserId=%s&Fields=ProductionYear,AlbumArtist,MediaSources"
			 "&StartIndex=%d&Limit=%d",
			 enc_pid, enc_uid, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_tracks_json(body, addr, tok, NULL, NULL, NULL, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_random_tracks(emby_track_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));

	int lim = max < EMBY_SHUFFLE_LIMIT ? max : EMBY_SHUFFLE_LIMIT;
	char path[512];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?IncludeItemTypes=Audio&Recursive=true&SortBy=Random&Limit=%d"
			 "&Fields=ProductionYear,AlbumArtist,MediaSources",
			 enc_uid, lim);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_tracks_json(body, addr, tok, NULL, NULL, NULL, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_search_tracks(const char *query, int offset, emby_track_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192], enc_q[384];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(query ? query : "", enc_q, sizeof(enc_q));

	char path[896];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?SearchTerm=%s&IncludeItemTypes=Audio&Recursive=true"
			 "&Fields=ProductionYear,AlbumArtist,MediaSources&StartIndex=%d&Limit=%d",
			 enc_uid, enc_q, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_tracks_json(body, addr, tok, NULL, NULL, NULL, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_search_albums(const char *query, int offset, emby_album_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192], enc_q[384];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(query ? query : "", enc_q, sizeof(enc_q));

	char path[896];
	snprintf(path, sizeof(path),
			 "/emby/Users/%s/Items?SearchTerm=%s&IncludeItemTypes=MusicAlbum&Recursive=true"
			 "&Fields=ProductionYear,ChildCount,AlbumArtist&StartIndex=%d&Limit=%d",
			 enc_uid, enc_q, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_albums_json(body, addr, tok, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

int emby_search_artists(const char *query, int offset, emby_artist_t *out, int max) {
	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	char enc_uid[192], enc_q[384];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));
	http_url_encode(query ? query : "", enc_q, sizeof(enc_q));

	char path[896];
	snprintf(path, sizeof(path),
			 "/emby/Artists?UserId=%s&SearchTerm=%s&Recursive=true&Fields=ItemCounts&StartIndex=%d&Limit=%d",
			 enc_uid, enc_q, offset, max);

	char *body = NULL;
	if (!api_get(path, &body)) {
		return -1;
	}
	int n = emby_parse_artists_json(body, addr, tok, out, max);
	free(body);
	if (n < 0) {
		set_error("%s", tr("emby_unreadable_reply"));
	}
	return n;
}

// ---------------------------------------------------------------------------
// Remote control REST endpoints
// ---------------------------------------------------------------------------

typedef struct {
	char id[EMBY_ID_MAX];
	char type[32];
	emby_track_t track;
	bool valid_track;
} resolved_entry_t;

int emby_resolve_play_items(const char *const *item_ids, int id_count, emby_track_t *out, int max) {
	if (!item_ids || id_count <= 0 || !out || max <= 0) {
		return 0;
	}

	char addr[EMBY_ADDR_MAX], uid[EMBY_ID_MAX], tok[EMBY_TOKEN_MAX];
	snapshot_creds(addr, sizeof(addr), uid, sizeof(uid), tok, sizeof(tok), NULL, 0);
	if (!addr[0] || !uid[0] || !tok[0]) {
		set_error("%s", tr("emby_not_configured"));
		return -1;
	}
	char enc_uid[192];
	http_url_encode(uid, enc_uid, sizeof(enc_uid));

	resolved_entry_t *entries = calloc((size_t)id_count, sizeof(*entries));
	if (!entries) {
		return -1;
	}

	// Fetch metadata in batches of up to 40 IDs so the URL stays well inside
	// http.c's 2048-byte path buffer even with 32-char UUIDs.
	const int batch_size = 40;
	for (int start = 0; start < id_count; start += batch_size) {
		int end = start + batch_size;
		if (end > id_count) {
			end = id_count;
		}
		char ids_csv[1024];
		size_t pos = 0;
		ids_csv[0] = '\0';
		for (int i = start; i < end; i++) {
			if (!item_ids[i] || !item_ids[i][0]) {
				continue;
			}
			char enc_one[128];
			http_url_encode(item_ids[i], enc_one, sizeof(enc_one));
			if (pos > 0 && pos + 1 < sizeof(ids_csv)) {
				ids_csv[pos++] = ',';
			}
			int w = snprintf(ids_csv + pos, sizeof(ids_csv) - pos, "%s", enc_one);
			if (w > 0) {
				pos += (size_t)w;
				if (pos >= sizeof(ids_csv)) {
					pos = sizeof(ids_csv) - 1;
				}
			}
		}
		if (!ids_csv[0]) {
			continue;
		}

		char path[1280];
		snprintf(path, sizeof(path), "/emby/Users/%s/Items?Ids=%s&Fields=ProductionYear,AlbumArtist,MediaSources",
				 enc_uid, ids_csv);
		char *body = NULL;
		if (!api_get(path, &body)) {
			free(entries);
			return -1;
		}

		json_doc_t doc;
		if (json_parse(body, &doc)) {
			int items = extract_items_array(&doc);
			int len = items >= 0 ? json_len(&doc, items) : 0;
			for (int k = 0; k < len; k++) {
				int obj = json_at(&doc, items, k);
				char id[EMBY_ID_MAX] = "";
				if (!json_obj_str(&doc, obj, "Id", id, sizeof(id)) || !id[0]) {
					continue;
				}
				for (int i = start; i < end; i++) {
					if (item_ids[i] && strcmp(item_ids[i], id) == 0 && !entries[i].id[0]) {
						snprintf(entries[i].id, sizeof(entries[i].id), "%s", id);
						json_obj_str(&doc, obj, "Type", entries[i].type, sizeof(entries[i].type));
						if (strcasecmp(entries[i].type, "Audio") == 0) {
							entries[i].valid_track =
								parse_track_obj(&doc, obj, addr, tok, NULL, NULL, NULL, &entries[i].track);
						}
					}
				}
			}
			json_free(&doc);
		}
		free(body);
	}

	int total = 0;
	for (int i = 0; i < id_count && total < max; i++) {
		if (!entries[i].id[0]) {
			continue;
		}
		if (strcasecmp(entries[i].type, "Audio") == 0) {
			if (entries[i].valid_track) {
				out[total++] = entries[i].track;
			}
		} else if (strcasecmp(entries[i].type, "Playlist") == 0) {
			int n = emby_playlist_tracks(entries[i].id, 0, out + total, max - total);
			if (n > 0) {
				total += n;
			}
		} else if (strcasecmp(entries[i].type, "MusicArtist") == 0) {
			char enc_id[192], path[640];
			http_url_encode(entries[i].id, enc_id, sizeof(enc_id));
			snprintf(path, sizeof(path),
					 "/emby/Users/%s/Items?IncludeItemTypes=Audio&Recursive=true&AlbumArtistIds=%s"
					 "&SortBy=Album,ParentIndexNumber,IndexNumber,SortName&SortOrder=Ascending"
					 "&Fields=ProductionYear,AlbumArtist,MediaSources&Limit=%d",
					 enc_uid, enc_id, max - total);
			char *body = NULL;
			if (api_get(path, &body)) {
				int n = emby_parse_tracks_json(body, addr, tok, NULL, NULL, NULL, out + total, max - total);
				if (n > 0) {
					total += n;
				}
				free(body);
			}
		} else if (strcasecmp(entries[i].type, "MusicGenre") == 0) {
			char enc_id[192], path[640];
			http_url_encode(entries[i].id, enc_id, sizeof(enc_id));
			snprintf(path, sizeof(path),
					 "/emby/Users/%s/Items?IncludeItemTypes=Audio&Recursive=true&GenreIds=%s"
					 "&SortBy=Album,ParentIndexNumber,IndexNumber,SortName&SortOrder=Ascending"
					 "&Fields=ProductionYear,AlbumArtist,MediaSources&Limit=%d",
					 enc_uid, enc_id, max - total);
			char *body = NULL;
			if (api_get(path, &body)) {
				int n = emby_parse_tracks_json(body, addr, tok, NULL, NULL, NULL, out + total, max - total);
				if (n > 0) {
					total += n;
				}
				free(body);
			}
		} else {
			char enc_id[192], path[640];
			http_url_encode(entries[i].id, enc_id, sizeof(enc_id));
			snprintf(path, sizeof(path),
					 "/emby/Users/%s/Items?ParentId=%s&IncludeItemTypes=Audio&Recursive=true"
					 "&SortBy=ParentIndexNumber,IndexNumber,SortName&SortOrder=Ascending"
					 "&Fields=ProductionYear,AlbumArtist,MediaSources&Limit=%d",
					 enc_uid, enc_id, max - total);
			char *body = NULL;
			if (api_get(path, &body)) {
				int n = emby_parse_tracks_json(body, addr, tok, NULL, NULL, NULL, out + total, max - total);
				if (n > 0) {
					total += n;
				}
				free(body);
			}
		}
	}

	free(entries);
	return total;
}

bool emby_report_capabilities(const char *payload_json) {
	return api_post_empty_ok("/emby/Sessions/Capabilities/Full", payload_json);
}

bool emby_report_playing(const char *payload_json) {
	return api_post_empty_ok("/emby/Sessions/Playing", payload_json);
}

bool emby_report_progress(const char *payload_json) {
	return api_post_empty_ok("/emby/Sessions/Playing/Progress", payload_json);
}

bool emby_report_stopped(const char *payload_json) {
	return api_post_empty_ok("/emby/Sessions/Playing/Stopped", payload_json);
}
