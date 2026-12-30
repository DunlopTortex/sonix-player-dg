#include "embyws.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include "src/system/net/http.h"
#include "src/system/net/tls.h"

#define WS_CONNECT_TIMEOUT_MS 10000
#define WS_IDLE_POLL_SECS 2
#define WS_READ_TIMEOUT_MS 90000
#define WS_MAX_FRAME_BYTES (2 * 1024 * 1024)
#define WS_MAX_HEADER_BYTES 16384

#define OP_CONTINUATION 0x0
#define OP_TEXT 0x1
#define OP_CLOSE 0x8
#define OP_PING 0x9
#define OP_PONG 0xA

struct embyws {
	char host[256];
	int port;
	bool tls_mode;
	char path[1024];
	char extra_headers[768];

	embyws_callbacks_t cbs;
	void *user;

	pthread_mutex_t lock;
	int fd;
	tls_conn_t *tls;
	volatile bool closed;

	// Small read buffer so handshake overshoot bytes aren't lost.
	unsigned char rbuf[4096];
	size_t rpos;
	size_t rlen;

	uint64_t last_rx_ms;
};

static uint64_t mono_ms(void) {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void fill_random(unsigned char *dst, size_t len) {
	FILE *f = fopen("/dev/urandom", "rb");
	bool ok = f && fread(dst, 1, len, f) == len;
	if (f) {
		fclose(f);
	}
	if (!ok) {
		unsigned int s = (unsigned int)time(NULL) ^ (unsigned int)getpid() ^ (unsigned int)(uintptr_t)dst;
		for (size_t i = 0; i < len; i++) {
			s = s * 1103515245u + 12345u;
			dst[i] = (unsigned char)((s >> 16) & 0xff);
		}
	}
}

void embyws_base64_encode(const unsigned char *in, size_t len, char *out, size_t out_size) {
	static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	if (!out || out_size == 0) {
		return;
	}
	size_t o = 0;
	for (size_t i = 0; i < len && o + 4 < out_size;) {
		unsigned int b0 = in[i++];
		int has1 = i < len;
		unsigned int b1 = has1 ? in[i++] : 0;
		int has2 = i < len;
		unsigned int b2 = has2 ? in[i++] : 0;

		out[o++] = B64[b0 >> 2];
		out[o++] = B64[((b0 & 0x03) << 4) | (b1 >> 4)];
		out[o++] = has1 ? B64[((b1 & 0x0f) << 2) | (b2 >> 6)] : '=';
		out[o++] = has2 ? B64[b2 & 0x3f] : '=';
	}
	out[o < out_size ? o : out_size - 1] = '\0';
}

static bool parse_base_url(const char *base_url, const char *token, const char *device_id, embyws_t *ws) {
	if (!base_url || !base_url[0]) {
		return false;
	}
	const char *p = base_url;
	if (strncasecmp(p, "https://", 8) == 0) {
		ws->tls_mode = true;
		ws->port = 443;
		p += 8;
	} else if (strncasecmp(p, "http://", 7) == 0) {
		ws->tls_mode = false;
		ws->port = 80;
		p += 7;
	} else if (strncasecmp(p, "wss://", 6) == 0) {
		ws->tls_mode = true;
		ws->port = 443;
		p += 6;
	} else if (strncasecmp(p, "ws://", 5) == 0) {
		ws->tls_mode = false;
		ws->port = 80;
		p += 5;
	} else {
		ws->tls_mode = false;
		ws->port = 8096;
	}

	const char *slash = strchr(p, '/');
	const char *host_end = slash ? slash : p + strlen(p);

	if (*p == '[') {
		const char *rb = memchr(p, ']', (size_t)(host_end - p));
		if (!rb || rb == p + 1) {
			return false;
		}
		size_t hlen = (size_t)(rb - p - 1);
		if (hlen >= sizeof(ws->host)) {
			return false;
		}
		memcpy(ws->host, p + 1, hlen);
		ws->host[hlen] = '\0';
		if (rb + 1 < host_end && rb[1] == ':') {
			ws->port = atoi(rb + 2);
		}
	} else {
		const char *colon = memchr(p, ':', (size_t)(host_end - p));
		size_t hlen = (size_t)((colon ? colon : host_end) - p);
		if (hlen == 0 || hlen >= sizeof(ws->host)) {
			return false;
		}
		memcpy(ws->host, p, hlen);
		ws->host[hlen] = '\0';
		if (colon) {
			ws->port = atoi(colon + 1);
		}
	}
	if (ws->port <= 0 || ws->port > 65535) {
		return false;
	}

	char prefix[256] = "";
	if (slash) {
		snprintf(prefix, sizeof(prefix), "%s", slash);
		size_t plen = strlen(prefix);
		while (plen > 0 && prefix[plen - 1] == '/') {
			prefix[--plen] = '\0';
		}
	}

	char enc_tok[384];
	char enc_dev[192];
	http_url_encode(token ? token : "", enc_tok, sizeof(enc_tok));
	http_url_encode(device_id ? device_id : "", enc_dev, sizeof(enc_dev));

	int n = snprintf(ws->path, sizeof(ws->path), "%s/embywebsocket?api_key=%s&deviceId=%s", prefix, enc_tok, enc_dev);
	return n > 0 && (size_t)n < sizeof(ws->path);
}

embyws_t *embyws_create(const char *base_url, const char *token, const char *device_id, const char *extra_headers,
						const embyws_callbacks_t *cbs, void *user) {
	embyws_t *ws = calloc(1, sizeof(*ws));
	if (!ws) {
		return NULL;
	}
	pthread_mutex_init(&ws->lock, NULL);
	ws->fd = -1;
	if (cbs) {
		ws->cbs = *cbs;
	}
	ws->user = user;
	if (extra_headers && extra_headers[0]) {
		snprintf(ws->extra_headers, sizeof(ws->extra_headers), "%s", extra_headers);
	}
	if (!parse_base_url(base_url, token, device_id, ws)) {
		pthread_mutex_destroy(&ws->lock);
		free(ws);
		return NULL;
	}
	return ws;
}

void embyws_destroy(embyws_t *ws) {
	if (!ws) {
		return;
	}
	pthread_mutex_destroy(&ws->lock);
	free(ws);
}

void embyws_close(embyws_t *ws) {
	if (!ws) {
		return;
	}
	ws->closed = true;
	pthread_mutex_lock(&ws->lock);
	int fd = ws->fd;
	if (fd >= 0) {
		shutdown(fd, SHUT_RDWR);
	}
	pthread_mutex_unlock(&ws->lock);
}

// ---------------------------------------------------------------------------
// low-level transport I/O (only called from the embyws_run thread)
// ---------------------------------------------------------------------------

static int connect_tcp(const char *host, int port, int timeout_ms, volatile bool *closed_flag) {
	struct addrinfo hints;
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;

	char port_str[16];
	snprintf(port_str, sizeof(port_str), "%d", port);

	struct addrinfo *res = NULL;
	if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
		return -1;
	}

	int fd = -1;
	for (struct addrinfo *ai = res; ai && !*closed_flag; ai = ai->ai_next) {
		int s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (s < 0) {
			continue;
		}
		int flags = fcntl(s, F_GETFL, 0);
		if (flags >= 0) {
			fcntl(s, F_SETFL, flags | O_NONBLOCK);
		}
		int rc = connect(s, ai->ai_addr, ai->ai_addrlen);
		if (rc == 0) {
			fd = s;
		} else if (errno == EINPROGRESS) {
			int waited = 0;
			while (waited < timeout_ms && !*closed_flag) {
				struct pollfd pfd = {.fd = s, .events = POLLOUT};
				int step = timeout_ms - waited;
				if (step > 500) {
					step = 500;
				}
				int pr = poll(&pfd, 1, step);
				if (pr > 0) {
					int err = 0;
					socklen_t errlen = sizeof(err);
					if (getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &errlen) == 0 && err == 0) {
						fd = s;
					}
					break;
				}
				if (pr < 0 && errno != EINTR) {
					break;
				}
				waited += step;
			}
		}
		if (fd >= 0) {
			if (flags >= 0) {
				fcntl(fd, F_SETFL, flags);
			}
			int one = 1;
			setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
			setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
			struct timeval rtv = {.tv_sec = WS_IDLE_POLL_SECS, .tv_usec = 0};
			struct timeval stv = {.tv_sec = 10, .tv_usec = 0};
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
			setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));
			break;
		}
		close(s);
	}
	freeaddrinfo(res);
	return fd;
}

