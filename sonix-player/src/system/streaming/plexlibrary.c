#include "plexlibrary.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "src/system/core/lang.h"
#include "src/system/decode/decode.h"
#include "src/system/net/http.h"
#include "src/system/streaming/plex.h"

#define PLEX_FAVOURITE_RATING 10.0

// The numeric metadata types of the Plex API.
static int type_number(plex_item_kind_t kind) {
	switch (kind) {
	case PLEX_ITEM_ARTIST:
		return 8;
	case PLEX_ITEM_ALBUM:
		return 9;
	default:
		return 10;
	}
}

static plex_item_kind_t kind_from_type(const char *type) {
	static const struct {
		const char *type;
		plex_item_kind_t kind;
	} KINDS[] = {
		{"artist", PLEX_ITEM_ARTIST},
		{"album", PLEX_ITEM_ALBUM},
		{"track", PLEX_ITEM_TRACK},
		{"playlist", PLEX_ITEM_PLAYLIST},
	};
	for (size_t i = 0; i < sizeof(KINDS) / sizeof(KINDS[0]); i++) {
		if (strcmp(type, KINDS[i].type) == 0) {
			return KINDS[i].kind;
		}
	}
	return PLEX_ITEM_OTHER;
}

static void copy_extension(const char *path, char *out, size_t size) {
	out[0] = '\0';
	const char *slash = strrchr(path, '/');
	const char *dot = strrchr(slash ? slash : path, '.');
	if (!dot || strlen(dot + 1) >= size) {
		return;
	}
	size_t i = 0;
	for (; dot[1 + i]; i++) {
		if (!isalnum((unsigned char)dot[1 + i])) {
			out[0] = '\0';
			return;
		}
		out[i] = (char)tolower((unsigned char)dot[1 + i]);
	}
	out[i] = '\0';
}

static bool can_decode(const char *extension) {
	char name[16];
	snprintf(name, sizeof(name), "x.%s", extension);
	return extension[0] && decode_detect_format(name) != DECODE_FORMAT_UNKNOWN;
}

static void parse_track(const json_doc_t *doc, int obj, plex_item_t *item) {
	if (!json_obj_str(doc, obj, "originalTitle", item->artist, sizeof(item->artist)) || !item->artist[0]) {
		json_obj_str(doc, obj, "grandparentTitle", item->artist, sizeof(item->artist));
	}
	json_obj_str(doc, obj, "parentTitle", item->album, sizeof(item->album));
	char album_id[24];
	if (json_obj_str(doc, obj, "parentRatingKey", album_id, sizeof(album_id))) {
		sscanf(album_id, "%ld", &item->album_id);
	}
	item->duration = (int)(json_obj_long(doc, obj, "duration", 0) / 1000);
	item->number = (int)json_obj_long(doc, obj, "index", 0);
	item->favourite = json_double(doc, json_get(doc, obj, "userRating"), 0) >= PLEX_FAVOURITE_RATING;

	int part = json_path(doc, obj, "Media.0.Part.0");
	char file[512];
	json_obj_str(doc, part, "key", item->part_key, sizeof(item->part_key));
	copy_extension(item->part_key, item->extension, sizeof(item->extension));
	if (!item->extension[0] && json_obj_str(doc, part, "file", file, sizeof(file))) {
		copy_extension(file, item->extension, sizeof(item->extension));
	}
	item->playable = item->id > 0 && item->part_key[0] == '/' && can_decode(item->extension);
}

void plex_parse_item(const json_doc_t *doc, int obj, plex_item_t *item) {
	memset(item, 0, sizeof(*item));

	char text[24];
	if (json_obj_str(doc, obj, "type", text, sizeof(text))) {
		item->kind = kind_from_type(text);
	}
	if (json_obj_str(doc, obj, "ratingKey", text, sizeof(text))) {
		sscanf(text, "%ld", &item->id);
	}
	json_obj_str(doc, obj, "title", item->title, sizeof(item->title));
	item->year = (int)json_obj_long(doc, obj, "year", 0);
	item->count = (int)json_obj_long(doc, obj, "leafCount", 0);

	static const char *const ARTWORK[] = {"thumb", "composite", "parentThumb", "grandparentThumb"};
	for (size_t i = 0; i < sizeof(ARTWORK) / sizeof(ARTWORK[0]) && !item->thumb[0]; i++) {
		json_obj_str(doc, obj, ARTWORK[i], item->thumb, sizeof(item->thumb));
	}

	if (item->kind == PLEX_ITEM_TRACK) {
		parse_track(doc, obj, item);
	} else if (item->kind == PLEX_ITEM_ALBUM) {
		json_obj_str(doc, obj, "parentTitle", item->artist, sizeof(item->artist));
	}
}

