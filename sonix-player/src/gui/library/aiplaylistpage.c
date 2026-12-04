#include "aiplaylistpage.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/library/medialist.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/settings/aiplaylistsettings.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/system/core/lang.h"
#include "src/system/core/utils.h"
#include "src/system/library/aiplaylist.h"
#include "src/system/library/library.h"
#include "src/system/net/wifi.h"

lv_obj_t *aiplaylistpage_screen;

#define MODE_DURATION 0
#define MODE_TRACKS 1

static const int DURATION_OPTIONS[4] = {30, 45, 60, 90};
static const char *const DURATION_LABELS[4] = {"30 min", "45 min", "60 min", "90 min"};
static const int TRACK_OPTIONS[4] = {10, 15, 25, 40};
static const char *const TRACK_LABELS[4] = {"10", "15", "25", "40"};

static lv_obj_t *prompt_value;
static lv_obj_t *mode_duration_pill;
static lv_obj_t *mode_tracks_pill;
static lv_obj_t *duration_card;
static lv_obj_t *duration_pills[4];
static lv_obj_t *tracks_card;
static lv_obj_t *tracks_pills[4];
static lv_obj_t *generate_btn;
static lv_obj_t *remote_list_box;
static lv_obj_t *remote_status_label;

static lv_obj_t *prompt_screen;
static lv_obj_t *prompt_field;
static keyboard_t *prompt_keyboard;

static char current_prompt[AIPLAYLIST_DESC_MAX];
static int length_mode = MODE_DURATION;
static int selected_duration = 30;
static int selected_tracks = 15;

static aiplaylist_remote_t remote_items[AIPLAYLIST_REMOTE_MAX];
static int remote_count;

static pthread_mutex_t job_lock = PTHREAD_MUTEX_INITIALIZER;
static bool job_busy;

static bool network_ready(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t st;
	wifi_get_status(&st);
	return st.state == WIFI_STATE_CONNECTED && st.ip[0] != '\0';
#endif
}

static bool begin_job(void) {
	pthread_mutex_lock(&job_lock);
	if (job_busy) {
		pthread_mutex_unlock(&job_lock);
		return false;
	}
	job_busy = true;
	pthread_mutex_unlock(&job_lock);
	return true;
}

static void end_job(void) {
	pthread_mutex_lock(&job_lock);
	job_busy = false;
	pthread_mutex_unlock(&job_lock);
}

static void refresh_pills(void) {
	settingsrow_pill_active(mode_duration_pill, length_mode == MODE_DURATION);
	settingsrow_pill_active(mode_tracks_pill, length_mode == MODE_TRACKS);

	lv_obj_set_hidden(duration_card, length_mode != MODE_DURATION);
	lv_obj_set_hidden(tracks_card, length_mode != MODE_TRACKS);

	for (int i = 0; i < 4; i++) {
		settingsrow_pill_active(duration_pills[i], selected_duration == DURATION_OPTIONS[i]);
		settingsrow_pill_active(tracks_pills[i], selected_tracks == TRACK_OPTIONS[i]);
	}

	if (generate_btn) {
		lv_obj_set_style_bg_color(generate_btn, theme()->accent, 0);
	}
}

static void refresh_prompt_label(void) {
	lv_label_set_text(prompt_value, current_prompt[0] ? current_prompt : tr("aiplaylist_prompt_placeholder"));
}

// ---------------------------------------------------------------------------
// Remote server playlist list & download
// ---------------------------------------------------------------------------

typedef struct {
	int playlist_id;
	bool ok;
	int matched;
	char saved_name[AIPLAYLIST_NAME_MAX + 1];
	char error[AIPLAYLIST_ERR_MAX];
} download_job_t;

static void download_done_cb(void *arg) {
	download_job_t *j = arg;
	end_job();
	toast_busy_end();

	if (j->ok) {
		toast_success("aiplaylist_downloaded");
		medialist_open(j->saved_name, LIBRARY_LIST_PLAYLIST, LIBRARY_FILTER_NONE, j->saved_name);
	} else {
		toast_error(j->error[0] ? j->error : "aiplaylist_not_configured");
	}
	free(j);
}

