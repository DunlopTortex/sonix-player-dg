#ifndef EMBYWS_H
#define EMBYWS_H

#include <stdbool.h>
#include <stddef.h>

// Minimal RFC 6455 WebSocket client for Emby's /embywebsocket endpoint.
//
// Plain TCP for ws:// and runtime-loaded OpenSSL (tls.h) for wss://.
// Designed so all socket/TLS reads and writes happen on the thread running
// embyws_run(), avoiding concurrent SSL_read/SSL_write. Another thread may
// safely call embyws_close() to wake and terminate a running connection.

typedef struct embyws embyws_t;

typedef struct {
	void (*on_open)(embyws_t *ws, void *user);
	void (*on_message)(embyws_t *ws, const char *text, size_t len, void *user);
	void (*on_tick)(embyws_t *ws, void *user); // called periodically (~2 s) while idle
	void (*on_closed)(const char *reason, void *user);
} embyws_callbacks_t;

// Allocates a WebSocket handle targeting `base_url` ("http://..." or
// "https://..."), appending /embywebsocket?api_key=...&deviceId=...
// `extra_headers` (optional "\r\n"-terminated lines, e.g. X-Emby-Authorization)
// are included on the HTTP Upgrade handshake.
embyws_t *embyws_create(const char *base_url, const char *token, const char *device_id, const char *extra_headers,
						const embyws_callbacks_t *cbs, void *user);

// Connects, completes the HTTP/1.1 WebSocket Upgrade handshake, invokes
// on_open, and blocks reading frames until closed or an I/O error occurs.
// Always invokes on_closed before returning.
void embyws_run(embyws_t *ws);

// Sends a masked UTF-8 text frame or RFC 6455 Ping frame. Call from on_open /
// on_message / on_tick (the same thread running embyws_run()).
bool embyws_send_text(embyws_t *ws, const char *text, size_t len);
bool embyws_send_ping(embyws_t *ws);

// Requests immediate shutdown of the WebSocket from any thread. Safe to call
// multiple times.
void embyws_close(embyws_t *ws);

// Frees the handle after embyws_run() has returned.
void embyws_destroy(embyws_t *ws);

// Base64 helper (exposed for unit tests).
void embyws_base64_encode(const unsigned char *in, size_t len, char *out, size_t out_size);

#endif /* EMBYWS_H */