static int fetch_items(const char *path, int offset, plex_item_t *out, int max) {
	plex_reply_t reply;
	if (!plex_get(path, offset, max, &reply)) {
		return -1;
	}
	int list = json_get(&reply.doc, reply.container, "Metadata");
	int length = json_len(&reply.doc, list);

	// A reply longer than the requested page is the whole, unpaged list.
	int skip = length > max ? offset : 0;
	int count = 0;
	for (int i = skip; i < length && count < max; i++) {
		plex_parse_item(&reply.doc, json_at(&reply.doc, list, i), &out[count++]);
	}
	plex_reply_free(&reply);
	return count;
}

int plex_libraries(plex_item_t *out, int max) {
	plex_reply_t reply;
	if (!plex_get("/library/sections/all", 0, 0, &reply)) {
		return -1;
	}
	int list = json_get(&reply.doc, reply.container, "Directory");
	int count = 0;
	for (int i = 0; i < json_len(&reply.doc, list) && count < max; i++) {
		int obj = json_at(&reply.doc, list, i);
		char text[24];
		if (!json_obj_str(&reply.doc, obj, "type", text, sizeof(text)) || strcmp(text, "artist") != 0) {
			continue;
		}
		plex_item_t *item = &out[count];
		memset(item, 0, sizeof(*item));
		item->kind = PLEX_ITEM_LIBRARY;
		if (json_obj_str(&reply.doc, obj, "key", text, sizeof(text))) {
			sscanf(text, "%ld", &item->id);
		}
		json_obj_str(&reply.doc, obj, "title", item->title, sizeof(item->title));
		count++;
	}
	plex_reply_free(&reply);
	return count;
}

// The chosen library, picking the first music library when none is. 0 on error.
static long current_library(void) {
	long id = plex_library_id();
	if (id > 0) {
		return id;
	}
	plex_item_t first;
	int count = plex_libraries(&first, 1);
	if (count == 0) {
		plex_set_error(tr("plex_no_music_library"));
	}
	if (count <= 0) {
		return 0;
	}
	plex_select_library(first.id, first.title);
	return first.id;
}

int plex_letters(plex_item_kind_t kind, plex_item_t *out, int max) {
	long library = current_library();
	if (library == 0) {
		return -1;
	}
	char path[128];
	snprintf(path, sizeof(path), "/library/sections/%ld/firstCharacters?type=%d", library, type_number(kind));
	plex_reply_t reply;
	if (!plex_get(path, 0, 0, &reply)) {
		return -1;
	}
	int list = json_get(&reply.doc, reply.container, "Directory");
	int offset = 0;
	int count = 0;
	for (int i = 0; i < json_len(&reply.doc, list) && count < max; i++) {
		int obj = json_at(&reply.doc, list, i);
		plex_item_t *item = &out[count];
		memset(item, 0, sizeof(*item));
		item->kind = PLEX_ITEM_LETTER;
		json_obj_str(&reply.doc, obj, "title", item->title, sizeof(item->title));
		item->count = (int)json_obj_long(&reply.doc, obj, "size", 0);
		item->offset = offset;
		offset += item->count;
		count += item->count > 0;
	}
	plex_reply_free(&reply);
	return count;
}

// Lists the chosen library's items of `kind`, with `query` appended to the request.
static int list_library(plex_item_kind_t kind, const char *query, int offset, plex_item_t *out, int max) {
	long library = current_library();
	if (library == 0) {
		return -1;
	}
	char path[768];
	snprintf(path, sizeof(path), "/library/sections/%ld/all?type=%d&%s", library, type_number(kind), query);
	return fetch_items(path, offset, out, max);
}

int plex_library_items(plex_item_kind_t kind, int offset, plex_item_t *out, int max) { return list_library(kind, "sort=titleSort", offset, out, max); }

int plex_recent_albums(int offset, plex_item_t *out, int max) { return list_library(PLEX_ITEM_ALBUM, "sort=addedAt:desc", offset, out, max); }

int plex_search(plex_item_kind_t kind, const char *query, int offset, plex_item_t *out, int max) {
	char encoded[600];
	char filter[640];
	http_url_encode(query, encoded, sizeof(encoded));
	snprintf(filter, sizeof(filter), "sort=titleSort&title=%s", encoded);
	return list_library(kind, filter, offset, out, max);
}

int plex_children(long id, int offset, plex_item_t *out, int max) {
	char path[96];
	snprintf(path, sizeof(path), "/library/metadata/%ld/children", id);
	return fetch_items(path, offset, out, max);
}

int plex_playlists(int offset, plex_item_t *out, int max) { return fetch_items("/playlists?playlistType=audio&type=15", offset, out, max); }

int plex_playlist_items(long id, int offset, plex_item_t *out, int max) {
	char path[96];
	snprintf(path, sizeof(path), "/playlists/%ld/items", id);
	return fetch_items(path, offset, out, max);
}
