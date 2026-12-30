#include "plexcontrol.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "src/system/core/utils.h"
#include "src/system/device/sysinfo.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/plextimeline.h"

#define CLIENTS_MAX 8
#define REQUEST_MAX 8192
#define REPLY_MAX 2048
#define READ_TIMEOUT_MS 10000
#define SEND_TIMEOUT_SECS 3
#define LONG_POLL_MS 8000
#define HOLD_CHECK_MS 200

#define XML_HEADER "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"

typedef struct {
	int fd;
	char address[INET_ADDRSTRLEN];
	char request[REQUEST_MAX];
	size_t used;
	int64_t deadline_ms;
	bool holding; // the request is complete, answered on a change or at deadline_ms
	unsigned held_revision;
} client_t;

static client_t clients[CLIENTS_MAX];
static pthread_t service;
static bool running;
static int listener = -1;
static int stop_pipe[2] = {-1, -1};
static char last_logged[128];
static unsigned sent_revision; // of the last timeline sent
static plexcontrol_handler_t handler;

static int64_t now_ms(void) {
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// ---------------------------------------------------------------------------
// requests
// ---------------------------------------------------------------------------

static int hex_digit(char c) { return isdigit((unsigned char)c) ? c - '0' : tolower((unsigned char)c) - 'a' + 10; }

// Copies `length` characters of `text`, undoing URL encoding.
static void url_decode(const char *text, size_t length, char *out, size_t size) {
	size_t used = 0;
	for (size_t i = 0; i < length && used + 1 < size; i++) {
		char c = text[i] == '+' ? ' ' : text[i];
		if (c == '%' && i + 2 < length && isxdigit((unsigned char)text[i + 1]) && isxdigit((unsigned char)text[i + 2])) {
			c = (char)(hex_digit(text[i + 1]) * 16 + hex_digit(text[i + 2]));
			i += 2;
		}
		out[used++] = c;
	}
	out[used] = '\0';
}

// Copies the decoded value of query parameter `name`. False when it is absent.
static bool query_value(const char *query, const char *name, char *out, size_t size) {
	size_t name_len = strlen(name);
	while (query && *query) {
		size_t length = strcspn(query, "&");
		if (length > name_len && strncmp(query, name, name_len) == 0 && query[name_len] == '=') {
			url_decode(query + name_len + 1, length - name_len - 1, out, size);
			return true;
		}
		query += length;
		query += *query == '&';
	}
	return false;
}

static void print_name(const char *name, size_t length) {
	putchar(' ');
	for (size_t i = 0; i < length && i < 40; i++) {
		putchar(isalnum((unsigned char)name[i]) || strchr("-_/.:", name[i]) ? name[i] : '?');
	}
}

// Logs a request once until a different path arrives: names of its parameters and Plex headers, never their values.
static void log_request(const client_t *c, const char *path, const char *query, const char *headers) {
	if (strncmp(path, last_logged, sizeof(last_logged) - 1) == 0) {
		return;
	}
	snprintf(last_logged, sizeof(last_logged), "%s", path);

	printf("plexcontrol: %s asked for", c->address);
	print_name(path, strlen(path));
	printf(", parameters:");
	while (query && *query) {
		print_name(query, strcspn(query, "=&"));
		query += strcspn(query, "&");
		query += *query == '&';
	}
	printf(", headers:");
	for (const char *line = headers; line && *line;) {
		if (strncasecmp(line, "X-Plex-", 7) == 0) {
			print_name(line, strcspn(line, ":\r\n"));
		}
		line = strchr(line, '\n');
		line += line != NULL;
	}
	putchar('\n');
}

// ---------------------------------------------------------------------------
// replies
// ---------------------------------------------------------------------------

static void close_client(client_t *c) {
	close(c->fd);
	c->fd = -1;
	c->used = 0;
	c->holding = false;
}

static void send_reply(client_t *c, const char *status, const char *body) {
	char id[PLEX_ID_MAX];
	char reply[REPLY_MAX + 512];
	plex_client_id(id, sizeof(id));
	int length = snprintf(reply, sizeof(reply),
						  "HTTP/1.1 %s\r\n"
						  "Content-Type: text/xml;charset=utf-8\r\n"
						  "Content-Length: %zu\r\n"
						  "X-Plex-Client-Identifier: %s\r\n"
						  "X-Plex-Protocol: 1.0\r\n"
						  "Connection: close\r\n\r\n%s",
						  status, strlen(body), id, body);
	size_t total = (size_t)length < sizeof(reply) ? (size_t)length : sizeof(reply) - 1;
	for (size_t sent = 0; sent < total;) {
		ssize_t n = send(c->fd, reply + sent, total - sent, MSG_NOSIGNAL);
		if (n <= 0) {
			break;
		}
		sent += (size_t)n;
	}
	shutdown(c->fd, SHUT_WR);
	close_client(c);
}

static void send_status(client_t *c, int code, const char *status) {
	char line[64];
	char body[160];
	snprintf(line, sizeof(line), "%d %s", code, status);
	snprintf(body, sizeof(body), XML_HEADER "<Response code=\"%d\" status=\"%s\"/>", code, status);
	send_reply(c, line, body);
}

static void xml_escape(const char *text, char *out, size_t size) {
	size_t used = 0;
	out[0] = '\0';
	for (; *text; text++) {
		char plain[2] = {*text, '\0'};
		const char *piece = *text == '&' ? "&amp;" : *text == '<' ? "&lt;" : *text == '>' ? "&gt;" : *text == '"' ? "&quot;" : plain;
		size_t length = strlen(piece);
		if (used + length >= size) {
			return;
		}
		memcpy(out + used, piece, length + 1);
		used += length;
	}
}

static void send_identity(client_t *c) {
	char id[PLEX_ID_MAX];
	char name[256];
	char version[128];
	char body[REPLY_MAX];
	plex_client_id(id, sizeof(id));
	xml_escape(plex_device_name(), name, sizeof(name));
	xml_escape(sysinfo_os_version(), version, sizeof(version));
	snprintf(body, sizeof(body),
			 XML_HEADER "<MediaContainer size=\"1\"><Player title=\"%s\" machineIdentifier=\"%s\" product=\"" PLEX_PRODUCT "\" version=\"%s\" "
						"platform=\"" PLEX_PLATFORM "\" platformVersion=\"%s\" protocol=\"plex\" protocolVersion=\"1\" "
						"protocolCapabilities=\"timeline,playback,playqueues,playqueues-creation\" deviceClass=\"pc\"/></MediaContainer>",
			 name, id, version, version);
	send_reply(c, "200 OK", body);
}

static void send_timeline(client_t *c, const char *query) {
	char command[16] = "0";
	char body[REPLY_MAX];
	query_value(query, "commandID", command, sizeof(command));
	sent_revision = plextimeline_revision();
	plextimeline_xml(strtol(command, NULL, 10), body, sizeof(body));
	send_reply(c, "200 OK", body);
}

// ---------------------------------------------------------------------------
// commands
// ---------------------------------------------------------------------------

static long query_long(const char *query, const char *name, long fallback) {
	char text[24];
	char *end = NULL;
	if (!query_value(query, name, text, sizeof(text))) {
		return fallback;
	}
	long value = strtol(text, &end, 10);
	return end != text ? value : fallback;
}

// Copies a text parameter. Plexamp sends "undefined" for one it leaves out.
static void query_text(const char *query, const char *name, char *out, size_t size) {
	if (!query_value(query, name, out, size) || strcmp(out, "undefined") == 0) {
		out[0] = '\0';
	}
}

// Reads the command `path` names. False when it is not one of this player's.
static bool parse_command(const char *path, const char *query, plexcontrol_command_t *out) {
	static const struct {
		const char *name;
		plexcontrol_action_t action;
	} ACTIONS[] = {
		{"playMedia", PLEXCONTROL_PLAY_MEDIA},
		{"createPlayQueue", PLEXCONTROL_PLAY_MEDIA},
		{"refreshPlayQueue", PLEXCONTROL_REFRESH_QUEUE},
		{"play", PLEXCONTROL_PLAY},
		{"pause", PLEXCONTROL_PAUSE},
		{"playPause", PLEXCONTROL_PLAY_PAUSE},
		{"stop", PLEXCONTROL_STOP},
		{"skipNext", PLEXCONTROL_NEXT},
		{"skipPrevious", PLEXCONTROL_PREVIOUS},
		{"skipTo", PLEXCONTROL_SKIP_TO},
		{"seekTo", PLEXCONTROL_SEEK},
		{"stepForward", PLEXCONTROL_STEP_FORWARD},
		{"stepBack", PLEXCONTROL_STEP_BACK},
		{"setParameters", PLEXCONTROL_SET_PARAMETERS},
	};
	static const char PREFIX[] = "/player/playback/";
	if (strncmp(path, PREFIX, sizeof(PREFIX) - 1) != 0) {
		return false;
	}
	size_t found = 0;
	size_t count = sizeof(ACTIONS) / sizeof(ACTIONS[0]);
	while (found < count && strcmp(path + sizeof(PREFIX) - 1, ACTIONS[found].name) != 0) {
		found++;
	}
	if (found == count) {
		return false;
	}

	char container[128];
	memset(out, 0, sizeof(*out));
	out->action = ACTIONS[found].action;
	query_text(query, "machineIdentifier", out->server_id, sizeof(out->server_id));
	query_text(query, "uri", out->uri, sizeof(out->uri));
	query_text(query, "key", out->key, sizeof(out->key));
	query_text(query, "containerKey", container, sizeof(container));
	out->queue_id = query_long(query, "playQueueID", 0);
	sscanf(container, "/playQueues/%ld", &out->queue_id);
	out->queue_item_id = query_long(query, "playQueueItemID", 0);
	out->offset_ms = query_long(query, "offset", 0);
	out->paused = query_long(query, "paused", 0) == 1;
	out->volume = (int)query_long(query, "volume", -1);
	out->repeat = (int)query_long(query, "repeat", -1);
	out->shuffle = (int)query_long(query, "shuffle", -1);
	return true;
}

// True when the request names another player as its target.
static bool is_for_other_player(const char *headers) {
	static const char NAME[] = "X-Plex-Target-Client-Identifier:";
	char id[PLEX_ID_MAX];
	plex_client_id(id, sizeof(id));
	for (const char *line = headers; line && *line;) {
		if (strncasecmp(line, NAME, sizeof(NAME) - 1) == 0) {
			const char *value = line + sizeof(NAME) - 1;
			value += strspn(value, " ");
			return strcspn(value, "\r\n") != strlen(id) || strncmp(value, id, strlen(id)) != 0;
		}
		line = strchr(line, '\n');
		line += line != NULL;
	}
	return false;
}

// Splits the request line in place. False when it is malformed.
static bool split_request(char *request, char **path, char **query, char **headers) {
	char *line_end = strstr(request, "\r\n");
	char *target = strchr(request, ' ');
	if (!line_end || !target || target > line_end) {
		return false;
	}
	*line_end = '\0';
	*headers = line_end + 2;
	*path = target + 1;
	(*path)[strcspn(*path, " ")] = '\0';
	*query = strchr(*path, '?');
	if (*query) {
		*(*query)++ = '\0';
	}
	return (*path)[0] == '/';
}

static void answer(client_t *c) {
	char request[REQUEST_MAX];
	char *path;
	char *query;
	char *headers;
	memcpy(request, c->request, c->used + 1);
	if (!split_request(request, &path, &query, &headers)) {
		send_status(c, 400, "Bad Request");
		return;
	}
	log_request(c, path, query, headers);

	plexcontrol_command_t command;
	if (strncmp(c->request, "GET ", 4) != 0) {
		send_status(c, 405, "Method Not Allowed");
	} else if (strcmp(path, "/resources") == 0) {
		send_identity(c);
	} else if (strcmp(path, "/player/timeline/poll") == 0) {
		char wait[4] = "";
		if (!c->holding && sent_revision == plextimeline_revision() && query_value(query, "wait", wait, sizeof(wait)) && strcmp(wait, "1") == 0) {
			c->holding = true;
			c->held_revision = sent_revision;
			c->deadline_ms = now_ms() + LONG_POLL_MS;
			return;
		}
		send_timeline(c, query);
	} else if (strcmp(path, "/player/timeline/subscribe") == 0 || strcmp(path, "/player/timeline/unsubscribe") == 0) {
		send_status(c, 200, "OK");
	} else if (parse_command(path, query, &command)) {
		if (is_for_other_player(headers)) {
			send_status(c, 404, "Not Found");
		} else if (handler && handler(&command)) {
			send_status(c, 200, "OK");
		} else {
			send_status(c, 500, "Internal Server Error");
		}
	} else if (strncmp(path, "/player/", 8) == 0) {
		send_status(c, 501, "Not Implemented");
	} else {
		send_status(c, 404, "Not Found");
	}
}

// ---------------------------------------------------------------------------
// sockets
// ---------------------------------------------------------------------------

static void accept_client(void) {
	struct sockaddr_in from;
	socklen_t length = sizeof(from);
	int fd = accept(listener, (struct sockaddr *)&from, &length);
	if (fd < 0) {
		return;
	}
	client_t *slot = NULL;
	for (int i = 0; i < CLIENTS_MAX && !slot; i++) {
		slot = clients[i].fd < 0 ? &clients[i] : NULL;
	}
	if (!slot) {
		close(fd);
		return;
	}
	struct timeval timeout = {.tv_sec = SEND_TIMEOUT_SECS};
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	slot->fd = fd;
	slot->used = 0;
	slot->holding = false;
	slot->deadline_ms = now_ms() + READ_TIMEOUT_MS;
	inet_ntop(AF_INET, &from.sin_addr, slot->address, sizeof(slot->address));
}

static void read_client(client_t *c) {
	char ignored[256];
	char *into = c->holding ? ignored : c->request + c->used;
	size_t room = c->holding ? sizeof(ignored) : sizeof(c->request) - 1 - c->used;
	ssize_t n = recv(c->fd, into, room, MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
		return;
	}
	if (n <= 0) {
		close_client(c);
		return;
	}
	if (c->holding) {
		return;
	}
	c->used += (size_t)n;
	c->request[c->used] = '\0';
	if (strstr(c->request, "\r\n\r\n")) {
		answer(c);
	} else if (c->used >= sizeof(c->request) - 1) {
		send_status(c, 431, "Request Header Fields Too Large");
	}
}

static void expire_clients(void) {
	int64_t now = now_ms();
	for (int i = 0; i < CLIENTS_MAX; i++) {
		client_t *c = &clients[i];
		bool changed = c->holding && c->held_revision != plextimeline_revision();
		if (c->fd < 0 || (now < c->deadline_ms && !changed)) {
			continue;
		}
		if (c->holding) {
			answer(c);
		} else {
			close_client(c);
		}
	}
}

// Milliseconds until clients need attention, or -1 when none is connected.
static int next_deadline(void) {
	int64_t now = now_ms();
	int64_t soonest = -1;
	for (int i = 0; i < CLIENTS_MAX; i++) {
		if (clients[i].fd >= 0) {
			int64_t left = clients[i].deadline_ms > now ? clients[i].deadline_ms - now : 0;
			if (clients[i].holding && left > HOLD_CHECK_MS) {
				left = HOLD_CHECK_MS;
			}
			soonest = soonest < 0 || left < soonest ? left : soonest;
		}
	}
	return (int)soonest;
}

static void *serve(void *arg) {
	(void)arg;
	thread_be_low_priority("plex control");
	for (;;) {
		struct pollfd watched[2 + CLIENTS_MAX] = {{.fd = stop_pipe[0], .events = POLLIN}, {.fd = listener, .events = POLLIN}};
		for (int i = 0; i < CLIENTS_MAX; i++) {
			watched[2 + i] = (struct pollfd){.fd = clients[i].fd, .events = POLLIN};
		}
		if (poll(watched, 2 + CLIENTS_MAX, next_deadline()) < 0 && errno != EINTR) {
			break;
		}
		if (watched[0].revents) {
			break;
		}
		for (int i = 0; i < CLIENTS_MAX; i++) {
			if (watched[2 + i].fd >= 0 && watched[2 + i].revents) {
				read_client(&clients[i]);
			}
		}
		if (watched[1].revents) {
			accept_client();
		}
		expire_clients();
	}
	for (int i = 0; i < CLIENTS_MAX; i++) {
		if (clients[i].fd >= 0) {
			close_client(&clients[i]);
		}
	}
	return NULL;
}

static int listen_on(int port) {
	int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		return -1;
	}
	int one = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons((uint16_t)port), .sin_addr.s_addr = htonl(INADDR_ANY)};
	if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0 || listen(fd, CLIENTS_MAX) != 0) {
		fprintf(stderr, "plexcontrol: port %d unavailable: %s\n", port, strerror(errno));
		close(fd);
		return -1;
	}
	return fd;
}