static bool write_all(embyws_t *ws, const void *buf, size_t len) {
	const unsigned char *p = buf;
	size_t left = len;
	while (left > 0) {
		if (ws->closed || ws->fd < 0) {
			return false;
		}
		int n;
		if (ws->tls) {
			n = tls_write(ws->tls, p, (int)left);
		} else {
			int flags = 0;
#ifdef MSG_NOSIGNAL
			flags = MSG_NOSIGNAL;
#endif
			n = (int)send(ws->fd, p, left, flags);
		}
		if (n <= 0) {
			if (!ws->tls && n < 0 && errno == EINTR) {
				continue;
			}
			return false;
		}
		p += (size_t)n;
		left -= (size_t)n;
	}
	return true;
}

// Returns >0 bytes read, 0 on EOF, -1 on error, -2 on idle timeout.
static int raw_read_once(embyws_t *ws, unsigned char *dst, size_t cap) {
	if (ws->closed || ws->fd < 0) {
		return -1;
	}
	errno = 0;
	int n;
	if (ws->tls) {
		n = tls_read(ws->tls, dst, (int)cap);
	} else {
		n = (int)recv(ws->fd, dst, cap, 0);
	}
	if (n > 0) {
		ws->last_rx_ms = mono_ms();
		return n;
	}
	if (n == 0) {
		return 0;
	}
	if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
		return -2;
	}
	return -1;
}