static void *download_worker(void *arg) {
	download_job_t *j = arg;
	thread_be_low_priority("aipl_dl");
	j->ok = aiplaylist_download_remote(j->playlist_id, j->saved_name, sizeof(j->saved_name), &j->matched, j->error,
									   sizeof(j->error));
	gui_post(download_done_cb, j);
	return NULL;
}

static void remote_row_cb(lv_event_t *e) {
	if (player_sheet_drag_active() || switcher_back_drag_active()) {
		return;
	}
	int playlist_id = (int)(intptr_t)lv_event_get_user_data(e);
	if (playlist_id <= 0) {
		return;
	}
	if (!network_ready()) {
		toast_error("enable_wi_fi_first");
		return;
	}
	if (!library_is_open() || library_track_count() <= 0) {
		toast_error("aiplaylist_scan_first");
		return;
	}
	if (!begin_job()) {
		return;
	}

	download_job_t *j = calloc(1, sizeof(*j));
	if (!j) {
		end_job();
		return;
	}
	j->playlist_id = playlist_id;
	toast_busy("aiplaylist_downloading");

	pthread_t th;
	if (pthread_create(&th, NULL, download_worker, j) != 0) {
		free(j);
		end_job();
		toast_busy_end();
		return;
	}
	pthread_detach(th);
}

