#include "plexpage.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "src/gui/fonts/fonts.h"
#include "src/gui/nowplaying/player.h"
#include "src/gui/shell/confirm.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/shell/toast.h"
#include "src/gui/streaming/plexcontroller.h"
#include "src/gui/streaming/plexlist.h"
#include "src/gui/streaming/plexlogin.h"
#include "src/gui/streaming/plexplay.h"
#include "src/gui/streaming/plexsearch.h"
#include "src/gui/streaming/plexwork.h"
#include "src/gui/streaming/qobuzart.h"
#include "src/gui/wireless/wifisettings.h"
#include "src/system/core/lang.h"
#include "src/system/device/system.h"
#include "src/system/net/wifi.h"
#include "src/system/streaming/plex.h"
#include "src/system/streaming/plexcache.h"
#include "src/system/streaming/plexlibrary.h"
#include "src/system/streaming/plexremote.h"

#define LIBRARIES_MAX 16
#define CORNER_BUTTON_PX 56
#define REMOTE_STATUS_MS 1000

lv_obj_t *plex_screen;

static lv_obj_t *home_container;
static lv_obj_t *settings_btn;
static lv_obj_t *search_btn;

static void rebuild_home(void);

// ---------------------------------------------------------------------------
// settings: server, library, sign out
// ---------------------------------------------------------------------------

typedef struct {
	unsigned serial;
	int server_count;
	int library_count;
	plex_server_t servers[PLEX_SERVERS_MAX];
	plex_item_t libraries[LIBRARIES_MAX];
	char error[256];
} choices_t;

static lv_obj_t *settings_screen;
static lv_obj_t *settings_container;
static lv_obj_t *remote_switch;
static lv_obj_t *remote_label;
static choices_t *choices;
static unsigned choices_serial;

static void load_choices(void);

static void do_logout(void *user) {
	(void)user;
	plexplay_reset();
	plexcache_clear();
	plex_logout();
	plexremote_sync();
	rebuild_home();
	switch_screen_return_to(plex_screen);
	toast_success("signed_out");
}

static void logout_cb(lv_event_t *e) {
	(void)e;
	char message[160];
	snprintf(message, sizeof(message), tr("sign_out_confirm_note"), tr("plex"));
	confirm_show("plex_sign_out", message, "leave", do_logout, NULL);
}

static void server_cb(lv_event_t *e) {
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	char current[PLEX_ID_MAX];
	plex_server_id(current, sizeof(current));
	if (switcher_back_drag_active() || !choices || index >= choices->server_count || strcmp(current, choices->servers[index].id) == 0) {
		return;
	}
	plexplay_reset();
	plexcache_clear();
	plex_select_server(&choices->servers[index]);
	load_choices();
}

static void mark_library(void) {
	lv_obj_t *pills = lv_obj_get_user_data(settings_container);
	for (int i = 0; pills && choices && i < choices->library_count; i++) {
		settingsrow_pill_active(lv_obj_get_child(pills, i), choices->libraries[i].id == plex_library_id());
	}
}

static void library_cb(lv_event_t *e) {
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	if (!switcher_back_drag_active() && choices && index < choices->library_count) {
		plex_select_library(choices->libraries[index].id, choices->libraries[index].title);
		mark_library();
	}
}

