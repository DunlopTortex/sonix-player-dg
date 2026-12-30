#include "embypage.h"

#include <malloc.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/nowplaying/trackmenu.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/audio/alsa-controls.h"
#include "src/system/audio/audio.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/decode/growfile.h"
#include "src/system/device/system.h"
#include "src/system/net/wifi.h"
#include "src/system/net/wifitransfer.h"
#include "src/system/playback/device_state.h"
#include "src/system/playback/playlist.h"
#include "src/system/streaming/emby.h"
#include "src/system/streaming/embycache.h"
#include "src/system/streaming/embyremote.h"
#include "src/system/streaming/streamturn.h"

// ---------------------------------------------------------------------------
// Emby front end.
//
// Same single-worker + prefetch-thread + gui_post() architecture as qobuzpage.c
// and tidalpage.c, paired with an Emby Remote Control ("Play On") pump timer.
// ---------------------------------------------------------------------------

#define EMBY_PAGE_LIMIT 50
#define EMBY_MAX_HELD (4 * EMBY_PAGE_LIMIT)
#define EMBY_QUEUE_MAX 256
#define ROW_THUMB 60
#define PREFETCH_AHEAD 2
#define PREFETCH_RETRY_MS 4000
#define ART_DROP_DELAY_MS 20000
#define LIST_HISTORY_DEPTH 8

lv_obj_t *emby_screen;
lv_obj_t *emby_list_screen;
#define list_screen emby_list_screen

static lv_obj_t *login_screen;
static lv_obj_t *search_screen;
static lv_obj_t *esettings_screen;

// ---------------------------------------------------------------------------
// worker jobs
// ---------------------------------------------------------------------------

typedef enum {
	JOB_NONE = 0,
	JOB_LOGIN,
	JOB_RECENT_ALBUMS,
	JOB_ARTISTS,
	JOB_ALBUMS,
	JOB_GENRES,
	JOB_PLAYLISTS,
	JOB_ARTIST_ALBUMS,
	JOB_GENRE_ALBUMS,
	JOB_ALBUM_TRACKS,
	JOB_PLAYLIST_TRACKS,
	JOB_SEARCH_TRACKS,
	JOB_SEARCH_ALBUMS,
	JOB_SEARCH_ARTISTS,
	JOB_SHUFFLE_ALL,
	JOB_PLAY,
	JOB_REMOTE_PLAY,
} job_kind_t;

typedef struct {
	job_kind_t kind;
	char text[256];		   // server address, search query, or screen title
	char text2[128];	   // username
	char text3[128];	   // password
	char id_text[EMBY_ID_MAX];
	char cover_url[EMBY_URL_MAX];
	int index;
	int offset;
	bool shuffle;
	double start_pos_secs;
	// For JOB_REMOTE_PLAY (owned by job until consumed by worker).
	emby_track_t *remote_tracks;
	int remote_count;
} job_t;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static job_t pending;
static bool have_pending;
static bool worker_started;

static emby_track_t result_tracks[EMBY_MAX_HELD];
static emby_album_t result_albums[EMBY_MAX_HELD];
static emby_artist_t result_artists[EMBY_MAX_HELD];
static emby_genre_t result_genres[EMBY_MAX_HELD];
static emby_playlist_t result_playlists[EMBY_MAX_HELD];
static int result_count;
static int result_from;
static job_kind_t result_kind;
static char result_error[256];
static char result_title[160];

static job_kind_t list_kind;
static bool page_more;
static bool page_loading;

static void submit(const job_t *job) {
	pthread_mutex_lock(&job_lock);
	if (have_pending && pending.remote_tracks) {
		free(pending.remote_tracks);
		pending.remote_tracks = NULL;
	}
	pending = *job;
	have_pending = true;
	pthread_cond_signal(&job_ready);
	pthread_mutex_unlock(&job_lock);
}

// ---------------------------------------------------------------------------
// busy veil
// ---------------------------------------------------------------------------

static lv_obj_t *busy_layer;

static void busy_hide(void) {
	if (busy_layer) {
		lv_obj_set_hidden(busy_layer, true);
	}
}

static void busy_show(void) {
	if (!busy_layer) {
		return;
	}
	lv_obj_set_hidden(busy_layer, false);
	lv_obj_move_foreground(busy_layer);
}

static void build_busy_layer(void) {
	busy_layer = lv_obj_create(lv_layer_sys());
	lv_obj_set_size(busy_layer, lv_pct(100), lv_pct(100));
	lv_obj_set_pos(busy_layer, 0, 0);
	lv_obj_set_style_bg_color(busy_layer, lv_color_black(), 0);
	lv_obj_set_style_bg_opa(busy_layer, LV_OPA_50, 0);
	lv_obj_set_style_border_width(busy_layer, 0, 0);
	lv_obj_set_style_radius(busy_layer, 0, 0);
	lv_obj_set_scrollable(busy_layer, false);
	lv_obj_set_hidden(busy_layer, true);
	lv_obj_set_flex_flow(busy_layer, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(busy_layer, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

	lv_obj_t *spin = spinner_create(busy_layer, &icon_loader_big);
	lv_obj_set_style_image_recolor(spin, lv_color_white(), 0);
	lv_obj_set_style_image_recolor_opa(spin, LV_OPA_COVER, 0);
}

// ---------------------------------------------------------------------------
// cover art thumbnails (reusing qobuzart with our own owner token)
// ---------------------------------------------------------------------------

static const int emby_art_owner = 0;

static lv_obj_t *list_container;
static lv_obj_t *list_title;
static lv_obj_t *list_empty;

static lv_obj_t *row_thumbs[EMBY_MAX_HELD + 1];
static char row_cover_url[EMBY_MAX_HELD + 1][QOBUZART_URL_MAX];
static cover_image_t row_images[EMBY_MAX_HELD + 1];
static bool row_has_image[EMBY_MAX_HELD + 1];
static bool row_art_failed[EMBY_MAX_HELD + 1];
static int slot_owner[QOBUZART_SLOTS];
static lv_timer_t *art_timer;
static lv_timer_t *art_drop_timer;

static void rebuild_home(void);
static void refresh_settings(void);
static void row_clicked_cb(lv_event_t *e);
static void run(const job_t *job);
static void maybe_load_more(void);

static void duration_text(int seconds, char *out, size_t size) {
	if (seconds <= 0) {
		out[0] = '\0';
		return;
	}
	snprintf(out, size, "%d:%02d", seconds / 60, seconds % 60);
}

static bool art_any_pending(void) {
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		if (slot_owner[i] >= 0) {
			return true;
		}
	}
	return false;
}

static void art_wake(void) {
	if (art_timer) {
		lv_timer_resume(art_timer);
	}
}

static void art_release_slot(int slot) {
	if (slot < 0 || slot >= QOBUZART_SLOTS) {
		return;
	}
	qobuzart_release(&emby_art_owner, slot);
	slot_owner[slot] = -1;
}

static void art_request_visible(void);

static void art_poll_cb(lv_timer_t *timer) {
	bool freed = false;
	if (!art_any_pending()) {
		lv_timer_pause(timer);
		return;
	}

	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		int row = slot_owner[slot];
		if (row < 0 || row > EMBY_MAX_HELD || !row_thumbs[row]) {
			continue;
		}
		cover_image_t image;
		bool finished = false;
		if (!qobuzart_take(&emby_art_owner, slot, &image, &finished)) {
			if (finished) {
				row_art_failed[row] = true;
				freed = true;
				slot_owner[slot] = -1;
			}
			continue;
		}

		cover_free(&row_images[row]);
		row_images[row] = image;
		row_has_image[row] = true;
		lv_obj_remove_style(row_thumbs[row], &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_TRANSP, 0);
		lv_obj_set_style_radius(row_thumbs[row], 6, 0);
		lv_obj_set_style_clip_corner(row_thumbs[row], true, 0);
		lv_image_set_src(row_thumbs[row], &row_images[row].dsc);

		slot_owner[slot] = -1;
		freed = true;
	}

	if (freed) {
		art_request_visible();
	}
}

