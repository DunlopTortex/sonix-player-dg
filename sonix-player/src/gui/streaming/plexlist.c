#include "plexlist.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/cover.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/plexplay.h"
#include "src/gui/streaming/plexwork.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/system/core/lang.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/plexlibrary.h"

#define PAGE_ITEMS 50
#define LIST_MAX 400
#define HISTORY_MAX 8
#define ROW_HEIGHT 88
#define THUMB_PX 60
#define THUMB_REQUEST_PX 120
#define ART_POLL_MS 120
#define MIDDLE_DOT " \xC2\xB7 "

typedef struct {
	plex_view_kind_t kind;
	plex_item_kind_t items; // what the view lists, where the kind alone does not say
	long id;
	int base; // position of the view's first item in the server's list
	int span; // how many items belong to the view, 0 for all
	bool from_player;
	char title[200];
} view_t;

typedef struct {
	lv_obj_t *thumb;
	cover_image_t image;
	bool has_image;
	bool failed;
} row_art_t;

lv_obj_t *plex_list_screen;

static lv_obj_t *list_container;
static lv_obj_t *list_title;
static lv_obj_t *list_empty;

static view_t view;
static plex_item_t *items;
static int item_count;
static bool has_more;
static bool loading_more;

static view_t history[HISTORY_MAX];
static int history_count;

// ---------------------------------------------------------------------------
// cover art
// ---------------------------------------------------------------------------

static row_art_t art[LIST_MAX];
static int slot_rows[QOBUZART_SLOTS];
static lv_timer_t *art_timer;
static const char art_owner;

static void art_release_slots(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		qobuzart_release(&art_owner, slot);
		slot_rows[slot] = -1;
	}
	lv_timer_pause(art_timer);
}

static void show_placeholder(lv_obj_t *thumb) {
	lv_image_set_src(thumb, &icon_music2);
	lv_obj_add_style(thumb, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(thumb, LV_OPA_COVER, 0);
	lv_obj_set_style_clip_corner(thumb, false, 0);
	lv_obj_set_style_radius(thumb, 0, 0);
}

static void show_picture(row_art_t *row) {
	lv_obj_remove_style(row->thumb, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(row->thumb, LV_OPA_TRANSP, 0);
	lv_obj_set_style_radius(row->thumb, 6, 0);
	lv_obj_set_style_clip_corner(row->thumb, true, 0);
	lv_image_set_src(row->thumb, &row->image.dsc);
}

static void art_drop_pictures(void) {
	art_release_slots();
	for (int i = 0; i < item_count; i++) {
		if (art[i].has_image) {
			show_placeholder(art[i].thumb);
			cover_free(&art[i].image);
			art[i].has_image = false;
		}
	}
}

static int find_slot(int row) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		if (slot_rows[slot] == row) {
			return slot;
		}
	}
	return -1;
}

static void art_request_visible(void) {
	int32_t top = lv_obj_get_scroll_y(list_container);
	int32_t height = lv_obj_get_height(list_container);
	for (int i = 0; i < item_count; i++) {
		if (!art[i].thumb || art[i].has_image || art[i].failed || find_slot(i) >= 0) {
			continue;
		}
		int32_t y = lv_obj_get_y(lv_obj_get_child(list_container, i));
		if (y + ROW_HEIGHT < top - height / 2 || y > top + height + height / 2) {
			continue;
		}
		int slot = find_slot(-1);
		if (slot < 0) {
			return;
		}
		char url[QOBUZART_URL_MAX];
		if (!plex_cover_url(items[i].thumb, THUMB_REQUEST_PX, url, sizeof(url))) {
			art[i].failed = true;
			continue;
		}
		slot_rows[slot] = i;
		qobuzart_request(&art_owner, slot, url, THUMB_PX);
		lv_timer_resume(art_timer);
	}
}

static void art_poll_cb(lv_timer_t *timer) {
	bool pending = false;
	bool freed = false;
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		int row = slot_rows[slot];
		if (row < 0) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (qobuzart_take(&art_owner, slot, &image, &finished)) {
			art[row].image = image;
			art[row].has_image = true;
			show_picture(&art[row]);
		} else if (finished) {
			art[row].failed = true;
		} else {
			pending = true;
			continue;
		}
		slot_rows[slot] = -1;
		freed = true;
	}
	if (!pending) {
		lv_timer_pause(timer);
	}
	if (freed) {
		art_request_visible();
	}
}

// ---------------------------------------------------------------------------
// rows
// ---------------------------------------------------------------------------