// Reads one byte. When `allow_idle_tick` is true (between frames), invokes
// on_tick() on idle timeout and checks the 90s read timeout.
// Returns 0..255 on byte read, -1 on EOF/error/close.
static int read_byte(embyws_t *ws, bool allow_idle_tick) {
	for (;;) {
		if (ws->rpos < ws->rlen) {
			return ws->rbuf[ws->rpos++];
		}
		if (ws->closed) {
			return -1;
		}
		int n = raw_read_once(ws, ws->rbuf, sizeof(ws->rbuf));
		if (n > 0) {
			ws->rpos = 0;
			ws->rlen = (size_t)n;
			return ws->rbuf[ws->rpos++];
		}
		if (n == -2) {
			if (ws->closed) {
				return -1;
			}
			uint64_t now = mono_ms();
			if (now - ws->last_rx_ms >= WS_READ_TIMEOUT_MS) {
				return -1;
			}
			if (allow_idle_tick && ws->cbs.on_tick) {
				ws->cbs.on_tick(ws, ws->user);
			}
			continue;
		}
		return -1;
	}
}

static bool read_fully(embyws_t *ws, unsigned char *dst, size_t len) {
	size_t got = 0;
	while (got < len) {
		if (ws->rpos < ws->rlen) {
			size_t avail = ws->rlen - ws->rpos;
			size_t take = avail < (len - got) ? avail : (len - got);
			memcpy(dst + got, ws->rbuf + ws->rpos, take);
			ws->rpos += take;
			got += take;
			continue;
		}
		int b = read_byte(ws, false);
		if (b < 0) {
			return false;
		}
		dst[got++] = (unsigned char)b;
	}
	return true;
}

static bool write_frame(embyws_t *ws, int opcode, const unsigned char *payload, size_t len) {
	if (ws->closed || ws->fd < 0) {
		return false;
	}
	unsigned char hdr[14];
	size_t hlen = 0;
	hdr[hlen++] = (unsigned char)(0x80 | (opcode & 0x0f));
	if (len < 126) {
		hdr[hlen++] = (unsigned char)(0x80 | len);
	} else if (len <= 0xffff) {
		hdr[hlen++] = (unsigned char)(0x80 | 126);
		hdr[hlen++] = (unsigned char)((len >> 8) & 0xff);
		hdr[hlen++] = (unsigned char)(len & 0xff);
	} else {
		hdr[hlen++] = (unsigned char)(0x80 | 127);
		uint64_t l64 = (uint64_t)len;
		for (int shift = 56; shift >= 0; shift -= 8) {
			hdr[hlen++] = (unsigned char)((l64 >> shift) & 0xff);
		}
	}

	unsigned char mask[4];
	fill_random(mask, sizeof(mask));
	memcpy(hdr + hlen, mask, 4);
	hlen += 4;

	if (!write_all(ws, hdr, hlen)) {
		return false;
	}
	if (len == 0) {
		return true;
	}

	unsigned char chunk[4096];
	size_t offset = 0;
	while (offset < len) {
		size_t take = len - offset;
		if (take > sizeof(chunk)) {
			take = sizeof(chunk);
		}
		for (size_t i = 0; i < take; i++) {
			chunk[i] = (unsigned char)(payload[offset + i] ^ mask[(offset + i) & 3]);
		}
		if (!write_all(ws, chunk, take)) {
			return false;
		}
		offset += take;
	}
	return true;
}