static void render_remote_list(const char *status_msg) {
	lv_obj_clean(remote_list_box);

	if (status_msg && status_msg[0]) {
		lv_label_set_text(remote_status_label, status_msg);
		lv_obj_set_hidden(remote_status_label, false);
	} else if (remote_count == 0) {
		lv_label_set_text(remote_status_label, tr("aiplaylist_server_empty"));
		lv_obj_set_hidden(remote_status_label, false);
	} else {
		lv_obj_set_hidden(remote_status_label, true);
	}

	for (int i = 0; i < remote_count; i++) {
		const aiplaylist_remote_t *item = &remote_items[i];

		lv_obj_t *row = lv_btn_create(remote_list_box);
		lv_obj_set_size(row, lv_pct(100), 86);
		lv_obj_add_style(row, &theme_style_card, 0);
		lv_obj_add_style(row, &theme_style_card_pressed, LV_STATE_PRESSED);
		lv_obj_set_style_radius(row, 12, 0);
		lv_obj_set_style_border_width(row, 0, 0);
		lv_obj_set_style_shadow_width(row, 0, 0);
		lv_obj_set_style_pad_hor(row, 16, 0);
		lv_obj_set_style_pad_column(row, 12, 0);
		lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
		lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
		lv_obj_set_event_bubble(row, true);
		lv_obj_add_event_cb(row, remote_row_cb, LV_EVENT_CLICKED, (void *)(intptr_t)item->id);

		lv_obj_t *text_col = lv_obj_create(row);
		lv_obj_set_flex_grow(text_col, 1);
		lv_obj_set_height(text_col, LV_SIZE_CONTENT);
		lv_obj_set_style_bg_opa(text_col, 0, 0);
		lv_obj_set_style_border_width(text_col, 0, 0);
		lv_obj_set_style_pad_all(text_col, 0, 0);
		lv_obj_set_style_pad_row(text_col, 4, 0);
		lv_obj_set_scrollable(text_col, false);
		lv_obj_set_flex_flow(text_col, LV_FLEX_FLOW_COLUMN);
		lv_obj_set_clickable(text_col, false);

		lv_obj_t *name_lbl = lv_label_create(text_col);
		lv_label_set_text(name_lbl, item->name);
		lv_label_set_long_mode(name_lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_width(name_lbl, lv_pct(100));
		lv_obj_add_style(name_lbl, &theme_style_text, 0);
		lv_obj_set_style_text_font(name_lbl, &font_ui_24, 0);

		char sub[64];
		int mins = (item->duration_seconds + 30) / 60;
		if (mins > 0) {
			char tracks_part[32];
			snprintf(tracks_part, sizeof(tracks_part),
					 tr(item->track_count == 1 ? "playlist_track_2" : "playlist_tracks"), item->track_count);
			snprintf(sub, sizeof(sub), "%s · %d min", tracks_part, mins);
		} else {
			snprintf(sub, sizeof(sub), tr(item->track_count == 1 ? "playlist_track_2" : "playlist_tracks"),
					 item->track_count);
		}

		lv_obj_t *sub_lbl = lv_label_create(text_col);
		lv_label_set_text(sub_lbl, sub);
		lv_label_set_long_mode(sub_lbl, LV_LABEL_LONG_DOT);
		lv_obj_set_width(sub_lbl, lv_pct(100));
		lv_obj_add_style(sub_lbl, &theme_style_text_dim, 0);
		lv_obj_set_style_text_font(sub_lbl, &font_ui_18, 0);

		lv_obj_t *dl_icon = lv_image_create(row);
		lv_image_set_src(dl_icon, &icon_download);
		lv_obj_add_style(dl_icon, &theme_style_icon, 0);
		lv_obj_set_style_image_recolor(dl_icon, theme()->accent, 0);
		lv_obj_set_style_image_recolor_opa(dl_icon, LV_OPA_COVER, 0);
	}
}

typedef struct {
	int count;
	aiplaylist_remote_t items[AIPLAYLIST_REMOTE_MAX];
	char error[AIPLAYLIST_ERR_MAX];
	bool silent;
} list_job_t;

static void list_done_cb(void *arg) {
	list_job_t *j = arg;
	end_job();
	if (!j->silent) {
		toast_busy_end();
	}

	if (j->count >= 0) {
		remote_count = j->count;
		memcpy(remote_items, j->items, (size_t)j->count * sizeof(remote_items[0]));
		render_remote_list(NULL);
	} else {
		remote_count = 0;
		render_remote_list(j->error[0] ? j->error : tr("aiplaylist_server_empty"));
		if (!j->silent && j->error[0]) {
			toast_error(j->error);
		}
	}
	free(j);
}

static void *list_worker(void *arg) {
	list_job_t *j = arg;
	thread_be_low_priority("aipl_list");
	j->count = aiplaylist_list_remote(j->items, AIPLAYLIST_REMOTE_MAX, j->error, sizeof(j->error));
	gui_post(list_done_cb, j);
	return NULL;
}

static void start_refresh_remote(bool silent) {
	if (!aiplaylist_is_configured()) {
		remote_count = 0;
		render_remote_list(tr("aiplaylist_configure_first"));
		return;
	}
	if (!network_ready()) {
		if (!silent) {
			toast_error("enable_wi_fi_first");
		} else {
			remote_count = 0;
			render_remote_list(tr("enable_wi_fi_first"));
		}
		return;
	}
	if (!begin_job()) {
		return;
	}

	list_job_t *j = calloc(1, sizeof(*j));
	if (!j) {
		end_job();
		return;
	}
	j->silent = silent;
	if (!silent) {
		toast_busy("aiplaylist_loading_list");
	} else {
		render_remote_list(tr("aiplaylist_loading_list"));
	}

	pthread_t th;
	if (pthread_create(&th, NULL, list_worker, j) != 0) {
		free(j);
		end_job();
		if (!silent) {
			toast_busy_end();
		}
		return;
	}
	pthread_detach(th);
}

// ---------------------------------------------------------------------------
// Generate new AI playlist
// ---------------------------------------------------------------------------

typedef struct {
	char prompt[AIPLAYLIST_DESC_MAX];
	int song_count;
	int target_minutes;
	bool ok;
	int matched;
	char saved_name[AIPLAYLIST_NAME_MAX + 1];
	char error[AIPLAYLIST_ERR_MAX];
} gen_job_t;

static void generate_done_cb(void *arg) {
	gen_job_t *j = arg;
	end_job();
	toast_busy_end();

	if (j->ok) {
		toast_success("aiplaylist_downloaded");
		medialist_open(j->saved_name, LIBRARY_LIST_PLAYLIST, LIBRARY_FILTER_NONE, j->saved_name);
	} else {
		toast_error(j->error[0] ? j->error : "aiplaylist_not_configured");
	}
	free(j);
}

static void *generate_worker(void *arg) {
	gen_job_t *j = arg;
	thread_be_low_priority("aipl_gen");
	j->ok = aiplaylist_generate(j->prompt, NULL, j->song_count, j->target_minutes, j->saved_name, sizeof(j->saved_name),
								&j->matched, j->error, sizeof(j->error));
	gui_post(generate_done_cb, j);
	return NULL;
}

static void generate_btn_cb(lv_event_t *e) {
	(void)e;
	if (!aiplaylist_is_configured()) {
		toast_error("aiplaylist_configure_first");
		switch_screen(aiplaylistsettings_screen());
		return;
	}
	if (!current_prompt[0]) {
		toast_error("aiplaylist_prompt_required");
		return;
	}
	if (!network_ready()) {
		toast_error("enable_wi_fi_first");
		return;
	}
	if (!library_is_open() || library_track_count() <= 0) {
		toast_error("aiplaylist_scan_first");
		return;
	}
	if (!begin_job()) {
		return;
	}

	gen_job_t *j = calloc(1, sizeof(*j));
	if (!j) {
		end_job();
		return;
	}
	snprintf(j->prompt, sizeof(j->prompt), "%s", current_prompt);
	if (length_mode == MODE_TRACKS) {
		j->song_count = selected_tracks;
	} else {
		j->target_minutes = selected_duration;
	}

	toast_busy("aiplaylist_generating");
	pthread_t th;
	if (pthread_create(&th, NULL, generate_worker, j) != 0) {
		free(j);
		end_job();
		toast_busy_end();
		return;
	}
	pthread_detach(th);
}

// ---------------------------------------------------------------------------
// Sync button (top right corner)
// ---------------------------------------------------------------------------

typedef struct {
	bool ok;
	int synced;
	int newly_added;
	char error[AIPLAYLIST_ERR_MAX];
} sync_job_t;

static void sync_done_cb(void *arg) {
	sync_job_t *j = arg;
	end_job();
	toast_busy_end();

	if (j->ok) {
		toast_success("aiplaylist_sync_done");
		start_refresh_remote(true);
	} else {
		toast_error(j->error[0] ? j->error : "aiplaylist_not_configured");
	}
	free(j);
}

static void *sync_worker(void *arg) {
	sync_job_t *j = arg;
	thread_be_low_priority("aipl_sync");
	j->ok = aiplaylist_sync(&j->synced, &j->newly_added, j->error, sizeof(j->error));
	gui_post(sync_done_cb, j);
	return NULL;
}

static void sync_corner_cb(lv_event_t *e) {
	(void)e;
	if (!aiplaylist_is_configured()) {
		toast_error("aiplaylist_configure_first");
		switch_screen(aiplaylistsettings_screen());
		return;
	}
	if (!network_ready()) {
		toast_error("enable_wi_fi_first");
		return;
	}
	if (!library_is_open() || library_track_count() <= 0) {
		toast_error("aiplaylist_scan_first");
		return;
	}
	if (!begin_job()) {
		return;
	}

	sync_job_t *j = calloc(1, sizeof(*j));
	if (!j) {
		end_job();
		return;
	}
	toast_busy("aiplaylist_syncing");
	pthread_t th;
	if (pthread_create(&th, NULL, sync_worker, j) != 0) {
		free(j);
		end_job();
		toast_busy_end();
		return;
	}
	pthread_detach(th);
}

static void settings_corner_cb(lv_event_t *e) {
	(void)e;
	switch_screen(aiplaylistsettings_screen());
}

static void refresh_row_cb(lv_event_t *e) {
	(void)e;
	start_refresh_remote(false);
}

// ---------------------------------------------------------------------------
// Prompt keyboard screen & pills
// ---------------------------------------------------------------------------

static void prompt_row_cb(lv_event_t *e) {
	(void)e;
	lv_textarea_set_text(prompt_field, current_prompt);
	keyboard_reset(prompt_keyboard);
	keyboard_set_field(prompt_keyboard, prompt_field);
	lv_obj_add_state(prompt_field, LV_STATE_FOCUSED);
	keyboard_show_caret(prompt_field, true);
	switch_screen(prompt_screen);
}

static void prompt_focus_cb(lv_event_t *e) {
	(void)e;
	keyboard_set_field(prompt_keyboard, prompt_field);
	lv_obj_add_state(prompt_field, LV_STATE_FOCUSED);
	keyboard_show_caret(prompt_field, true);
}

static void prompt_accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(prompt_field);
	snprintf(current_prompt, sizeof(current_prompt), "%s", text ? text : "");
	refresh_prompt_label();
	back_btn_cb(NULL);
}

