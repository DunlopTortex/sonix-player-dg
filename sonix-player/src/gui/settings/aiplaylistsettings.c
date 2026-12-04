#include "aiplaylistsettings.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/library/aiplaylistpage.h"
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

typedef enum {
	EDIT_SERVER_URL = 0,
	EDIT_DEVICE_ID,
	EDIT_ACCESS_KEY,
} edit_field_kind_t;

static lv_obj_t *page_screen;
static lv_obj_t *url_value;
static lv_obj_t *device_id_value;
static lv_obj_t *access_key_value;
static lv_obj_t *status_value;
static lv_obj_t *note_label;

static lv_obj_t *edit_screen;
static lv_obj_t *edit_title;
static lv_obj_t *edit_field;
static keyboard_t *edit_keyboard;
static edit_field_kind_t edit_kind;

static pthread_mutex_t sync_lock = PTHREAD_MUTEX_INITIALIZER;
static bool sync_running;

lv_obj_t *aiplaylistsettings_screen(void) { return page_screen; }

static bool network_ready(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t st;
	wifi_get_status(&st);
	return st.state == WIFI_STATE_CONNECTED && st.ip[0] != '\0';
#endif
}

static void refresh(void) {
	char url[AIPLAYLIST_URL_MAX];
	char dev_id[AIPLAYLIST_DEVICE_ID_MAX];
	char key[AIPLAYLIST_ACCESS_KEY_MAX];
	aiplaylist_get_server_url(url, sizeof(url));
	aiplaylist_get_device_id(dev_id, sizeof(dev_id));
	aiplaylist_get_access_key(key, sizeof(key));

	lv_label_set_text(url_value, url[0] ? url : tr("aiplaylist_not_configured"));
	lv_label_set_text(device_id_value, dev_id);
	lv_label_set_text(access_key_value, key[0] ? tr("aiplaylist_key_set") : tr("aiplaylist_key_none"));

	aiplaylist_status_t st;
	aiplaylist_get_status(&st);
	if (!st.configured) {
		lv_label_set_text(status_value, tr("aiplaylist_not_configured"));
	} else if (st.last_error[0]) {
		lv_label_set_text(status_value, st.last_error);
	} else if (st.last_sync_time > 0) {
		lv_label_set_text_fmt(status_value, tr("aiplaylist_synced_count"), st.last_sync_count);
	} else {
		lv_label_set_text(status_value, tr("aiplaylist_ready"));
	}

	lv_label_set_text(note_label, tr("aiplaylist_settings_note"));
}

static void open_editor(edit_field_kind_t kind) {
	edit_kind = kind;
	char buf[AIPLAYLIST_URL_MAX];
	buf[0] = '\0';

	switch (kind) {
	case EDIT_SERVER_URL:
		lv_label_set_text(edit_title, tr("aiplaylist_enter_url"));
		lv_textarea_set_placeholder_text(edit_field, tr("aiplaylist_url_placeholder"));
		aiplaylist_get_server_url(buf, sizeof(buf));
		break;
	case EDIT_DEVICE_ID:
		lv_label_set_text(edit_title, tr("aiplaylist_enter_device_id"));
		lv_textarea_set_placeholder_text(edit_field, tr("aiplaylist_device_id_placeholder"));
		aiplaylist_get_device_id(buf, sizeof(buf));
		break;
	case EDIT_ACCESS_KEY:
		lv_label_set_text(edit_title, tr("aiplaylist_enter_access_key"));
		lv_textarea_set_placeholder_text(edit_field, tr("aiplaylist_access_key_placeholder"));
		aiplaylist_get_access_key(buf, sizeof(buf));
		break;
	}

	lv_textarea_set_text(edit_field, buf);
	keyboard_reset(edit_keyboard);
	keyboard_set_field(edit_keyboard, edit_field);
	lv_obj_add_state(edit_field, LV_STATE_FOCUSED);
	keyboard_show_caret(edit_field, true);
	switch_screen(edit_screen);
}

static void url_row_cb(lv_event_t *e) {
	(void)e;
	open_editor(EDIT_SERVER_URL);
}

static void device_id_row_cb(lv_event_t *e) {
	(void)e;
	open_editor(EDIT_DEVICE_ID);
}

static void access_key_row_cb(lv_event_t *e) {
	(void)e;
	open_editor(EDIT_ACCESS_KEY);
}

static void open_playlists_cb(lv_event_t *e) {
	(void)e;
	aiplaylistpage_open();
}

typedef struct {
	bool ok;
	int synced;
	int newly_added;
	char error[AIPLAYLIST_ERR_MAX];
} sync_result_t;

static void sync_done_cb(void *arg) {
	sync_result_t *res = arg;
	pthread_mutex_lock(&sync_lock);
	sync_running = false;
	pthread_mutex_unlock(&sync_lock);

	toast_busy_end();
	if (res->ok) {
		toast_success("aiplaylist_sync_done");
	} else {
		toast_error(res->error[0] ? res->error : "aiplaylist_not_configured");
	}
	refresh();
	free(res);
}