static void art_request_visible(void) {
	if (!list_container) {
		return;
	}

	int32_t view_top = lv_obj_get_scroll_y(list_container);
	int32_t view_height = lv_obj_get_height(list_container);
	int32_t margin = view_height / 2;

	uint32_t children = lv_obj_get_child_count(list_container);
	for (uint32_t c = 0; c < children && c <= EMBY_MAX_HELD; c++) {
		int row = (int)c;
		if (!row_thumbs[row] || row_has_image[row] || row_art_failed[row] || !row_cover_url[row][0]) {
			continue;
		}

		lv_obj_t *widget = lv_obj_get_child(list_container, (int32_t)c);
		int32_t y = lv_obj_get_y(widget);
		int32_t h = lv_obj_get_height(widget);
		if (y + h < view_top - margin || y > view_top + view_height + margin) {
			continue;
		}

		bool queued = false;
		for (int slot = 0; slot < QOBUZART_SLOTS && !queued; slot++) {
			queued = slot_owner[slot] == row;
		}
		if (queued) {
			continue;
		}

		int free_slot = -1;
		for (int slot = 0; slot < QOBUZART_SLOTS && free_slot < 0; slot++) {
			if (slot_owner[slot] < 0) {
				free_slot = slot;
			}
		}
		if (free_slot < 0) {
			return;
		}

		slot_owner[free_slot] = row;
		art_wake();
		qobuzart_request(&emby_art_owner, free_slot, row_cover_url[row], ROW_THUMB);
	}
}

static void list_scrolled_cb(lv_event_t *e) {
	(void)e;
	art_request_visible();
	maybe_load_more();
}

static void art_forget_rows(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row <= EMBY_MAX_HELD; row++) {
		row_thumbs[row] = NULL;
		row_cover_url[row][0] = '\0';
		row_has_image[row] = false;
		row_art_failed[row] = false;
		cover_free(&row_images[row]);
	}
}

static void art_drop_pictures(void) {
	for (int slot = 0; slot < QOBUZART_SLOTS; slot++) {
		art_release_slot(slot);
	}
	for (int row = 0; row <= EMBY_MAX_HELD; row++) {
		if (row_thumbs[row] && row_has_image[row]) {
			lv_image_set_src(row_thumbs[row], &icon_music2);
			lv_obj_add_style(row_thumbs[row], &theme_style_icon, 0);
			lv_obj_set_style_image_recolor_opa(row_thumbs[row], LV_OPA_COVER, 0);
			lv_obj_set_style_clip_corner(row_thumbs[row], false, 0);
			lv_obj_set_style_radius(row_thumbs[row], 0, 0);
		}
		row_has_image[row] = false;
		cover_free(&row_images[row]);
	}
}

static void art_drop_cb(lv_timer_t *timer) {
	lv_timer_pause(timer);
	art_drop_pictures();
	malloc_trim(0);
}

static void list_loaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_pause(art_drop_timer);
	}
	if (!list_container) {
		return;
	}
	art_wake();
	lv_obj_update_layout(list_container);
	art_request_visible();
}

static void list_unloaded_cb(lv_event_t *e) {
	(void)e;
	if (art_drop_timer) {
		lv_timer_reset(art_drop_timer);
		lv_timer_resume(art_drop_timer);
	}
}

// ---------------------------------------------------------------------------
// list rendering
// ---------------------------------------------------------------------------

static bool list_has_shuffle_header(job_kind_t kind) {
	return (kind == JOB_ALBUM_TRACKS || kind == JOB_PLAYLIST_TRACKS) && result_count > 0;
}