bool embyws_send_text(embyws_t *ws, const char *text, size_t len) {
	if (!ws || !text || ws->closed) {
		return false;
	}
	return write_frame(ws, OP_TEXT, (const unsigned char *)text, len);
}

bool embyws_send_ping(embyws_t *ws) {
	if (!ws || ws->closed) {
		return false;
	}
	return write_frame(ws, OP_PING, NULL, 0);
}

static bool read_handshake_headers(embyws_t *ws, char *out, size_t out_size) {
	size_t pos = 0;
	int state = 0;
	while (pos + 1 < out_size && pos < WS_MAX_HEADER_BYTES) {
		int b = read_byte(ws, false);
		if (b < 0) {
			return false;
		}
		out[pos++] = (char)b;
		if (state == 0 && b == '\r') {
			state = 1;
		} else if (state == 1 && b == '\n') {
			state = 2;
		} else if (state == 2 && b == '\r') {
			state = 3;
		} else if (state == 3 && b == '\n') {
			out[pos] = '\0';
			return true;
		} else {
			state = (b == '\r') ? 1 : 0;
		}
	}
	return false;
}

static void read_loop(embyws_t *ws) {
	unsigned char *frag = NULL;
	size_t frag_len = 0;
	size_t frag_cap = 0;

	while (!ws->closed) {
		int b0 = read_byte(ws, true);
		if (b0 < 0) {
			break;
		}
		int b1 = read_byte(ws, false);
		if (b1 < 0) {
			break;
		}

		bool fin = (b0 & 0x80) != 0;
		int opcode = b0 & 0x0f;
		bool masked = (b1 & 0x80) != 0;
		uint64_t plen = (uint64_t)(b1 & 0x7f);

		if (plen == 126) {
			unsigned char ext[2];
			if (!read_fully(ws, ext, 2)) {
				break;
			}
			plen = ((uint64_t)ext[0] << 8) | ext[1];
		} else if (plen == 127) {
			unsigned char ext[8];
			if (!read_fully(ws, ext, 8)) {
				break;
			}
			plen = 0;
			for (int i = 0; i < 8; i++) {
				plen = (plen << 8) | ext[i];
			}
		}

		if (plen > WS_MAX_FRAME_BYTES) {
			break;
		}

		unsigned char mask[4] = {0};
		if (masked && !read_fully(ws, mask, 4)) {
			break;
		}

		unsigned char *payload = malloc((size_t)plen + 1);
		if (!payload) {
			break;
		}
		if (plen > 0) {
			if (!read_fully(ws, payload, (size_t)plen)) {
				free(payload);
				break;
			}
			if (masked) {
				for (size_t i = 0; i < (size_t)plen; i++) {
					payload[i] ^= mask[i & 3];
				}
			}
		}
		payload[plen] = '\0';

		switch (opcode) {
		case OP_TEXT:
			if (fin) {
				free(frag);
				frag = NULL;
				frag_len = 0;
				frag_cap = 0;
				if (ws->cbs.on_message) {
					ws->cbs.on_message(ws, (const char *)payload, (size_t)plen, ws->user);
				}
			} else {
				free(frag);
				frag = malloc((size_t)plen + 1);
				if (frag) {
					memcpy(frag, payload, (size_t)plen);
					frag_len = (size_t)plen;
					frag_cap = (size_t)plen + 1;
				} else {
					frag_len = 0;
					frag_cap = 0;
				}
			}
			break;

		case OP_CONTINUATION:
			if (frag) {
				if (frag_len + (size_t)plen <= WS_MAX_FRAME_BYTES) {
					if (frag_len + (size_t)plen + 1 > frag_cap) {
						size_t ncap = frag_len + (size_t)plen + 1;
						unsigned char *grown = realloc(frag, ncap);
						if (!grown) {
							free(frag);
							frag = NULL;
							frag_len = 0;
							frag_cap = 0;
						} else {
							frag = grown;
							frag_cap = ncap;
						}
					}
					if (frag) {
						memcpy(frag + frag_len, payload, (size_t)plen);
						frag_len += (size_t)plen;
						frag[frag_len] = '\0';
						if (fin) {
							if (ws->cbs.on_message) {
								ws->cbs.on_message(ws, (const char *)frag, frag_len, ws->user);
							}
							free(frag);
							frag = NULL;
							frag_len = 0;
							frag_cap = 0;
						}
					}
				} else {
					free(frag);
					frag = NULL;
					frag_len = 0;
					frag_cap = 0;
				}
			}
			break;

		case OP_PING:
			write_frame(ws, OP_PONG, payload, (size_t)plen);
			break;

		case OP_PONG:
			break;

		case OP_CLOSE:
			free(payload);
			free(frag);
			return;

		default:
			break;
		}
		free(payload);
	}

	free(frag);
}

