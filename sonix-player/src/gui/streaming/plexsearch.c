#include "plexsearch.h"

#include <stdint.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/keyboard.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/streaming/plexlist.h"
#include "src/system/core/lang.h"

static const struct {
	const char *label;
	plex_item_kind_t kind;
} SEARCH_KINDS[] = {
	{"search_tracks_2", PLEX_ITEM_TRACK},
	{"albums", PLEX_ITEM_ALBUM},
	{"artists", PLEX_ITEM_ARTIST},
};
#define SEARCH_KIND_COUNT ((int)(sizeof(SEARCH_KINDS) / sizeof(SEARCH_KINDS[0])))

static lv_obj_t *search_screen;
static lv_obj_t *search_field;
static lv_obj_t *search_pills[SEARCH_KIND_COUNT];
static keyboard_t *search_keyboard;
static int search_kind;

static void paint_pills(void) {
	for (int i = 0; i < SEARCH_KIND_COUNT; i++) {
		settingsrow_pill_active(search_pills[i], i == search_kind);
	}
}

static void pill_cb(lv_event_t *e) {
	search_kind = (int)(intptr_t)lv_event_get_user_data(e);
	paint_pills();
}

static void search_accept_cb(lv_event_t *e) {
	(void)e;
	const char *text = lv_textarea_get_text(search_field);
	if (text && text[0]) {
		plexlist_search(SEARCH_KINDS[search_kind].kind, text);
	}
}

void plexsearch_init(gui_config_t *cfg) {
	search_screen = lv_obj_create(NULL);
	lv_obj_add_style(search_screen, &theme_style_screen, 0);
	settingsrow_title(search_screen, cfg, "plex_search");
	int top = settingsrow_content_top(cfg);

	search_field = lv_textarea_create(search_screen);
	lv_textarea_set_one_line(search_field, true);
	lv_textarea_set_placeholder_text(search_field, tr("artist_album_or_track"));
	lv_obj_set_size(search_field, (int32_t)cfg->screen_width - 2 * cfg->padding, 62);
	lv_obj_set_scrollbar_mode(search_field, LV_SCROLLBAR_MODE_OFF);
	lv_obj_align(search_field, LV_ALIGN_TOP_LEFT, cfg->padding, top);
	lv_obj_add_style(search_field, &theme_style_card, 0);
	lv_obj_set_style_radius(search_field, 12, 0);
	lv_obj_set_style_border_width(search_field, 0, 0);
	lv_obj_set_style_shadow_width(search_field, 0, 0);
	lv_obj_set_style_pad_all(search_field, 14, 0);
	lv_obj_set_style_text_font(search_field, &font_ui_24, 0);
	keyboard_style_caret(search_field);

	lv_obj_t *pills = lv_obj_create(search_screen);
	lv_obj_set_size(pills, (int32_t)cfg->screen_width - 2 * cfg->padding, LV_SIZE_CONTENT);
	lv_obj_align(pills, LV_ALIGN_TOP_LEFT, cfg->padding, top + 78);
	lv_obj_set_style_bg_opa(pills, 0, 0);
	lv_obj_set_style_border_width(pills, 0, 0);
	lv_obj_set_style_pad_all(pills, 0, 0);
	lv_obj_set_style_pad_column(pills, 10, 0);
	lv_obj_set_scrollable(pills, false);
	lv_obj_set_flex_flow(pills, LV_FLEX_FLOW_ROW);
	for (int i = 0; i < SEARCH_KIND_COUNT; i++) {
		search_pills[i] = settingsrow_pill(pills, SEARCH_KINDS[i].label, i, pill_cb);
	}
	paint_pills();
	theme_register_refresh(paint_pills);

	search_keyboard = keyboard_create(search_screen, (int)cfg->screen_width, 316, search_field, NULL, "ok", search_accept_cb, NULL);
	switcher_attach_back_gesture(search_screen);
}

void plexsearch_open(void) {
	lv_textarea_set_text(search_field, "");
	keyboard_reset(search_keyboard);
	lv_obj_add_state(search_field, LV_STATE_FOCUSED);
	lv_obj_send_event(search_field, LV_EVENT_FOCUSED, NULL);
	switch_screen(search_screen);
}