static lv_obj_t *make_row(const char *name, const char *detail, const char *cover_url, int row_slot, int user_index) {
	lv_obj_t *row = lv_btn_create(list_container);
	lv_obj_set_size(row, lv_pct(100), 88);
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
	lv_obj_add_event_cb(row, row_clicked_cb, LV_EVENT_CLICKED, (void *)(intptr_t)user_index);

	if (cover_url && cover_url[0] && row_slot >= 0 && row_slot <= EMBY_MAX_HELD) {
		lv_obj_t *thumb = lv_image_create(row);
		lv_obj_set_size(thumb, ROW_THUMB, ROW_THUMB);
		lv_image_set_inner_align(thumb, LV_IMAGE_ALIGN_CENTER);
		lv_image_set_src(thumb, &icon_music2);
		lv_obj_add_style(thumb, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor_opa(thumb, LV_OPA_COVER, 0);
		lv_obj_set_event_bubble(thumb, true);
		row_thumbs[row_slot] = thumb;
		snprintf(row_cover_url[row_slot], sizeof(row_cover_url[0]), "%s", cover_url);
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
	lv_obj_set_flex_align(texts, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

	lv_obj_t *label = lv_label_create(texts);
	lv_label_set_text(label, name);
	lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
	lv_obj_set_width(label, lv_pct(100));
	lv_obj_set_height(label, lv_font_get_line_height(&font_ui_22));
	lv_obj_add_style(label, &theme_style_text, 0);
	lv_obj_set_style_text_font(label, &font_ui_22, 0);

	if (detail && detail[0]) {
		lv_obj_t *sub = lv_label_create(texts);
		lv_label_set_text(sub, detail);
		lv_label_set_long_mode(sub, LV_LABEL_LONG_DOT);
		lv_obj_set_width(sub, lv_pct(100));
		lv_obj_set_height(sub, lv_font_get_line_height(&font_ui_18));
		lv_obj_add_style(sub, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(sub, &font_ui_18, 0);
	}

	return row;
}

static void fill_list(int from) {
	if (from == 0) {
		art_forget_rows();
		lv_obj_clean(list_container);
	}
	list_kind = result_kind;

	bool has_shuffle = list_has_shuffle_header(result_kind);
	int slot_offset = has_shuffle ? 1 : 0;

	if (from == 0 && has_shuffle) {
		char sub[64];
		snprintf(sub, sizeof(sub), "%d", result_count);
		make_row(tr("emby_shuffle"), sub, NULL, 0, -1);
	}

	for (int i = from; i < result_count; i++) {
		char detail[400];
		detail[0] = '\0';

		switch (result_kind) {
		case JOB_ALBUM_TRACKS:
		case JOB_PLAYLIST_TRACKS:
		case JOB_SEARCH_TRACKS: {
			const emby_track_t *t = &result_tracks[i];
			char length[16];
			duration_text(t->duration, length, sizeof(length));
			char title_buf[EMBY_TITLE_MAX + 16];
			if (result_kind == JOB_ALBUM_TRACKS && t->track_number > 0) {
				snprintf(title_buf, sizeof(title_buf), "%d. %s", t->track_number, t->title);
			} else {
				snprintf(title_buf, sizeof(title_buf), "%s", t->title);
			}
			if (t->artist[0] && length[0]) {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %s", t->artist, length);
			} else if (t->artist[0]) {
				snprintf(detail, sizeof(detail), "%s", t->artist);
			} else {
				snprintf(detail, sizeof(detail), "%s", length);
			}
			make_row(title_buf, detail, t->cover, i + slot_offset, i);
			break;
		}
		case JOB_RECENT_ALBUMS:
		case JOB_ALBUMS:
		case JOB_ARTIST_ALBUMS:
		case JOB_GENRE_ALBUMS:
		case JOB_SEARCH_ALBUMS: {
			const emby_album_t *a = &result_albums[i];
			if (a->artist[0] && a->year > 0) {
				snprintf(detail, sizeof(detail), "%s \xC2\xB7 %d", a->artist, a->year);
			} else if (a->artist[0]) {
				snprintf(detail, sizeof(detail), "%s", a->artist);
			} else if (a->year > 0) {
				snprintf(detail, sizeof(detail), "%d", a->year);
			}
			make_row(a->title, detail, a->cover, i, i);
			break;
		}
		case JOB_ARTISTS:
		case JOB_SEARCH_ARTISTS: {
			const emby_artist_t *a = &result_artists[i];
			if (a->album_count > 0) {
				snprintf(detail, sizeof(detail), tr("emby_album_count"), a->album_count);
			} else if (a->song_count > 0) {
				snprintf(detail, sizeof(detail), tr("emby_song_count"), a->song_count);
			}
			make_row(a->name, detail, a->image, i, i);
			break;
		}
		case JOB_GENRES:
			make_row(result_genres[i].name, "", NULL, i, i);
			break;
		case JOB_PLAYLISTS: {
			const emby_playlist_t *p = &result_playlists[i];
			if (p->track_count > 0) {
				snprintf(detail, sizeof(detail), tr("emby_song_count"), p->track_count);
			}
			make_row(p->name, detail, NULL, i, i);
			break;
		}
		default:
			break;
		}
	}

	lv_obj_update_layout(list_container);
	art_request_visible();
	lv_obj_set_hidden(list_empty, result_count != 0);
	lv_label_set_text(list_title, result_title);
}

// ---------------------------------------------------------------------------
// playback & prefetching
// ---------------------------------------------------------------------------

static pthread_mutex_t queued_lock = PTHREAD_MUTEX_INITIALIZER;
static emby_track_t queued_tracks[EMBY_QUEUE_MAX];
static int queued_count;

static pthread_mutex_t prefetch_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t prefetch_ready = PTHREAD_COND_INITIALIZER;
static char prefetch_want_id[EMBY_ID_MAX];
static bool prefetch_started;
static char prefetch_failed_id[EMBY_ID_MAX];
static uint32_t prefetch_failed_ms;

static bool waiting_for_track;

static void slow_start_async(void *user) {
	int seconds = (int)(intptr_t)user;
	char message[128];
	snprintf(message, sizeof(message), tr("stream_slow_connection"), seconds);
	gui_notify_popup(message);
}

static void on_slow_start(int seconds) { gui_post(slow_start_async, (void *)(intptr_t)seconds); }

static void downloading_note_async(void *user) {
	(void)user;
	gui_notify_popup("downloading");
}

static void cover_ready_async(void *user) {
	char *path = user;
	device_state_t state;
	device_state_get(&state);
	if (path && strcmp(path, state.current_file) == 0) {
		player_refresh_now_playing();
	}
	free(path);
}

typedef struct {
	bool open_player;
	bool shuffle;
	double start_pos_secs;
} play_started_arg_t;

static void play_started_async(void *user) {
	play_started_arg_t *a = user;
	if (a) {
		if (a->shuffle) {
			playlist_set_mode(PLAYBACK_MODE_SHUFFLE);
		}
		if (a->start_pos_secs > 0.5) {
			device_state_seek(a->start_pos_secs);
		}
		player_refresh_now_playing();
		if (a->open_player) {
			switch_screen(player_screen);
		}
		free(a);
	} else {
		player_refresh_now_playing();
		switch_screen(player_screen);
	}
}

static bool track_is_playable(const char *path) {
	char id[EMBY_ID_MAX];
	if (!embycache_item_id(path, id, sizeof(id))) {
		return false;
	}
	if (embycache_find(id, NULL, 0)) {
		return true;
	}
	bool growing = growfile_is_growing(path);
	char active[EMBY_ID_MAX];
	bool downloading = embycache_downloading(active, sizeof(active)) && strcmp(active, id) == 0;
	return growing || downloading;
}

static void *prefetch_main(void *arg);

static void ensure_prefetch_started(void) {
	pthread_mutex_lock(&prefetch_lock);
	if (!prefetch_started) {
		pthread_t thread;
		if (pthread_create(&thread, NULL, prefetch_main, NULL) == 0) {
			pthread_detach(thread);
			prefetch_started = true;
		}
	}
	pthread_cond_broadcast(&prefetch_ready);
	pthread_mutex_unlock(&prefetch_lock);
}

static void prefetch_urgent(const char *wanted_path) {
	char wanted[EMBY_ID_MAX];
	if (!embycache_item_id(wanted_path ? wanted_path : "", wanted, sizeof(wanted))) {
		return;
	}

	char stem[512];
	snprintf(stem, sizeof(stem), "%s", wanted_path ? wanted_path : "");
	char *dot = strrchr(stem, '.');
	if (dot) {
		*(dot + 1) = '\0';
	}
	char active[EMBY_ID_MAX];
	bool already_ours = (stem[0] && growfile_prefix_is_growing(stem)) ||
						(embycache_downloading(active, sizeof(active)) && strcmp(active, wanted) == 0);
	if (!already_ours) {
		streamturn_abandon_all();
	}

	embycache_set_network_wanted(true);
	ensure_prefetch_started();

	pthread_mutex_lock(&prefetch_lock);
	snprintf(prefetch_want_id, sizeof(prefetch_want_id), "%s", wanted);
	pthread_cond_broadcast(&prefetch_ready);
	pthread_mutex_unlock(&prefetch_lock);
}

static void resume_if_waiting_async(void *user) {
	(void)user;
	if (!waiting_for_track || wifitransfer_get_enabled()) {
		return;
	}
	int index = playlist_current_index();
	char path[512];
	if (index < 0 || !playlist_path_at(index, path, sizeof(path))) {
		return;
	}
	if (embycache_owns(path) && !track_is_playable(path)) {
		return;
	}
	waiting_for_track = false;
	device_state_play_queue_index(index);
	player_refresh_now_playing();
}

static bool emby_prepare_track(const char *path) {
	if (!embycache_owns(path)) {
		waiting_for_track = false;
		return true;
	}
	if (track_is_playable(path)) {
		waiting_for_track = false;
		return true;
	}
	embycache_set_network_wanted(true);
	waiting_for_track = true;
	device_state_stop();
	prefetch_urgent(path);
	gui_post(downloading_note_async, NULL);
	return false;
}

static bool prepare_track(const emby_track_t *track, char *path, size_t size) {
	char url[EMBY_URL_MAX];
	if (!emby_stream_url(track->id, url, sizeof(url))) {
		return false;
	}
	const char *mime = emby_expected_mime(track->container);

	pthread_mutex_lock(&prefetch_lock);
	bool superseded = prefetch_want_id[0] != '\0' && strcmp(prefetch_want_id, track->id) != 0;
	pthread_mutex_unlock(&prefetch_lock);
	if (superseded) {
		return false;
	}

	if (!embycache_start(track->id, url, mime, track->duration, path, size)) {
		return false;
	}

	embycache_write_sidecars(path, track, track->cover);
	embycache_note_played(path);

	char *owned = strdup(path);
	if (owned) {
		gui_post(cover_ready_async, owned);
	}
	return true;
}

static bool start_tracks_playback(const emby_track_t *tracks, int count, int start_index, bool shuffle,
								  double start_pos_secs, bool open_player) {
	if (!tracks || count <= 0) {
		return false;
	}
	if (count > EMBY_QUEUE_MAX) {
		count = EMBY_QUEUE_MAX;
	}
	if (start_index < 0 || start_index >= count) {
		start_index = 0;
	}

	streamturn_abandon_all();

	const emby_track_t *first = &tracks[start_index];
	char url[EMBY_URL_MAX];
	if (!emby_stream_url(first->id, url, sizeof(url))) {
		snprintf(result_error, sizeof(result_error), "%s", tr("emby_not_configured"));
		return false;
	}

	if (!embycache_ready()) {
		const char *sd = storage_sd_root();
		if (sd && sd[0]) {
			embycache_set_root(sd);
		}
	}

	char path[512];
	const char *first_mime = emby_expected_mime(first->container);
	if (!embycache_start(first->id, url, first_mime, first->duration, path, sizeof(path))) {
		const char *why = embycache_last_error();
		fprintf(stderr, "emby: start_tracks_playback failed for %s: %s\n", first->id, why ? why : "");
		snprintf(result_error, sizeof(result_error), "%s", why && why[0] ? why : tr("download_failed"));
		return false;
	}

	embycache_note_played(path);
	embycache_write_sidecars(path, first, NULL);

	static char paths[EMBY_QUEUE_MAX][512];
	static const char *path_ptr[EMBY_QUEUE_MAX];

	pthread_mutex_lock(&queued_lock);
	queued_count = count;
	for (int i = 0; i < count; i++) {
		queued_tracks[i] = tracks[i];
	}
	pthread_mutex_unlock(&queued_lock);

	for (int i = 0; i < count; i++) {
		if (i == start_index) {
			snprintf(paths[i], sizeof(paths[0]), "%s", path);
		} else {
			embycache_path(tracks[i].id, emby_expected_mime(tracks[i].container), paths[i], sizeof(paths[0]));
			embycache_write_sidecars(paths[i], &tracks[i], NULL);
		}
		path_ptr[i] = paths[i];
	}

	device_state_play_list(path_ptr, count, start_index);

	// Download cover after playback has already started.
	embycache_write_sidecars(path, first, first->cover);

	play_started_arg_t *arg = calloc(1, sizeof(*arg));
	if (arg) {
		arg->open_player = open_player;
		arg->shuffle = shuffle;
		arg->start_pos_secs = start_pos_secs;
	}
	gui_post(play_started_async, arg);
	ensure_prefetch_started();
	return true;
}

static void append_tracks_to_queued(const emby_track_t *tracks, int count, bool insert_next) {
	if (!tracks || count <= 0) {
		return;
	}
	pthread_mutex_lock(&queued_lock);
	for (int i = 0; i < count; i++) {
		bool exists = false;
		for (int k = 0; k < queued_count; k++) {
			if (strcmp(queued_tracks[k].id, tracks[i].id) == 0) {
				exists = true;
				break;
			}
		}
		if (!exists && queued_count < EMBY_QUEUE_MAX) {
			queued_tracks[queued_count++] = tracks[i];
		}
	}
	pthread_mutex_unlock(&queued_lock);

	for (int i = 0; i < count; i++) {
		char path[512];
		embycache_path(tracks[i].id, emby_expected_mime(tracks[i].container), path, sizeof(path));
		if (!path[0]) {
			continue;
		}
		embycache_write_sidecars(path, &tracks[i], NULL);
		if (insert_next) {
			playlist_insert_next(path);
		} else {
			playlist_insert_at(path, playlist_count());
		}
	}
	device_state_queue_changed();
	trackmenu_notify_now_playing();
	ensure_prefetch_started();
}

static void queue_watch_cb(lv_timer_t *timer) {
	(void)timer;
	bool library_queue = playlist_is_library_backed();
	if (library_queue) {
		embycache_set_protected(NULL, 0);
		waiting_for_track = false;
	}

	bool transfer_on = wifitransfer_get_enabled();
	if (transfer_on) {
		waiting_for_track = false;
	}

	int count = playlist_count();
	int current = playlist_current_index();

	static char queued[EMBYCACHE_PROTECTED_MAX][512];
	static const char *queued_ptr[EMBYCACHE_PROTECTED_MAX];
	int protect = 0;
	for (int i = current; !library_queue && i >= 0 && i < count && protect < EMBYCACHE_PROTECTED_MAX; i++) {
		if (playlist_path_at(i, queued[protect], sizeof(queued[0]))) {
			queued_ptr[protect] = queued[protect];
			protect++;
		}
	}
	if (!library_queue) {
		embycache_set_protected(queued_ptr, protect);
	}

	char want_id[EMBY_ID_MAX] = "";
	if (!library_queue && !transfer_on && current >= 0) {
		for (int i = current; i <= current + PREFETCH_AHEAD && i < count && !want_id[0]; i++) {
			char path[512];
			if (!playlist_path_at(i, path, sizeof(path)) || !embycache_owns(path)) {
				continue;
			}
			char id[EMBY_ID_MAX];
			if (embycache_item_id(path, id, sizeof(id)) && !embycache_find(id, NULL, 0)) {
				snprintf(want_id, sizeof(want_id), "%s", id);
			}
		}
	}

	pthread_mutex_lock(&prefetch_lock);
	if (strcmp(want_id, prefetch_want_id) != 0) {
		snprintf(prefetch_want_id, sizeof(prefetch_want_id), "%s", want_id);
		pthread_cond_broadcast(&prefetch_ready);
	}
	pthread_mutex_unlock(&prefetch_lock);

	if (waiting_for_track) {
		int index = playlist_current_index();
		char wanted[512];
		if (index >= 0 && playlist_path_at(index, wanted, sizeof(wanted)) && !embycache_owns(wanted)) {
			waiting_for_track = false;
		}
	}

	embycache_set_network_wanted(want_id[0] != '\0' || waiting_for_track);
}

static void *prefetch_main(void *arg) {
	(void)arg;
	thread_be_background("emby prefetch");

	for (;;) {
		pthread_mutex_lock(&prefetch_lock);
		while (!prefetch_want_id[0]) {
			pthread_cond_wait(&prefetch_ready, &prefetch_lock);
		}
		char id[EMBY_ID_MAX];
		snprintf(id, sizeof(id), "%s", prefetch_want_id);
		pthread_mutex_unlock(&prefetch_lock);

		if (strcmp(id, prefetch_failed_id) == 0 && lv_tick_get() - prefetch_failed_ms < PREFETCH_RETRY_MS) {
			usleep(300 * 1000);
			continue;
		}

		emby_track_t track;
		bool found = false;
		pthread_mutex_lock(&queued_lock);
		for (int i = 0; i < queued_count; i++) {
			if (strcmp(queued_tracks[i].id, id) == 0) {
				track = queued_tracks[i];
				found = true;
				break;
			}
		}
		pthread_mutex_unlock(&queued_lock);

		if (!found) {
			snprintf(prefetch_failed_id, sizeof(prefetch_failed_id), "%s", id);
			prefetch_failed_ms = lv_tick_get();
			pthread_mutex_lock(&prefetch_lock);
			if (strcmp(prefetch_want_id, id) == 0) {
				prefetch_want_id[0] = '\0';
			}
			pthread_mutex_unlock(&prefetch_lock);
			continue;
		}

		embycache_wait_idle();

		pthread_mutex_lock(&prefetch_lock);
		bool moved_on = strcmp(prefetch_want_id, id) != 0;
		pthread_mutex_unlock(&prefetch_lock);
		if (moved_on) {
			continue;
		}

		char next_path[512];
		bool ok = prepare_track(&track, next_path, sizeof(next_path));
		if (!ok) {
			snprintf(prefetch_failed_id, sizeof(prefetch_failed_id), "%s", id);
			prefetch_failed_ms = lv_tick_get();
		} else if (strcmp(prefetch_failed_id, id) == 0) {
			prefetch_failed_id[0] = '\0';
		}

		pthread_mutex_lock(&prefetch_lock);
		if (strcmp(prefetch_want_id, id) == 0) {
			prefetch_want_id[0] = '\0';
		}
		bool superseded = prefetch_want_id[0] != '\0' && strcmp(prefetch_want_id, id) != 0;
		pthread_mutex_unlock(&prefetch_lock);

		char active[EMBY_ID_MAX];
		if (ok && superseded && embycache_downloading(active, sizeof(active)) && strcmp(active, id) == 0) {
			embycache_abandon_all();
		}

		if (ok && !superseded) {
			gui_post(resume_if_waiting_async, NULL);
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// worker thread & completion
// ---------------------------------------------------------------------------

static void job_done_cb(void *user) {
	(void)user;
	busy_hide();

	if (result_error[0]) {
		gui_notify_popup(result_error);
		page_loading = false;
		return;
	}

	switch (result_kind) {
	case JOB_LOGIN:
		embyremote_sync();
		rebuild_home();
		switch_screen(emby_screen);
		toast_success("signed_in");
		break;

	case JOB_PLAY:
	case JOB_SHUFFLE_ALL:
	case JOB_REMOTE_PLAY:
		break;

	default:
		fill_list(result_from);
		page_loading = false;
		page_more = (result_kind != JOB_RECENT_ALBUMS) &&
					(result_count - result_from == EMBY_PAGE_LIMIT) && result_count < EMBY_MAX_HELD;
		if (lv_screen_active() != list_screen && result_from == 0) {
			switch_screen(list_screen);
		}
		break;
	}
}

static void *worker_main(void *arg) {
	(void)arg;
	thread_be_low_priority("emby worker");

	for (;;) {
		pthread_mutex_lock(&job_lock);
		while (!have_pending) {
			pthread_cond_wait(&job_ready, &job_lock);
		}
		job_t job = pending;
		pending.remote_tracks = NULL;
		have_pending = false;
		pthread_mutex_unlock(&job_lock);

		result_error[0] = '\0';
		result_kind = job.kind;

		int off = job.offset;
		if (off < 0 || off >= EMBY_MAX_HELD) {
			off = 0;
		}
		int want = EMBY_MAX_HELD - off;
		if (want > EMBY_PAGE_LIMIT) {
			want = EMBY_PAGE_LIMIT;
		}

		bool is_list = (job.kind != JOB_PLAY && job.kind != JOB_SHUFFLE_ALL && job.kind != JOB_REMOTE_PLAY &&
						job.kind != JOB_LOGIN);
		if (is_list && off == 0) {
			result_count = 0;
			result_title[0] = '\0';
		}

		int n = 0;
		switch (job.kind) {
		case JOB_LOGIN:
			if (!emby_login(job.text, job.text2, job.text3)) {
				snprintf(result_error, sizeof(result_error), "%s", emby_last_error());
			}
			break;

		case JOB_RECENT_ALBUMS:
			n = emby_recent_albums(result_albums, EMBY_PAGE_LIMIT);
			snprintf(result_title, sizeof(result_title), "%s", tr("emby_recently_added"));
			break;

		case JOB_ARTISTS:
			n = emby_artists(off, result_artists + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("artists"));
			break;

		case JOB_ALBUMS:
			n = emby_albums(off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("albums"));
			break;

		case JOB_GENRES:
			n = emby_genres(off, result_genres + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("music_genres"));
			break;

		case JOB_PLAYLISTS:
			n = emby_playlists(off, result_playlists + off, want);
			snprintf(result_title, sizeof(result_title), "%s", tr("playlists"));
			break;

		case JOB_ARTIST_ALBUMS:
			n = emby_artist_albums(job.id_text, off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_GENRE_ALBUMS:
			n = emby_genre_albums(job.id_text, off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_ALBUM_TRACKS:
			n = emby_album_tracks(job.id_text, job.text, job.cover_url, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_PLAYLIST_TRACKS:
			n = emby_playlist_tracks(job.id_text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_SEARCH_TRACKS:
			n = emby_search_tracks(job.text, off, result_tracks + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_SEARCH_ALBUMS:
			n = emby_search_albums(job.text, off, result_albums + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_SEARCH_ARTISTS:
			n = emby_search_artists(job.text, off, result_artists + off, want);
			snprintf(result_title, sizeof(result_title), "%.150s", job.text);
			break;

		case JOB_SHUFFLE_ALL: {
			emby_track_t *rnd = calloc(100, sizeof(*rnd));
			if (!rnd) {
				snprintf(result_error, sizeof(result_error), "%s", tr("out_of_memory"));
				break;
			}
			int count = emby_random_tracks(rnd, 100);
			if (count < 0) {
				snprintf(result_error, sizeof(result_error), "%s", emby_last_error());
			} else if (count == 0) {
				snprintf(result_error, sizeof(result_error), "%s", tr("no_results"));
			} else {
				start_tracks_playback(rnd, count, 0, true, 0.0, true);
			}
			free(rnd);
			break;
		}

		case JOB_PLAY: {
			int idx = job.index;
			if (job.shuffle && result_count > 0) {
				idx = (int)(lv_rand(0, (uint32_t)(result_count - 1)));
			}
			start_tracks_playback(result_tracks, result_count, idx, job.shuffle, 0.0, true);
			break;
		}

		case JOB_REMOTE_PLAY:
			if (job.remote_tracks && job.remote_count > 0) {
				start_tracks_playback(job.remote_tracks, job.remote_count, job.index, job.shuffle, job.start_pos_secs,
									  false);
			}
			free(job.remote_tracks);
			break;

		default:
			break;
		}

		if (n < 0) {
			snprintf(result_error, sizeof(result_error), "%s", emby_last_error());
			n = 0;
		}
		if (is_list) {
			result_from = off;
			result_count = off + n;
		}

		gui_post(job_done_cb, NULL);
	}
	return NULL;
}

static void start_worker(void) {
	if (worker_started) {
		return;
	}
	pthread_t thread;
	if (pthread_create(&thread, NULL, worker_main, NULL) == 0) {
		pthread_detach(thread);
		worker_started = true;
	}
}

// ---------------------------------------------------------------------------
// list history & navigation
// ---------------------------------------------------------------------------

static job_t list_history[LIST_HISTORY_DEPTH];
static int list_history_len;
static job_t current_list_job;
static bool have_current_list;

static bool job_is_list(job_kind_t kind) {
	return kind != JOB_NONE && kind != JOB_LOGIN && kind != JOB_PLAY && kind != JOB_SHUFFLE_ALL &&
		   kind != JOB_REMOTE_PLAY;
}

static bool list_back_has_step(void) { return list_history_len > 0; }

static bool list_back_guard(void) {
	if (list_history_len == 0) {
		have_current_list = false;
		return false;
	}
	job_t previous = list_history[--list_history_len];
	have_current_list = true;
	current_list_job = previous;
	page_more = false;
	page_loading = false;
	start_worker();
	busy_show();
	submit(&previous);
	return true;
}

static void run(const job_t *job) {
	if (job_is_list(job->kind)) {
		bool same = have_current_list && current_list_job.kind == job->kind &&
					strcmp(current_list_job.id_text, job->id_text) == 0 &&
					strcmp(current_list_job.text, job->text) == 0;
		if (have_current_list && !same && lv_screen_active() == list_screen && list_history_len < LIST_HISTORY_DEPTH) {
			list_history[list_history_len++] = current_list_job;
		} else if (lv_screen_active() != list_screen) {
			list_history_len = 0;
		}
		current_list_job = *job;
		have_current_list = true;
		page_more = false;
		page_loading = false;
	}

	start_worker();
	if (job->kind != JOB_PLAY && job->kind != JOB_REMOTE_PLAY) {
		busy_show();
	}
	submit(job);
}

static void maybe_load_more(void) {
	if (page_loading || !page_more) {
		return;
	}
	if (lv_screen_active() != list_screen || !have_current_list || !job_is_list(current_list_job.kind)) {
		return;
	}
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	if (lv_obj_get_scroll_bottom(list_container) > lv_obj_get_height(list_container)) {
		return;
	}
	page_loading = true;
	job_t job = current_list_job;
	job.offset = result_count;
	start_worker();
	submit(&job);
}

static void row_clicked_cb(lv_event_t *e) {
	if (switcher_back_drag_active() || player_sheet_drag_active()) {
		return;
	}
	int index = (int)(intptr_t)lv_event_get_user_data(e);

	job_t job = {0};

	if (index == -1 && list_has_shuffle_header(list_kind)) {
		job.kind = JOB_PLAY;
		job.index = 0;
		job.shuffle = true;
		run(&job);
		return;
	}

	if (index < 0 || index >= result_count) {
		return;
	}

	switch (list_kind) {
	case JOB_ALBUM_TRACKS:
	case JOB_PLAYLIST_TRACKS:
	case JOB_SEARCH_TRACKS:
		job.kind = JOB_PLAY;
		job.index = index;
		run(&job);
		return;

	case JOB_RECENT_ALBUMS:
	case JOB_ALBUMS:
	case JOB_ARTIST_ALBUMS:
	case JOB_GENRE_ALBUMS:
	case JOB_SEARCH_ALBUMS:
		job.kind = JOB_ALBUM_TRACKS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_albums[index].id);
		snprintf(job.text, sizeof(job.text), "%s", result_albums[index].title);
		snprintf(job.cover_url, sizeof(job.cover_url), "%s", result_albums[index].cover);
		run(&job);
		return;

	case JOB_ARTISTS:
	case JOB_SEARCH_ARTISTS:
		job.kind = JOB_ARTIST_ALBUMS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_artists[index].id);
		snprintf(job.text, sizeof(job.text), "%s", result_artists[index].name);
		run(&job);
		return;

	case JOB_GENRES:
		job.kind = JOB_GENRE_ALBUMS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_genres[index].id);
		snprintf(job.text, sizeof(job.text), "%s", result_genres[index].name);
		run(&job);
		return;

	case JOB_PLAYLISTS:
		job.kind = JOB_PLAYLIST_TRACKS;
		snprintf(job.id_text, sizeof(job.id_text), "%s", result_playlists[index].id);
		snprintf(job.text, sizeof(job.text), "%s", result_playlists[index].name);
		run(&job);
		return;

	default:
		return;
	}
}

// ---------------------------------------------------------------------------
// search page
// ---------------------------------------------------------------------------

static lv_obj_t *search_field;
static lv_obj_t *search_clear_btn;
static keyboard_t *search_keyboard;
static int search_kind_index; // 0 tracks, 1 albums, 2 artists
static lv_obj_t *search_pills[3];

static void paint_search_pills(void) {
	for (int i = 0; i < 3; i++) {
		if (!search_pills[i]) {
			continue;
		}
		bool on = i == search_kind_index;
		lv_obj_set_style_bg_color(search_pills[i], on ? theme()->accent : theme()->surface_pressed, 0);
		lv_obj_set_style_text_color(lv_obj_get_child(search_pills[i], 0), on ? lv_color_white() : theme()->text_primary,
									0);
	}
}

static void search_pill_cb(lv_event_t *e) {
	search_kind_index = (int)(intptr_t)lv_event_get_user_data(e);
	paint_search_pills();
}

static void refresh_search_clear(void) {
	if (!search_clear_btn) {
		return;
	}
	const char *text = lv_textarea_get_text(search_field);
	lv_obj_set_hidden(search_clear_btn, !(text && text[0]));
}

static void search_field_changed_cb(lv_event_t *e) {
	(void)e;
	refresh_search_clear();
}

static void search_clear_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
	refresh_search_clear();
}

static void search_accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(search_field);
	if (!text || !*text) {
		return;
	}
	job_t job = {0};
	job.kind = search_kind_index == 1 ? JOB_SEARCH_ALBUMS
									  : (search_kind_index == 2 ? JOB_SEARCH_ARTISTS : JOB_SEARCH_TRACKS);
	snprintf(job.text, sizeof(job.text), "%s", text);
	run(&job);
}

static void open_search_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
	refresh_search_clear();
	switch_screen(search_screen);
}

static void build_search_page(gui_config_t *cfg) {
	search_screen = lv_obj_create(NULL);
	lv_obj_add_style(search_screen, &theme_style_screen, 0);

	settingsrow_title(search_screen, cfg, "emby_search");
	int top = settingsrow_content_top(cfg);

	search_field = lv_textarea_create(search_screen);
	lv_textarea_set_one_line(search_field, true);
	lv_textarea_set_placeholder_text(search_field, tr("artist_album_or_track"));
	lv_obj_set_size(search_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(search_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(search_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(search_field, &theme_style_card, 0);
	lv_obj_set_style_radius(search_field, 12, 0);
	lv_obj_set_style_border_width(search_field, 0, 0);
	lv_obj_set_style_shadow_width(search_field, 0, 0);
	lv_obj_set_style_pad_all(search_field, 14, 0);
	lv_obj_set_style_pad_right(search_field, 60, 0);
	lv_obj_set_style_text_font(search_field, &font_ui_24, 0);
	keyboard_style_caret(search_field);
	lv_obj_add_event_cb(search_field, search_field_changed_cb, LV_EVENT_VALUE_CHANGED, NULL);

	search_clear_btn = lv_btn_create(search_screen);
	lv_obj_set_size(search_clear_btn, 56, 56);
	lv_obj_align(search_clear_btn, LV_ALIGN_TOP_RIGHT, -cfg->padding - 4, top + 3);
	lv_obj_set_style_bg_opa(search_clear_btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(search_clear_btn, 0, 0);
	lv_obj_set_style_border_width(search_clear_btn, 0, 0);
	lv_obj_set_style_pad_all(search_clear_btn, 0, 0);
	lv_obj_set_hidden(search_clear_btn, true);
	lv_obj_add_event_cb(search_clear_btn, search_clear_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *clear_icon = lv_image_create(search_clear_btn);
	lv_image_set_src(clear_icon, &icon_clear);
	lv_obj_add_style(clear_icon, &theme_style_icon, 0);
	lv_obj_set_style_image_opa(clear_icon, LV_OPA_70, 0);
	lv_obj_center(clear_icon);

	static const char *const KINDS[] = {"search_tracks_2", "albums", "artists"};
	for (int i = 0; i < 3; i++) {
		lv_obj_t *pill = lv_btn_create(search_screen);
		lv_obj_set_size(pill, 140, 52);
		lv_obj_set_style_radius(pill, LV_RADIUS_CIRCLE, 0);
		lv_obj_set_style_shadow_width(pill, 0, 0);
		lv_obj_set_style_border_width(pill, 0, 0);
		lv_obj_align(pill, LV_ALIGN_TOP_LEFT, cfg->padding + i * 150, top + 78);
		lv_obj_add_event_cb(pill, search_pill_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);

		lv_obj_t *label = lv_label_create(pill);
		lv_label_set_text(label, tr(KINDS[i]));
		lv_obj_set_style_text_font(label, &font_ui_20, 0);
		lv_obj_center(label);
		search_pills[i] = pill;
	}
	paint_search_pills();

	search_keyboard =
		keyboard_create(search_screen, cfg->screen_width, 316, search_field, NULL, "ok", search_accept_cb, NULL);
	switcher_attach_back_gesture(search_screen);
	theme_register_refresh(paint_search_pills);
}

// ---------------------------------------------------------------------------
// sign-in page (server address, username, password)
// ---------------------------------------------------------------------------

static lv_obj_t *server_field;
static lv_obj_t *user_field;
static lv_obj_t *password_field;
static lv_obj_t *password_eye_icon;
static keyboard_t *login_keyboard;

static void password_eye_refresh(void) {
	bool hidden = lv_textarea_get_password_mode(password_field);
	lv_image_set_src(password_eye_icon, hidden ? &icon_eye : &icon_eye_off);
	keyboard_refresh_password(password_field);
}

static void password_eye_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_password_mode(password_field, !lv_textarea_get_password_mode(password_field));
	password_eye_refresh();
}

static void focus_login_field(lv_obj_t *field) {
	lv_obj_t *const fields[] = {server_field, user_field, password_field};
	keyboard_set_field(login_keyboard, field);
	for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		if (!fields[i]) {
			continue;
		}
		bool on = fields[i] == field;
		if (on) {
			lv_obj_add_state(fields[i], LV_STATE_FOCUSED);
		} else {
			lv_obj_remove_state(fields[i], LV_STATE_FOCUSED);
		}
		keyboard_show_caret(fields[i], on);
	}
}

static void login_field_click_cb(lv_event_t *e) { focus_login_field(lv_event_get_target(e)); }

static void login_accept_cb(lv_event_t *e) {
	(void)e;
	const char *addr = lv_textarea_get_text(server_field);
	const char *user = lv_textarea_get_text(user_field);
	const char *pass = lv_textarea_get_text(password_field);
	if (!addr || !*addr) {
		gui_notify_popup("emby_host_required");
		return;
	}
	if (!user || !*user) {
		gui_notify_popup("emby_username_required");
		return;
	}

	job_t job = {0};
	job.kind = JOB_LOGIN;
	snprintf(job.text, sizeof(job.text), "%s", addr);
	snprintf(job.text2, sizeof(job.text2), "%s", user);
	snprintf(job.text3, sizeof(job.text3), "%s", pass ? pass : "");
	run(&job);

	lv_textarea_set_text(password_field, "");
}

static lv_obj_t *make_login_field(lv_obj_t *parent, gui_config_t *cfg, const char *placeholder, int y) {
	lv_obj_t *field = lv_textarea_create(parent);
	lv_textarea_set_one_line(field, true);
	lv_textarea_set_placeholder_text(field, tr(placeholder));
	lv_obj_set_size(field, cfg->screen_width - 2 * cfg->padding, 56);
	lv_obj_set_scrollbar_mode(field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(field, LV_ALIGN_TOP_LEFT, cfg->padding, y);
	lv_obj_add_style(field, &theme_style_card, 0);
	lv_obj_set_style_radius(field, 12, 0);
	lv_obj_set_style_border_width(field, 0, 0);
	lv_obj_set_style_shadow_width(field, 0, 0);
	lv_obj_set_style_pad_hor(field, 14, 0);
	lv_obj_set_style_pad_ver(field, 10, 0);
	lv_obj_set_style_text_font(field, &font_ui_22, 0);
	keyboard_style_caret(field);
	lv_obj_add_event_cb(field, login_field_click_cb, LV_EVENT_CLICKED, NULL);
	return field;
}

static void build_login_page(gui_config_t *cfg) {
	login_screen = lv_obj_create(NULL);
	lv_obj_add_style(login_screen, &theme_style_screen, 0);

	settingsrow_title(login_screen, cfg, "emby_sign_in_title");
	int top = settingsrow_content_top(cfg);

	server_field = make_login_field(login_screen, cfg, "emby_server_placeholder", top);
	user_field = make_login_field(login_screen, cfg, "emby_username", top + 68);
	password_field = make_login_field(login_screen, cfg, "password", top + 136);

	keyboard_style_password(password_field, 0);
	lv_obj_set_style_pad_right(password_field, 56, 0);

	lv_obj_t *eye = lv_btn_create(login_screen);
	lv_obj_set_size(eye, 52, 52);
	lv_obj_align(eye, LV_ALIGN_TOP_RIGHT, -cfg->padding - 4, top + 136 + 2);
	lv_obj_set_style_bg_opa(eye, LV_OPA_TRANSP, 0);
	lv_obj_set_style_shadow_width(eye, 0, 0);
	lv_obj_set_style_border_width(eye, 0, 0);
	lv_obj_add_event_cb(eye, password_eye_cb, LV_EVENT_CLICKED, NULL);

	password_eye_icon = lv_image_create(eye);
	lv_obj_add_style(password_eye_icon, &theme_style_icon, 0);
	lv_obj_center(password_eye_icon);
	password_eye_refresh();

	lv_obj_t *note = lv_label_create(login_screen);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, cfg->screen_width - 2 * cfg->padding);
	lv_obj_align(note, LV_ALIGN_TOP_LEFT, cfg->padding, top + 202);
	lv_obj_add_style(note, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note, &font_ui_18, 0);
	lv_label_set_text(note, tr("emby_login_note"));

	login_keyboard =
		keyboard_create(login_screen, cfg->screen_width, 292, server_field, NULL, "ok", login_accept_cb, NULL);
	switcher_attach_back_gesture(login_screen);
}

static void open_login_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(server_field, emby_address());
	lv_textarea_set_text(user_field, emby_display_name());
	lv_textarea_set_text(password_field, "");
	lv_textarea_set_password_mode(password_field, true);
	password_eye_refresh();
	keyboard_reset(login_keyboard);
	focus_login_field(emby_address()[0] ? user_field : server_field);
	switch_screen(login_screen);
}

// ---------------------------------------------------------------------------
// settings page
// ---------------------------------------------------------------------------

static lv_obj_t *settings_server_val;
static lv_obj_t *settings_user_val;
static lv_obj_t *settings_remote_toggle;
static lv_obj_t *settings_remote_status;

static void format_remote_status(char *out, size_t size) {
	embyremote_state_t st = embyremote_state();
	if (st == EMBY_REMOTE_READY) {
		snprintf(out, size, tr("emby_remote_ready"), emby_device_name());
	} else if (st == EMBY_REMOTE_CONNECTING) {
		snprintf(out, size, "%s", tr("emby_remote_connecting"));
	} else {
		snprintf(out, size, "%s", tr("emby_remote_off"));
	}
}

static void refresh_settings(void) {
	if (settings_server_val) {
		lv_label_set_text(settings_server_val, emby_address()[0] ? emby_address() : "-");
	}
	if (settings_user_val) {
		lv_label_set_text(settings_user_val, emby_display_name()[0] ? emby_display_name() : "-");
	}
	if (settings_remote_toggle) {
		if (emby_remote_enabled()) {
			lv_obj_add_state(settings_remote_toggle, LV_STATE_CHECKED);
		} else {
			lv_obj_remove_state(settings_remote_toggle, LV_STATE_CHECKED);
		}
	}
	if (settings_remote_status) {
		char buf[128];
		format_remote_status(buf, sizeof(buf));
		lv_label_set_text(settings_remote_status, buf);
	}
}

static void remote_toggle_cb(lv_event_t *e) {
	(void)e;
	bool on = lv_obj_has_state(settings_remote_toggle, LV_STATE_CHECKED);
	emby_set_remote_enabled(on);
	embyremote_sync();
	refresh_settings();
	rebuild_home();
}

static void clear_cache_cb(lv_event_t *e) {
	(void)e;
	embycache_clear();
	toast_success("emby_cache_cleared");
}

static void do_logout(void *user) {
	(void)user;
	embyremote_shutdown();
	emby_logout();
	embycache_clear();
	rebuild_home();
	switch_screen(emby_screen);
	toast_success("signed_out");
}

static void logout_cb(lv_event_t *e) {
	(void)e;
	char message[160];
	snprintf(message, sizeof(message), tr("sign_out_confirm_note"), emby_display_name());
	confirm_show("emby_sign_out", message, "leave", do_logout, NULL);
}

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	refresh_settings();
	switch_screen(esettings_screen);
}

static void build_settings_page(gui_config_t *cfg) {
	esettings_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(esettings_screen, cfg, "emby_settings");

	settingsrow_add(container, "emby_server", &settings_server_val, open_login_cb, NULL);
	settingsrow_add(container, "emby_username", &settings_user_val, open_login_cb, NULL);
	settingsrow_toggle(container, "emby_play_on_remote", &settings_remote_toggle, remote_toggle_cb);

	settings_remote_status = lv_label_create(container);
	lv_label_set_long_mode(settings_remote_status, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(settings_remote_status, lv_pct(100));
	lv_obj_add_style(settings_remote_status, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(settings_remote_status, &font_ui_18, 0);
	lv_obj_set_style_pad_hor(settings_remote_status, 8, 0);

	settingsrow_action(container, "emby_clear_cache", clear_cache_cb, NULL);
	settingsrow_action(container, "leave", logout_cb, NULL);

	switcher_attach_back_gesture(esettings_screen);
}

// ---------------------------------------------------------------------------
// home page
// ---------------------------------------------------------------------------

static lv_obj_t *home_container;
static lv_obj_t *settings_btn;
static lv_obj_t *search_btn;
static lv_obj_t *home_remote_val;

static void update_corner_buttons(void) {
	bool visible = emby_logged_in();
	if (settings_btn) {
		lv_obj_set_hidden(settings_btn, !visible);
	}
	if (search_btn) {
		lv_obj_set_hidden(search_btn, !visible);
	}
}

static lv_obj_t *corner_button(gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_event_cb_t cb) {
	lv_obj_t *button = lv_btn_create(emby_screen);
	lv_obj_set_size(button, 56, 56);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);
	lv_obj_align(button, LV_ALIGN_TOP_RIGHT, -cfg->padding - slot * (56 + 6), cfg->padding + cfg->top_bar_height);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);

	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
	return button;
}

static void simple_job_cb(lv_event_t *e) {
	job_t job = {0};
	job.kind = (job_kind_t)(intptr_t)lv_event_get_user_data(e);
	run(&job);
}

static void home_remote_row_cb(lv_event_t *e) {
	(void)e;
	emby_set_remote_enabled(!emby_remote_enabled());
	embyremote_sync();
	refresh_settings();
	if (home_remote_val) {
		char buf[128];
		format_remote_status(buf, sizeof(buf));
		lv_label_set_text(home_remote_val, buf);
	}
}

static void open_wifi_settings_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

static bool wifi_is_connected(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

static void rebuild_home(void) {
	home_remote_val = NULL;
	lv_obj_clean(home_container);

	if (!wifi_is_connected()) {
		update_corner_buttons();
		lv_obj_t *note = lv_label_create(home_container);
		lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
		lv_obj_set_width(note, lv_pct(100));
		lv_obj_add_style(note, &theme_style_text, 0);
		lv_obj_set_style_text_font(note, &font_ui_22, 0);
		lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
		lv_obj_set_style_pad_hor(note, 4, 0);
		lv_obj_set_style_pad_top(note, 14, 0);
		lv_label_set_text(note, tr("enable_wi_fi_first"));
		lv_obj_t *row = settingsrow_add(home_container, "wi_fi_settings", NULL, open_wifi_settings_cb, NULL);
		lv_obj_set_style_margin_top(row, 16, 0);
		return;
	}

	if (!emby_logged_in()) {
		update_corner_buttons();
		settingsrow_add(home_container, "sign_in", NULL, open_login_cb, NULL);
		return;
	}

	settingsrow_add(home_container, "emby_recently_added", NULL, simple_job_cb, (void *)(intptr_t)JOB_RECENT_ALBUMS);
	settingsrow_add(home_container, "artists", NULL, simple_job_cb, (void *)(intptr_t)JOB_ARTISTS);
	settingsrow_add(home_container, "albums", NULL, simple_job_cb, (void *)(intptr_t)JOB_ALBUMS);
	settingsrow_add(home_container, "music_genres", NULL, simple_job_cb, (void *)(intptr_t)JOB_GENRES);
	settingsrow_add(home_container, "playlists", NULL, simple_job_cb, (void *)(intptr_t)JOB_PLAYLISTS);
	settingsrow_add(home_container, "emby_shuffle_all", NULL, simple_job_cb, (void *)(intptr_t)JOB_SHUFFLE_ALL);
	settingsrow_add(home_container, "emby_play_on_remote", &home_remote_val, home_remote_row_cb, NULL);
	if (home_remote_val) {
		char buf[128];
		format_remote_status(buf, sizeof(buf));
		lv_label_set_text(home_remote_val, buf);
	}

	update_corner_buttons();
}

bool embypage_open_album(const char *album_id, const char *title) {
	if (!album_id || !album_id[0] || !emby_logged_in()) {
		return false;
	}
	job_t job = {0};
	job.kind = JOB_ALBUM_TRACKS;
	snprintf(job.id_text, sizeof(job.id_text), "%s", album_id);
	snprintf(job.text, sizeof(job.text), "%s", title && title[0] ? title : tr("emby"));
	run(&job);
	return true;
}

static void home_loaded_cb(lv_event_t *e) {
	(void)e;
	const char *sd = storage_sd_root();
	if (sd && sd[0]) {
		embycache_set_root(sd);
		qobuzart_set_root(sd);
	}
	rebuild_home();
}

// ---------------------------------------------------------------------------
// Remote Control ("Play On") GUI pump
// ---------------------------------------------------------------------------

static int unmuted_volume = -1;
static unsigned last_remote_serial;

static void apply_remote_volume(int percent) {
	if (percent < 0) {
		percent = 0;
	} else if (percent > 100) {
		percent = 100;
	}
	set_volume_percent(percent);
	if (percent > 0) {
		unmuted_volume = percent;
	}
	gui_notify_volume(get_volume_percent());
}

static void apply_remote_mute(bool mute) {
	int cur = get_volume_percent();
	if (mute) {
		if (cur > 0) {
			unmuted_volume = cur;
		}
		set_volume_percent(0);
	} else if (cur == 0) {
		int restore = unmuted_volume > 0 ? unmuted_volume : 50;
		set_volume_percent(restore);
	}
	gui_notify_volume(get_volume_percent());
}

static void apply_remote_command(embyremote_cmd_t *cmd) {
	switch (cmd->kind) {
	case EMBY_CMD_PLAY_TRACKS:
		if (cmd->tracks && cmd->track_count > 0) {
			if (strcasecmp(cmd->play_command, "PlayNext") == 0) {
				append_tracks_to_queued(cmd->tracks, cmd->track_count, true);
			} else if (strcasecmp(cmd->play_command, "PlayLast") == 0) {
				append_tracks_to_queued(cmd->tracks, cmd->track_count, false);
			} else {
				embyremote_set_play_session(cmd->play_session_id);
				job_t job = {0};
				job.kind = JOB_REMOTE_PLAY;
				job.remote_tracks = cmd->tracks;
				job.remote_count = cmd->track_count;
				cmd->tracks = NULL;
				cmd->track_count = 0;
				job.shuffle = (strcasecmp(cmd->play_command, "PlayInstantMix") == 0);
				job.index = job.shuffle ? 0 : cmd->start_index;
				job.start_pos_secs = job.shuffle ? 0.0 : cmd->start_pos_secs;
				run(&job);
			}
		}
		break;

	case EMBY_CMD_PAUSE:
		if (audio_get_status() == AUDIO_STATUS_PLAYING) {
			player_key_play_pause();
		}
		break;

	case EMBY_CMD_UNPAUSE:
		if (audio_get_status() != AUDIO_STATUS_PLAYING) {
			player_key_play_pause();
		}
		break;

	case EMBY_CMD_PLAY_PAUSE:
		player_key_play_pause();
		break;

	case EMBY_CMD_STOP:
		device_state_stop();
		player_refresh_now_playing();
		break;

	case EMBY_CMD_NEXT:
		player_key_next();
		break;

	case EMBY_CMD_PREV:
		player_key_prev();
		break;

	case EMBY_CMD_SEEK:
		device_state_seek(cmd->seek_secs);
		break;

	case EMBY_CMD_SET_VOLUME:
		apply_remote_volume(cmd->volume);
		break;

	case EMBY_CMD_VOLUME_UP:
		apply_remote_volume(get_volume_percent() + 5);
		break;

	case EMBY_CMD_VOLUME_DOWN:
		apply_remote_volume(get_volume_percent() - 5);
		break;

	case EMBY_CMD_MUTE:
		apply_remote_mute(true);
		break;

	case EMBY_CMD_UNMUTE:
		apply_remote_mute(false);
		break;

	case EMBY_CMD_TOGGLE_MUTE:
		apply_remote_mute(get_volume_percent() > 0);
		break;

	case EMBY_CMD_SET_REPEAT:
		playlist_set_mode(cmd->repeat_mode);
		player_refresh_now_playing();
		break;

	case EMBY_CMD_SET_SHUFFLE:
		playlist_set_mode(cmd->shuffle ? PLAYBACK_MODE_SHUFFLE : PLAYBACK_MODE_NORMAL);
		player_refresh_now_playing();
		break;

	default:
		break;
	}
}

static void remote_pump_cb(lv_timer_t *timer) {
	(void)timer;

	// Refresh status labels if the remote connection state changed.
	unsigned ser = embyremote_serial();
	if (ser != last_remote_serial) {
		last_remote_serial = ser;
		char buf[128];
		format_remote_status(buf, sizeof(buf));
		if (home_remote_val) {
			lv_label_set_text(home_remote_val, buf);
		}
		if (settings_remote_status) {
			lv_label_set_text(settings_remote_status, buf);
		}
	}

	embyremote_cmd_t cmd;
	while (embyremote_take_command(&cmd)) {
		apply_remote_command(&cmd);
		embyremote_cmd_free(&cmd);
	}

	if (!emby_logged_in()) {
		return;
	}

	device_state_t st;
	device_state_get(&st);

	embyremote_playback_t pb;
	memset(&pb, 0, sizeof(pb));
	if (!st.live && st.current_file[0] && embycache_owns(st.current_file)) {
		embycache_item_id(st.current_file, pb.item_id, sizeof(pb.item_id));
	}
	pb.position_secs = st.progress_current_secs;
	pb.duration_secs = st.progress_total_secs;
	pb.playing = (st.status == AUDIO_STATUS_PLAYING);
	pb.paused = (st.status == AUDIO_STATUS_PAUSED);
	pb.volume = get_volume_percent();
	pb.muted = (pb.volume == 0);
	pb.mode = playlist_get_mode();

	embyremote_publish_playback(&pb);
}

// ---------------------------------------------------------------------------
// initialization
// ---------------------------------------------------------------------------

static void build_list_page(gui_config_t *cfg) {
	list_screen = lv_obj_create(NULL);
	lv_obj_add_event_cb(list_screen, list_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	lv_obj_add_event_cb(list_screen, list_unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	list_container = settingsrow_page(list_screen, cfg, "emby");
	list_title = settingsrow_page_title(list_screen);

	list_empty = lv_label_create(list_screen);
	lv_label_set_text(list_empty, tr("no_results"));
	lv_obj_set_style_text_align(list_empty, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(list_empty, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(list_empty, &font_ui_24, 0);
	lv_obj_align(list_empty, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg) + 100);
	lv_obj_set_hidden(list_empty, true);

	lv_obj_add_event_cb(list_container, list_scrolled_cb, LV_EVENT_SCROLL, NULL);
	switcher_attach_back_gesture(list_screen);
	switcher_set_back_guard(list_screen, list_back_guard);
	switcher_set_back_guard_peek(list_screen, list_back_has_step);
	player_sheet_attach_drag(list_screen, true);
	player_sheet_attach_drag(list_container, true);
}

void embypage_init(gui_config_t *cfg) {
	for (int i = 0; i < QOBUZART_SLOTS; i++) {
		slot_owner[i] = -1;
	}

	emby_screen = lv_obj_create(NULL);
	home_container = settingsrow_page(emby_screen, cfg, "emby");

	settingsrow_title_corner_slots(settingsrow_page_title(emby_screen), cfg, 2);
	settings_btn = corner_button(cfg, 0, &icon_music_settings, open_settings_cb);
	search_btn = corner_button(cfg, 1, &icon_search, open_search_cb);

	build_list_page(cfg);
	build_search_page(cfg);
	build_settings_page(cfg);
	build_login_page(cfg);
	build_busy_layer();

	embycache_set_slow_start_cb(on_slow_start);
	device_state_add_prepare_cb(emby_prepare_track);

	lv_timer_create(queue_watch_cb, 1000, NULL);
	lv_timer_create(remote_pump_cb, 250, NULL);

	art_timer = lv_timer_create(art_poll_cb, 120, NULL);
	lv_timer_pause(art_timer);
	art_drop_timer = lv_timer_create(art_drop_cb, ART_DROP_DELAY_MS, NULL);
	lv_timer_pause(art_drop_timer);

	const char *sd = storage_sd_root();
	if (sd && sd[0]) {
		embycache_set_root(sd);
		qobuzart_set_root(sd);
	}
	rebuild_home();

	lv_obj_add_event_cb(emby_screen, home_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(emby_screen);
	player_sheet_attach_drag(emby_screen, true);
	player_sheet_attach_drag(home_container, true);
}