static void row_clicked_cb(lv_event_t *e);

static void describe(const plex_item_t *item, char *out, size_t size) {
	out[0] = '\0';
	switch (item->kind) {
	case PLEX_ITEM_TRACK:
		if (item->playable) {
			snprintf(out, size, "%s" MIDDLE_DOT "%d:%02d", item->artist, item->duration / 60, item->duration % 60);
		} else {
			snprintf(out, size, "%s" MIDDLE_DOT "%s", item->artist, tr("plex_format_unsupported"));
		}
		break;
	case PLEX_ITEM_ALBUM:
		if (item->year > 0) {
			snprintf(out, size, "%s" MIDDLE_DOT "%d", item->artist, item->year);
		} else {
			snprintf(out, size, "%s", item->artist);
		}
		break;
	case PLEX_ITEM_PLAYLIST:
	case PLEX_ITEM_LETTER:
		snprintf(out, size, "%d", item->count);
		break;
	default:
		break;
	}
}

static lv_obj_t *add_line(lv_obj_t *parent, const char *text, const lv_font_t *font, lv_style_t *style) {
	lv_obj_t *label = lv_label_create(parent);
	lv_label_set_text(label, text);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_set_height(label, lv_font_get_line_height(font));
	lv_obj_add_style(label, style, 0);
	lv_obj_set_style_text_font(label, font, 0);
	return label;
}

static void add_row(int index) {
	const plex_item_t *item = &items[index];
	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_size(row, lv_pct(100), ROW_HEIGHT);
	lv_obj_add_style(row, &theme_style_card, 0);
	lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
	lv_obj_set_style_radius(row, 12, 0);
	lv_obj_set_style_border_width(row, 0, 0);
	lv_obj_set_style_shadow_width(row, 0, 0);
	lv_obj_set_style_pad_hor(row, 16, 0);
	lv_obj_set_style_pad_ver(row, 0, 0);
	lv_obj_set_style_pad_column(row, 12, 0);
	lv_obj_set_scrollable(row, false);
	lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
	lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	lv_obj_set_event_bubble(row, true);
	lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)index);

	art[index] = (row_art_t){0};
	if (item->thumb[0]) {
		lv_obj_t *thumb = lv_image_create(row);
		lv_obj_set_size(thumb, THUMB_PX, THUMB_PX);
		lv_image_set_inner_align(thumb, LV_IMAGE_ALIGN_CENTER);
		lv_obj_set_event_bubble(thumb, true);
		show_placeholder(thumb);
		art[index].thumb = thumb;
	}

	lv_obj_t *texts = lv_obj_create(row);
	lv_obj_set_flex_grow(texts, 1);
	lv_obj_set_height(texts, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(texts, 0, 0);
	lv_obj_set_style_border_width(texts, 0, 0);
	lv_obj_set_style_pad_all(texts, 0, 0);
	lv_obj_set_style_pad_row(texts, 6, 0);
	lv_obj_set_scrollable(texts, false);
	lv_obj_set_event_bubble(texts, true);
	lv_obj_set_flex_flow(texts, LV_FLEX_FLOW_COLUMN);

	bool dimmed = item->kind == PLEX_ITEM_TRACK && !item->playable;
	add_line(texts, item->title, &font_ui_22, dimmed ? &theme_style_text_dim : &theme_style_text);
	char detail[360];
	describe(item, detail, sizeof(detail));
	if (detail[0]) {
		add_line(texts, detail, &font_ui_18, &theme_style_text_dim);
	}
}

static void clear_rows(void) {
	art_drop_pictures();
	item_count = 0;
	lv_obj_clean(list_container);
	free(items);
	items = NULL;
}

// ---------------------------------------------------------------------------
// loading
// ---------------------------------------------------------------------------

typedef enum {
	MOVE_FORWARD = 0,
	MOVE_BACK,
	MOVE_APPEND,
} move_t;

typedef struct {
	unsigned serial;
	move_t move;
	view_t view;
	int offset;
	plex_item_t *items;
	int count;
	bool more;
	char error[256];
} load_t;

static unsigned load_serial;