static lv_obj_t *add_note(lv_obj_t *parent, const char *text) {
	lv_obj_t *note = lv_label_create(parent);
	lv_label_set_long_mode(note, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(note, lv_pct(100));
	lv_obj_add_style(note, &theme_style_text, 0);
	lv_obj_set_style_text_font(note, &font_ui_22, 0);
	lv_obj_set_style_text_align(note, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_pad_top(note, 14, 0);
	lv_label_set_text(note, text);
	return note;
}

static void show_remote_status(lv_timer_t *timer) {
	(void)timer;
	if (!remote_label || lv_screen_active() != settings_screen) {
		return;
	}
	char text[256];
	plexremote_status(text, sizeof(text));
	const char *shown = text[0] ? text : tr("plex_remote_note");
	if (strcmp(lv_label_get_text(remote_label), shown) != 0) {
		lv_label_set_text(remote_label, shown);
	}
}

static void remote_cb(lv_event_t *e) {
	(void)e;
	plexremote_set_enabled(lv_obj_has_state(remote_switch, LV_STATE_CHECKED));
	show_remote_status(NULL);
}

static void add_remote_row(void) {
	settingsrow_toggle(settings_container, "plex_remote", &remote_switch, remote_cb);
	if (plexremote_enabled()) {
		lv_obj_add_state(remote_switch, LV_STATE_CHECKED);
	}
	remote_label = lv_label_create(settings_container);
	lv_label_set_long_mode(remote_label, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(remote_label, lv_pct(100));
	lv_obj_add_style(remote_label, &theme_style_text_dim, 0);
	lv_obj_set_style_text_font(remote_label, &font_ui_18, 0);
	lv_obj_set_style_pad_hor(remote_label, 8, 0);
	char text[256];
	plexremote_status(text, sizeof(text));
	lv_label_set_text(remote_label, text[0] ? text : tr("plex_remote_note"));
}

static void rebuild_settings(void) {
	remote_switch = NULL;
	remote_label = NULL;
	lv_obj_clean(settings_container);
	lv_obj_set_user_data(settings_container, NULL);
	if (choices) {
		lv_obj_t *pills = NULL;
		char current[PLEX_ID_MAX];
		plex_server_id(current, sizeof(current));
		if (choices->server_count > 0) {
			settingsrow_pills(settings_container, "plex_server", &pills);
		}
		for (int i = 0; i < choices->server_count; i++) {
			lv_obj_t *pill = settingsrow_pill_text(pills, choices->servers[i].name, i, server_cb);
			settingsrow_pill_active(pill, strcmp(choices->servers[i].id, current) == 0);
		}
		if (choices->library_count > 0) {
			settingsrow_pills(settings_container, "plex_library", &pills);
			lv_obj_set_user_data(settings_container, pills);
		}
		for (int i = 0; i < choices->library_count; i++) {
			settingsrow_pill_text(pills, choices->libraries[i].title, i, library_cb);
		}
		mark_library();
		if (choices->error[0]) {
			add_note(settings_container, choices->error);
		}
	}
	add_remote_row();
	settingsrow_action(settings_container, "leave", logout_cb, NULL);
}

static void choices_work(void *context) {
	choices_t *found = context;
	found->server_count = plex_servers(found->servers, PLEX_SERVERS_MAX);
	if (found->server_count > 0) {
		found->library_count = plex_libraries(found->libraries, LIBRARIES_MAX);
	}
	if (found->server_count < 0 || found->library_count < 0) {
		snprintf(found->error, sizeof(found->error), "%s", plex_last_error());
	} else if (found->server_count == 0) {
		snprintf(found->error, sizeof(found->error), "%s", tr("plex_no_server"));
	} else if (found->library_count == 0) {
		snprintf(found->error, sizeof(found->error), "%s", tr("plex_no_music_library"));
	} else if (plex_library_id() == 0) {
		plex_select_library(found->libraries[0].id, found->libraries[0].title);
	}
}

static void choices_done(void *context) {
	choices_t *found = context;
	if (found->serial != choices_serial) {
		free(found);
		return;
	}
	toast_busy_end();
	free(choices);
	choices = found;
	rebuild_settings();
}

static void load_choices(void) {
	choices_t *wanted = calloc(1, sizeof(*wanted));
	if (!wanted) {
		return;
	}
	wanted->serial = ++choices_serial;
	if (!plexwork_run(choices_work, choices_done, wanted)) {
		free(wanted);
		return;
	}
	toast_busy("loading");
}

static void open_settings_cb(lv_event_t *e) {
	(void)e;
	free(choices);
	choices = NULL;
	rebuild_settings();
	switch_screen(settings_screen);
	load_choices();
}

// ---------------------------------------------------------------------------
// home
// ---------------------------------------------------------------------------

static const struct {
	const char *label;
	plex_view_kind_t view;
} HOME_ROWS[] = {
	{"artists", PLEX_VIEW_ARTISTS},
	{"albums", PLEX_VIEW_ALBUMS},
	{"plex_recently_added", PLEX_VIEW_RECENT},
	{"playlists", PLEX_VIEW_PLAYLISTS},
};

static bool wifi_is_connected(void) {
#ifdef HOST_BUILD
	return true;
#else
	wifi_status_t status;
	wifi_get_status(&status);
	return status.state == WIFI_STATE_CONNECTED && status.ip[0] != '\0';
#endif
}

static void open_view_cb(lv_event_t *e) {
	int index = (int)(intptr_t)lv_event_get_user_data(e);
	plexlist_open(HOME_ROWS[index].view, tr(HOME_ROWS[index].label));
}

static void open_login_cb(lv_event_t *e) {
	(void)e;
	plexlogin_open();
}

static void open_search_cb(lv_event_t *e) {
	(void)e;
	plexsearch_open();
}

static void open_wifi_cb(lv_event_t *e) {
	(void)e;
	switch_screen(wifisettings_screen);
}

static void rebuild_home(void) {
	bool online = wifi_is_connected();
	bool ready = online && plex_logged_in();
	lv_obj_clean(home_container);
	lv_obj_set_hidden(settings_btn, !ready);
	lv_obj_set_hidden(search_btn, !ready);

	if (!online) {
		add_note(home_container, tr("enable_wi_fi_first"));
		settingsrow_add(home_container, "wi_fi_settings", NULL, open_wifi_cb, NULL);
		return;
	}
	if (!ready) {
		settingsrow_add(home_container, "sign_in", NULL, open_login_cb, NULL);
		return;
	}
	for (size_t i = 0; i < sizeof(HOME_ROWS) / sizeof(HOME_ROWS[0]); i++) {
		settingsrow_add(home_container, HOME_ROWS[i].label, NULL, open_view_cb, (void *)(intptr_t)i);
	}
}

static void signed_in(void) {
	plexremote_sync();
	rebuild_home();
	toast_success("signed_in");
}

static void home_loaded_cb(lv_event_t *e) {
	(void)e;
	plexcache_set_root(storage_sd_root());
	qobuzart_set_root(storage_sd_root());
	rebuild_home();
}

static lv_obj_t *corner_button(gui_config_t *cfg, int slot, const lv_image_dsc_t *glyph, lv_event_cb_t cb) {
	lv_obj_t *button = lv_btn_create(plex_screen);
	lv_obj_set_size(button, CORNER_BUTTON_PX, CORNER_BUTTON_PX);
	lv_obj_set_style_bg_opa(button, LV_OPA_TRANSP, 0);
	lv_obj_set_style_border_width(button, 0, 0);
	lv_obj_set_style_shadow_width(button, 0, 0);
	lv_obj_set_style_pad_all(button, 0, 0);
	lv_obj_align(button, LV_ALIGN_TOP_RIGHT, -cfg->padding - slot * (CORNER_BUTTON_PX + 6), cfg->padding + cfg->top_bar_height);

	lv_obj_t *icon = lv_image_create(button);
	lv_image_set_src(icon, glyph);
	lv_obj_add_style(icon, &theme_style_icon, 0);
	lv_obj_center(icon);
	lv_obj_add_event_cb(button, cb, LV_EVENT_CLICKED, NULL);
	return button;
}

void plexpage_init(gui_config_t *cfg) {
	plex_screen = lv_obj_create(NULL);
	home_container = settingsrow_page(plex_screen, cfg, "plex");
	settingsrow_title_corner_slots(settingsrow_page_title(plex_screen), cfg, 2);
	settings_btn = corner_button(cfg, 0, &icon_music_settings, open_settings_cb);
	search_btn = corner_button(cfg, 1, &icon_search, open_search_cb);

	settings_screen = lv_obj_create(NULL);
	settings_container = settingsrow_page(settings_screen, cfg, "plex_settings");
	theme_register_refresh(rebuild_settings);
	lv_timer_create(show_remote_status, REMOTE_STATUS_MS, NULL);
	switcher_attach_back_gesture(settings_screen);

	plexlist_init(cfg);
	plexsearch_init(cfg);
	plexlogin_init(cfg, signed_in);
	plexplay_init();
	plexcontroller_init();

	plexcache_set_root(storage_sd_root());
	qobuzart_set_root(storage_sd_root());
	rebuild_home();

	lv_obj_add_event_cb(plex_screen, home_loaded_cb, LV_EVENT_SCREEN_LOADED, NULL);
	switcher_attach_back_gesture(plex_screen);
	player_sheet_attach_drag(plex_screen, true);
	player_sheet_attach_drag(home_container, true);
}
