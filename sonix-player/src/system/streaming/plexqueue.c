#include "plexqueue.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/system/core/lang.h"
#include "src/system/net/http.h"
#include "src/system/streaming/plex.h"

#define WINDOW 100 // tracks on each side of the centre
#define ITEMS_MAX (2 * WINDOW + 1)

static bool parse_queue(const plex_reply_t *reply, plexqueue_t *out) {
	const json_doc_t *doc = &reply->doc;
	int list = json_get(doc, reply->container, "Metadata");
	int length = json_len(doc, list);
	int first = 0;
	long selected = json_obj_long(doc, reply->container, "playQueueSelectedItemID", 0);
	for (int i = 0; length > ITEMS_MAX && i < length; i++) {
		if (json_obj_long(doc, json_at(doc, list, i), "playQueueItemID", -1) == selected) {
			first = i > WINDOW ? i - WINDOW : 0;
		}
	}
	int count = length - first < ITEMS_MAX ? length - first : ITEMS_MAX;
	if (count <= 0) {
		plex_set_error(tr("plex_unreadable_reply"));
		return false;
	}

	out->items = calloc((size_t)count, sizeof(*out->items));
	out->item_ids = calloc((size_t)count, sizeof(*out->item_ids));
	if (!out->items || !out->item_ids) {
		plexqueue_free(out);
		plex_set_error(tr("out_of_memory"));
		return false;
	}
	out->id = json_obj_long(doc, reply->container, "playQueueID", 0);
	out->version = json_obj_long(doc, reply->container, "playQueueVersion", 0);
	out->count = count;
	out->partial = json_obj_long(doc, reply->container, "playQueueTotalCount", 0) > count;
	for (int i = 0; i < count; i++) {
		int item = json_at(doc, list, first + i);
		plex_parse_item(doc, item, &out->items[i]);
		out->item_ids[i] = json_obj_long(doc, item, "playQueueItemID", 0);
		if (out->item_ids[i] == selected) {
			out->selected = i;
		}
	}
	return true;
}

static bool request_queue(const char *method, const char *path, plexqueue_t *out) {
	plex_reply_t reply;
	memset(out, 0, sizeof(*out));
	if (!plex_request(method, path, &reply)) {
		return false;
	}
	bool ok = parse_queue(&reply, out);
	plex_reply_free(&reply);
	return ok;
}

bool plexqueue_read(long id, long centre, bool own, plexqueue_t *out) {
	char path[160];
	int used = snprintf(path, sizeof(path), "/playQueues/%ld?window=%d&own=%d", id, WINDOW, own);
	if (centre > 0) {
		snprintf(path + used, sizeof(path) - (size_t)used, "&center=%ld", centre);
	}
	return request_queue("GET", path, out);
}

bool plexqueue_create(const char *uri, const char *key, bool shuffle, plexqueue_t *out) {
	char encoded_uri[1024];
	char encoded_key[400];
	char path[1536];
	http_url_encode(uri, encoded_uri, sizeof(encoded_uri));
	http_url_encode(key, encoded_key, sizeof(encoded_key));
	snprintf(path, sizeof(path), "/playQueues?type=audio&continuous=0&repeat=0&own=1&shuffle=%d&uri=%s%s%s", shuffle, encoded_uri, key[0] ? "&key=" : "", encoded_key);
	if (!request_queue("POST", path, out)) {
		return false;
	}
	plexqueue_t whole;
	if (out->id > 0 && plexqueue_read(out->id, 0, true, &whole)) {
		plexqueue_free(out);
		*out = whole;
	}
	return true;
}

void plexqueue_free(plexqueue_t *queue) {
	free(queue->items);
	free(queue->item_ids);
	memset(queue, 0, sizeof(*queue));
}