static void close_sockets(void) {
	close(listener);
	close(stop_pipe[0]);
	close(stop_pipe[1]);
	listener = stop_pipe[0] = stop_pipe[1] = -1;
}

void plexcontrol_set_handler(plexcontrol_handler_t new_handler) { handler = new_handler; }

bool plexcontrol_start(void) {
	if (running) {
		return true;
	}
	for (int i = 0; i < CLIENTS_MAX; i++) {
		clients[i].fd = -1;
	}
	last_logged[0] = '\0';
	listener = listen_on(PLEXCONTROL_PORT);
	if (listener < 0) {
		return false;
	}
	if (pipe(stop_pipe) != 0) {
		close(listener);
		listener = -1;
		return false;
	}
	fcntl(stop_pipe[0], F_SETFD, FD_CLOEXEC);
	fcntl(stop_pipe[1], F_SETFD, FD_CLOEXEC);
	running = pthread_create(&service, NULL, serve, NULL) == 0;
	if (!running) {
		close_sockets();
		return false;
	}
	printf("plexcontrol: listening on port %d\n", PLEXCONTROL_PORT);
	return true;
}

void plexcontrol_stop(void) {
	if (!running) {
		return;
	}
	if (write(stop_pipe[1], "x", 1) != 1) {
		fprintf(stderr, "plexcontrol: cannot signal the service: %s\n", strerror(errno));
		return;
	}
	pthread_join(service, NULL);
	running = false;
	close_sockets();
	printf("plexcontrol: stopped\n");
}