static int fetch_page(const view_t *v, int offset, plex_item_t *out, int max) {
	switch (v->kind) {
	case PLEX_VIEW_LETTER:
	case PLEX_VIEW_ARTISTS:
	case PLEX_VIEW_ALBUMS:
		return plex_library_items(v->items, v->base + offset, out, max);
	case PLEX_VIEW_RECENT:
		return plex_recent_albums(offset, out, max);
	case PLEX_VIEW_PLAYLISTS:
		return plex_playlists(offset, out, max);
	case PLEX_VIEW_CHILDREN:
		return plex_children(v->id, offset, out, max);
	case PLEX_VIEW_PLAYLIST:
		return plex_playlist_items(v->id, offset, out, max);
	case PLEX_VIEW_SEARCH:
		return plex_search(v->items, v->title, offset, out, max);
	}
	return 0;
}

// Fills the job with one row per initial when the library is too long for one list.
static bool load_letters(load_t *job) {
	int count = plex_letters(job->view.items, job->items, PLEX_LETTERS_MAX);
	if (count <= 0) {
		return false;
	}
	const plex_item_t *last = &job->items[count - 1];
	job->count = count;
	return last->offset + last->count > LIST_MAX;
}

static void load_work(void *context) {
	load_t *job = context;
	job->items = malloc((PAGE_ITEMS > PLEX_LETTERS_MAX ? PAGE_ITEMS : PLEX_LETTERS_MAX) * sizeof(*job->items));
	if (!job->items) {
		snprintf(job->error, sizeof(job->error), "%s", tr("out_of_memory"));
		return;
	}
	bool whole_library = job->view.kind == PLEX_VIEW_ARTISTS || job->view.kind == PLEX_VIEW_ALBUMS;
	if (whole_library && job->offset == 0 && load_letters(job)) {
		return;
	}

	int wanted = PAGE_ITEMS;
	if (job->view.span > 0 && job->view.span - job->offset < wanted) {
		wanted = job->view.span - job->offset;
	}
	job->count = fetch_page(&job->view, job->offset, job->items, wanted);
	if (job->count < 0) {
		const char *why = plex_last_error();
		snprintf(job->error, sizeof(job->error), "%s", why[0] ? why : tr("plex_server_unreachable"));
		return;
	}
	int loaded = job->offset + job->count;
	job->more = job->count == PAGE_ITEMS && loaded < LIST_MAX && (job->view.span == 0 || loaded < job->view.span);
}

static void remember_view(move_t move) {
	if (move == MOVE_BACK) {
		history_count--;
	} else if (lv_screen_active() != plex_list_screen) {
		history_count = 0;
	} else {
		if (history_count == HISTORY_MAX) {
			memmove(history, history + 1, sizeof(history) - sizeof(history[0]));
			history_count--;
		}
		history[history_count++] = view;
	}
}

static void show_loaded(load_t *job) {
	has_more = false;
	if (job->move == MOVE_APPEND) {
		plex_item_t *grown = realloc(items, (size_t)(item_count + job->count) * sizeof(*items));
		if (!grown && job->count > 0) {
			return;
		}
		items = grown;
		memcpy(items + item_count, job->items, (size_t)job->count * sizeof(*items));
	} else {
		remember_view(job->move);
		clear_rows();
		view = job->view;
		items = job->items;
		job->items = NULL;
		lv_label_set_text(list_title, view.title);
		lv_obj_scroll_to_y(list_container, 0, LV_ANIM_OFF);
	}

	for (int i = 0; i < job->count; i++) {
		add_row(item_count);
		item_count++;
	}
	has_more = job->more;
	lv_obj_set_hidden(list_empty, item_count > 0);
	lv_obj_update_layout(list_container);
	if (job->move != MOVE_APPEND && lv_screen_active() != plex_list_screen) {
		switch_screen(plex_list_screen);
		if (view.from_player) {
			switcher_set_player_return(plex_list_screen);
		}
	}
	art_request_visible();
}

static void load_done(void *context) {
	load_t *job = context;
	if (job->serial == load_serial) {
		if (job->move == MOVE_APPEND) {
			loading_more = false;
		} else {
			toast_busy_end();
		}
		if (job->error[0]) {
			has_more = has_more && job->move != MOVE_APPEND;
			gui_notify_popup(job->error);
		} else {
			show_loaded(job);
		}
	}
	free(job->items);
	free(job);
}

static void load(const view_t *target, move_t move) {
	load_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return;
	}
	job->serial = ++load_serial;
	job->move = move;
	job->view = *target;
	job->offset = move == MOVE_APPEND ? item_count : 0;
	loading_more = move == MOVE_APPEND;
	if (!plexwork_run(load_work, load_done, job)) {
		loading_more = false;
		free(job);
		return;
	}
	if (move != MOVE_APPEND) {
		toast_busy(target->kind == PLEX_VIEW_SEARCH ? "searching" : "loading");
	}
}