static void *sync_worker(void *arg) {
	(void)arg;
	thread_be_low_priority("aipl_sync");

	sync_result_t *res = calloc(1, sizeof(*res));
	if (!res) {
		pthread_mutex_lock(&sync_lock);
		sync_running = false;
		pthread_mutex_unlock(&sync_lock);
		return NULL;
	}
	res->ok = aiplaylist_sync(&res->synced, &res->newly_added, res->error, sizeof(res->error));
	gui_post(sync_done_cb, res);
	return NULL;
}

static void sync_now_cb(lv_event_t *e) {
	(void)e;
	if (!aiplaylist_is_configured()) {
		toast_error("aiplaylist_configure_first");
		open_editor(EDIT_SERVER_URL);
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

	pthread_mutex_lock(&sync_lock);
	if (sync_running) {
		pthread_mutex_unlock(&sync_lock);
		return;
	}
	sync_running = true;
	pthread_mutex_unlock(&sync_lock);

	toast_busy("aiplaylist_syncing");
	pthread_t th;
	if (pthread_create(&th, NULL, sync_worker, NULL) != 0) {
		pthread_mutex_lock(&sync_lock);
		sync_running = false;
		pthread_mutex_unlock(&sync_lock);
		toast_busy_end();
		return;
	}
	pthread_detach(th);
}

static void field_focus_cb(lv_event_t *e) {
	(void)e;
	keyboard_set_field(edit_keyboard, edit_field);
	lv_obj_add_state(edit_field, LV_STATE_FOCUSED);
	keyboard_show_caret(edit_field, true);
}

static void edit_accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(edit_field);
	switch (edit_kind) {
	case EDIT_SERVER_URL:
		aiplaylist_set_server_url(text);
		break;
	case EDIT_DEVICE_ID:
		aiplaylist_set_device_id(text);
		break;
	case EDIT_ACCESS_KEY:
		aiplaylist_set_access_key(text);
		break;
	}
	back_btn_cb(NULL);
	toast_success("aiplaylist_saved");
	refresh();
}

static void loaded_cb(lv_event_t *e) {
	(void)e;
	refresh();
}

void aiplaylistsettings_init(gui_config_t *cfg) {
	page_screen = lv_obj_create(NULL);
	lv_obj_t *container = settingsrow_page(page_screen, cfg, "aiplaylist_title");

	settingsrow_add(container, "aiplaylist_server_url", &url_value, url_row_cb, NULL);
	settingsrow_add(container, "aiplaylist_device_id", &device_id_value, device_id_row_cb, NULL);
	settingsrow_add(container, "aiplaylist_access_key", &access_key_value, access_key_row_cb, NULL);
	settingsrow_action(container, "aiplaylist_sync_now", sync_now_cb, NULL);
	settingsrow_action(container, "aiplaylist_open_playlists", open_playlists_cb, NULL);
	settingsrow_add(container, "aiplaylist_status", &status_value, NULL, NULL);

	lv_obj_t *values[] = {url_value, device_id_value, access_key_value, status_value};
	for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); i++) {
		lv_label_set_long_mode(values[i], LV_LABEL_LONG_DOT);
		lv_obj_set_style_max_width(values[i], lv_pct(60), 0);
		lv_obj_set_height(values[i], lv_font_get_line_height(&font_ui_24));
	}

	note_label = lv_label_create(container);
	lv_label_set_long_mode(note_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note_label, lv_pct(100));
	lv_obj_add_style(note_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(note_label, &font_ui_22, 0);
	lv_label_set_text(note_label, tr("aiplaylist_settings_note"));

	lv_obj_add_event_cb(page_screen, loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(page_screen);

	// Text entry screen (shared for Server URL, Device ID, and Access Key)
	edit_screen = lv_obj_create(NULL);
	lv_obj_add_style(edit_screen, &theme_style_screen, 0);
	edit_title = settingsrow_title(edit_screen, cfg, "aiplaylist_enter_url");
	int top = settingsrow_content_top(cfg);

	edit_field = lv_textarea_create(edit_screen);
	lv_textarea_set_one_line(edit_field, true);
	lv_textarea_set_max_length(edit_field, AIPLAYLIST_URL_MAX - 1);
	lv_obj_set_size(edit_field, cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(edit_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(edit_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(edit_field, &theme_style_card, 0);
	lv_obj_set_style_radius(edit_field, 12, 0);
	lv_obj_set_style_border_width(edit_field, 0, 0);
	lv_obj_set_style_shadow_width(edit_field, 0, 0);
	lv_obj_set_style_pad_all(edit_field, 14, 0);
	lv_obj_set_style_text_font(edit_field, &font_ui_24, 0);
	keyboard_style_caret(edit_field);
	lv_obj_add_event_cb(edit_field, field_focus_cb, LV_EVENT_CLICKED, NULL);

	edit_keyboard = keyboard_create(edit_screen, cfg->screen_width, 316, edit_field, NULL, "ok", edit_accept_cb, NULL);
	switcher_attach_back_gesture(edit_screen);

	refresh();
}