void embyws_run(embyws_t *ws) {
	if (!ws) {
		return;
	}
	const char *reason = "closed";
	char tls_err[192] = "";

	int fd = connect_tcp(ws->host, ws->port, WS_CONNECT_TIMEOUT_MS, &ws->closed);
	if (fd < 0) {
		reason = ws->closed ? "closed" : "connect failed";
		goto done;
	}

	pthread_mutex_lock(&ws->lock);
	ws->fd = fd;
	pthread_mutex_unlock(&ws->lock);
	ws->last_rx_ms = mono_ms();

	if (ws->tls_mode) {
		ws->tls = tls_client(fd, ws->host, tls_err, sizeof(tls_err));
		if (!ws->tls) {
			reason = tls_err[0] ? tls_err : "TLS handshake failed";
			goto cleanup;
		}
	}

	unsigned char key_raw[16];
	fill_random(key_raw, sizeof(key_raw));
	char ws_key[32];
	embyws_base64_encode(key_raw, sizeof(key_raw), ws_key, sizeof(ws_key));

	char host_hdr[288];
	if ((ws->port == 80 && !ws->tls_mode) || (ws->port == 443 && ws->tls_mode)) {
		snprintf(host_hdr, sizeof(host_hdr), "%s", ws->host);
	} else {
		snprintf(host_hdr, sizeof(host_hdr), "%s:%d", ws->host, ws->port);
	}

	char req[2560];
	int rlen = snprintf(req, sizeof(req),
						"GET %s HTTP/1.1\r\n"
						"Host: %s\r\n"
						"Upgrade: websocket\r\n"
						"Connection: Upgrade\r\n"
						"Sec-WebSocket-Key: %s\r\n"
						"Sec-WebSocket-Version: 13\r\n"
						"%s"
						"\r\n",
						ws->path, host_hdr, ws_key, ws->extra_headers);
	if (rlen <= 0 || (size_t)rlen >= sizeof(req) || !write_all(ws, req, (size_t)rlen)) {
		reason = "handshake write failed";
		goto cleanup;
	}

	char resp[2048];
	if (!read_handshake_headers(ws, resp, sizeof(resp))) {
		reason = "handshake closed";
		goto cleanup;
	}
	char *crlf = strstr(resp, "\r\n");
	if (crlf) {
		*crlf = '\0';
	}
	if (!strstr(resp, " 101")) {
		reason = "WebSocket upgrade rejected";
		goto cleanup;
	}

	if (ws->cbs.on_open) {
		ws->cbs.on_open(ws, ws->user);
	}
	read_loop(ws);

cleanup:
	if (!ws->closed && ws->fd >= 0) {
		write_frame(ws, OP_CLOSE, NULL, 0);
	}
	ws->closed = true;
	if (ws->tls) {
		tls_free(ws->tls);
		ws->tls = NULL;
	}
	pthread_mutex_lock(&ws->lock);
	if (ws->fd >= 0) {
		close(ws->fd);
		ws->fd = -1;
	}
	pthread_mutex_unlock(&ws->lock);

done:
	if (ws->cbs.on_closed) {
		ws->cbs.on_closed(reason, ws->user);
	}
}