static view_t make_view(plex_view_kind_t kind, plex_item_kind_t listed, long id, const char *title) {
	view_t v = {.kind = kind, .items = listed, .id = id};
	snprintf(v.title, sizeof(v.title), "%s", title ? title : "");
	return v;
}

// ---------------------------------------------------------------------------
// navigation
// ---------------------------------------------------------------------------

static void row_clicked_cb(lv_event_t *e) {
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (switcher_back_drag_active() || player_sheet_drag_active() || index >= item_count) {
		return;
	}
	const plex_item_t *item = &items[index];
	view_t next;
	switch (item->kind) {
	case PLEX_ITEM_TRACK:
		plexplay_start(items, item_count, index);
		return;
	case PLEX_ITEM_ARTIST:
		next = make_view(PLEX_VIEW_CHILDREN, PLEX_ITEM_ALBUM, item->id, item->title);
		break;
	case PLEX_ITEM_ALBUM:
		next = make_view(PLEX_VIEW_CHILDREN, PLEX_ITEM_TRACK, item->id, item->title);
		break;
	case PLEX_ITEM_PLAYLIST:
		next = make_view(PLEX_VIEW_PLAYLIST, PLEX_ITEM_TRACK, item->id, item->title);
		break;
	case PLEX_ITEM_LETTER:
		next = make_view(PLEX_VIEW_LETTER, view.items, 0, item->title);
		next.base = item->offset;
		next.span = item->count;
		break;
	default:
		return;
	}
	load(&next, MOVE_FORWARD);
}

static bool back_has_step(void) { return history_count > 0; }

static bool back_guard(void) {
	if (history_count == 0) {
		return false;
	}
	bool to_player = view.from_player;
	load(&history[history_count - 1], MOVE_BACK);
	if (to_player) {
		player_sheet_open(false);
	}
	return true;
}

static void scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
	bool dragging_page = switcher_back_drag_active() || player_sheet_drag_active();
	bool near_end = lv_obj_get_scroll_bottom(list_container) < lv_obj_get_height(list_container);
	if (has_more && !loading_more && !dragging_page && near_end && lv_screen_active() == plex_list_screen) {
		load(&view, MOVE_APPEND);
	}
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	lv_obj_update_layout(list_container);
	art_request_visible();
}

static void unloaded_cb(lv_event_t *e) {
	(void)e;
	art_drop_pictures();
}

void plexlist_open(plex_view_kind_t kind, const char *title) {
	view_t next = make_view(kind, kind == PLEX_VIEW_ARTISTS ? PLEX_ITEM_ARTIST : PLEX_ITEM_ALBUM, 0, title);
	load(&next, MOVE_FORWARD);
}

void plexlist_search(plex_item_kind_t kind, const char *query) {
	view_t next = make_view(PLEX_VIEW_SEARCH, kind, 0, query);
	load(&next, MOVE_FORWARD);
}

bool plexlist_open_album(long id, const char *title) {
	if (id == 0 || !plex_logged_in()) {
		return false;
	}
	view_t next = make_view(PLEX_VIEW_CHILDREN, PLEX_ITEM_TRACK, id, title);
	next.from_player = true;
	load(&next, MOVE_FORWARD);
	return true;
}

void plexlist_init(gui_config_t *cfg) {
	plex_list_screen = lv_obj_create(NULL);
	list_container = settingsrow_page(plex_list_screen, cfg, "plex");
	list_title = settingsrow_page_title(plex_list_screen);

	list_empty = lv_label_create(plex_list_screen);
	lv_label_set_text(list_empty, tr("no_results"));
	lv_obj_add_style(list_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(list_empty, &font_ui_24, 0);
	lv_obj_align(list_empty, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg) + 100);
	lv_obj_set_hidden(list_empty, true);

	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		slot_rows[slot] = -1;
	}
	art_timer = lv_timer_create(art_poll_cb, ART_POLL_MS, NULL);
	lv_timer_pause(art_timer);

	lv_obj_add_event_cb(plex_list_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(plex_list_screen, unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	lv_obj_add_event_cb(list_container, scrolled_cb, LV_EVENT_SCROLL, NULL);
	switcher_attach_back_gesture(plex_list_screen);
	switcher_set_back_guard(plex_list_screen, back_guard);
	switcher_set_back_guard_peek(plex_list_screen, back_has_step);
	player_sheet_attach_drag(plex_list_screen, true);
	player_sheet_attach_drag(list_container, true);
}