static void mode_pick_cb(lv_event_t *e) {
	length_mode = (int)(intptr_t)lv_event_get_user_data(e);
	refresh_pills();
}

static void duration_pick_cb(lv_event_t *e) {
	selected_duration = (int)(intptr_t)lv_event_get_user_data(e);
	refresh_pills();
}

static void tracks_pick_cb(lv_event_t *e) {
	selected_tracks = (int)(intptr_t)lv_event_get_user_data(e);
	refresh_pills();
}

static void screen_loaded_cb(lv_event_t *e) {
	(void)e;
	refresh_prompt_label();
	refresh_pills();
	start_refresh_remote(true);
}

void aiplaylistpage_open(void) {
	if (!aiplaylist_is_configured()) {
		toast_error("aiplaylist_configure_first");
		switch_screen(aiplaylistsettings_screen());
		return;
	}
	switch_screen(aiplaylistpage_screen);
}

static lv_obj_t *make_corner_btn(lv_obj_t *screen, gui_config_t *cfg, int slot_from_right,
								 const lv_image_dsc_t *icon, lv_event_cb_t cb) {
	lv_obj_t *btn = lv_btn_create(screen);
	lv_obj_set_size(btn, 56, 56);
	lv_obj_align(btn, LV_ALIGN_TOP_RIGHT, -(cfg->padding + slot_from_right * 60), cfg->padding + cfg->top_bar_height);
	lv_obj_set_style_bg_opa(btn, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(btn, 0, 0);
	lv_obj_set_style_shadow_width(btn, 0, 0);
	lv_obj_set_style_pad_all(btn, 0, 0);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *img = lv_image_create(btn);
	lv_image_set_src(img, icon);
	lv_obj_add_style(img, &theme_style_icon, 0);
	lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
	lv_obj_center(img);
	return btn;
}

void aiplaylistpage_init(gui_config_t *cfg) {
	aiplaylistpage_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(aiplaylistpage_screen, cfg, "aiplaylist_page_title");
	settingsrow_title_corner_slots(settingsrow_page_title(aiplaylistpage_screen), cfg, 2);

	make_corner_btn(aiplaylistpage_screen, cfg, 0, &icon_music_settings, settings_corner_cb);
	make_corner_btn(aiplaylistpage_screen, cfg, 1, &icon_autoeq_update, sync_corner_cb);

	// Section 1: Create AI playlist
	settingsrow_heading(container, "aiplaylist_section_create");
	settingsrow_add(container, "aiplaylist_prompt", &prompt_value, prompt_row_cb, NULL);
	lv_label_set_long_mode(prompt_value, LV_LABEL_LONG_DOT);
	lv_obj_set_style_max_width(prompt_value, lv_pct(58), 0);
	lv_obj_set_height(prompt_value, lv_font_get_line_height(&font_ui_24));

	lv_obj_t *mode_pills;
	settingsrow_pills(container, "aiplaylist_length_by", &mode_pills);
	mode_duration_pill = settingsrow_pill(mode_pills, "aiplaylist_mode_duration", MODE_DURATION, mode_pick_cb);
	mode_tracks_pill = settingsrow_pill(mode_pills, "aiplaylist_mode_tracks", MODE_TRACKS, mode_pick_cb);

	lv_obj_t *dur_pills;
	duration_card = settingsrow_pills(container, "aiplaylist_target_duration", &dur_pills);
	for (int i = 0; i < 4; i++) {
		duration_pills[i] = settingsrow_pill_text(dur_pills, DURATION_LABELS[i], DURATION_OPTIONS[i], duration_pick_cb);
	}

	lv_obj_t *trk_pills;
	tracks_card = settingsrow_pills(container, "aiplaylist_track_count", &trk_pills);
	for (int i = 0; i < 4; i++) {
		tracks_pills[i] = settingsrow_pill_text(trk_pills, TRACK_LABELS[i], TRACK_OPTIONS[i], tracks_pick_cb);
	}

	generate_btn = lv_btn_create(container);
	lv_obj_set_size(generate_btn, lv_pct(100), 62);
	lv_obj_set_style_bg_color(generate_btn, theme()->accent, 0);
	lv_obj_set_style_border_width(generate_btn, 0, 0);
	lv_obj_set_style_shadow_width(generate_btn, 0, 0);
	lv_obj_set_style_radius(generate_btn, 12, 0);
	lv_obj_add_event_cb(generate_btn, generate_btn_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *gen_label = lv_label_create(generate_btn);
	lv_label_set_text(gen_label, tr("aiplaylist_generate"));
	lv_obj_set_style_text_font(gen_label, &font_ui_24, 0);
	lv_obj_set_style_text_color(gen_label, lv_color_white(), 0);
	lv_obj_center(gen_label);

	// Section 2: Server playlists (download playlists saved on AI Playlist Server)
	settingsrow_heading(container, "aiplaylist_section_server");
	settingsrow_action(container, "aiplaylist_refresh", refresh_row_cb, NULL);

	remote_status_label = lv_label_create(container);
	lv_label_set_long_mode(remote_status_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(remote_status_label, lv_pct(100));
	lv_obj_add_style(remote_status_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(remote_status_label, &font_ui_22, 0);
	lv_label_set_text(remote_status_label, tr("aiplaylist_server_empty"));

	remote_list_box = lv_obj_create(container);
	lv_obj_set_width(remote_list_box, lv_pct(100));
	lv_obj_set_height(remote_list_box, LV_SIZE_CONTENT);
	lv_obj_set_style_bg_opa(remote_list_box, 0, 0);
	lv_obj_set_style_border_width(remote_list_box, 0, 0);
	lv_obj_set_style_pad_all(remote_list_box, 0, 0);
	lv_obj_set_style_pad_gap(remote_list_box, 8, 0);
	lv_obj_set_scrollable(remote_list_box, false);
	lv_obj_set_flex_flow(remote_list_box, LV_FLEX_FLOW_COLUMN);

	theme_register_refresh(refresh_pills);
	lv_obj_add_event_cb(aiplaylistpage_screen, screen_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(aiplaylistpage_screen);
	player_sheet_attach_drag(aiplaylistpage_screen, true);

	// Prompt input screen
	prompt_screen = lv_obj_create(NULL);
	lv_obj_add_style(prompt_screen, &theme_style_screen, 0);
	settingsrow_title(prompt_screen, cfg, "aiplaylist_enter_prompt");
	int top = settingsrow_content_top(cfg);

	prompt_field = lv_textarea_create(prompt_screen);
	lv_textarea_set_one_line(prompt_field, true);
	lv_textarea_set_max_length(prompt_field, AIPLAYLIST_DESC_MAX - 1);
	lv_textarea_set_placeholder_text(prompt_field, tr("aiplaylist_prompt_placeholder"));
	lv_obj_set_size(prompt_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(prompt_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(prompt_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(prompt_field, &theme_style_card, 0);
	lv_obj_set_style_radius(prompt_field, 12, 0);
	lv_obj_set_style_border_width(prompt_field, 0, 0);
	lv_obj_set_style_shadow_width(prompt_field, 0, 0);
	lv_obj_set_style_pad_all(prompt_field, 14, 0);
	lv_obj_set_style_text_font(prompt_field, &font_ui_24, 0);
	keyboard_style_caret(prompt_field);
	lv_obj_add_event_cb(prompt_field, prompt_focus_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *hint = lv_label_create(prompt_screen);
	lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(hint, cfg->screen_width - 2 * cfg->padding);
	lv_obj_align(hint, LV_ALIGN_TOP_LEFT, cfg->padding, top + 78);
	lv_obj_add_style(hint, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(hint, &font_ui_18, 0);
	lv_label_set_text(hint, tr("aiplaylist_prompt_hint"));

	prompt_keyboard =
		keyboard_create(prompt_screen, cfg->screen_width, 316, prompt_field, NULL, "ok", prompt_accept_cb, NULL);
	switcher_attach_back_gesture(prompt_screen);

	refresh_prompt_label();
	refresh_pills();
}
