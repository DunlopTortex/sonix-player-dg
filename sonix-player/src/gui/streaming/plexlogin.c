#include "plexlogin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lvgl/lvgl.h"

#include "src/gui/fonts/fonts.h"
#include "src/gui/shell/icons.h"
#include "src/gui/shell/settingsrow.h"
#include "src/gui/shell/spinner.h"
#include "src/gui/shell/switcher.h"
#include "src/gui/shell/theme.h"
#include "src/gui/streaming/plexpage.h"
#include "src/gui/streaming/plexwork.h"
#include "src/system/core/lang.h"
#include "src/system/streaming/plex.h"

#define QR_SIZE 200
#define QR_QUIET 10
#define POLL_MS 2000

static lv_obj_t *login_screen;
static lv_obj_t *hint;
static lv_obj_t *qr;
static lv_obj_t *code;
static lv_obj_t *spin;
static lv_obj_t *retry;
static lv_timer_t *poll_timer;

static void (*signed_in_cb)(void);

static plex_login_t login;
static uint32_t login_started;
static unsigned attempt;
static bool polling;

typedef struct {
	unsigned attempt;
	plex_login_t login;
	plex_login_state_t state;
	char error[256];
} login_job_t;

static bool is_current(const login_job_t *job) { return job->attempt == attempt && lv_screen_active() == login_screen; }

static void show_code(bool visible) {
	lv_obj_set_hidden(qr, !visible);
	lv_obj_set_hidden(code, !visible);
}

static void login_ended(const char *message) {
	lv_timer_pause(poll_timer);
	show_code(false);
	lv_obj_set_hidden(spin, true);
	lv_obj_set_hidden(retry, false);
	lv_label_set_text(hint, message && message[0] ? message : tr("tidal_sign_in_failed"));
}

static void begin_work(void *context) {
	login_job_t *job = context;
	job->state = plex_login_begin(&job->login) ? PLEX_LOGIN_OK : PLEX_LOGIN_ERROR;
	snprintf(job->error, sizeof(job->error), "%s", plex_last_error());
}

static void begin_done(void *context) {
	login_job_t *job = context;
	if (is_current(job) && job->state == PLEX_LOGIN_OK) {
		login = job->login;
		login_started = lv_tick_get();
		lv_label_set_text(code, login.code);
		lv_label_set_text(hint, tr("plex_login_note"));
		show_code(true);
		lv_qrcode_update(qr, login.url, (uint32_t)strlen(login.url));
		lv_timer_reset(poll_timer);
		lv_timer_resume(poll_timer);
	} else if (is_current(job)) {
		login_ended(job->error);
	}
	free(job);
}

static void poll_work(void *context) {
	login_job_t *job = context;
	job->state = plex_login_poll(&job->login);
	snprintf(job->error, sizeof(job->error), "%s", plex_last_error());
}

static void poll_done(void *context) {
	login_job_t *job = context;
	polling = false;
	if (job->state == PLEX_LOGIN_OK) {
		bool on_page = lv_screen_active() == login_screen;
		lv_timer_pause(poll_timer);
		signed_in_cb();
		if (on_page) {
			switch_screen_return_to(plex_screen);
		}
	} else if (is_current(job) && job->state == PLEX_LOGIN_EXPIRED) {
		login_ended(tr("tidal_the_code_has_expired"));
	} else if (is_current(job) && job->state == PLEX_LOGIN_ERROR) {
		login_ended(job->error);
	}
	free(job);
}

static bool run_job(void (*work)(void *), void (*done)(void *)) {
	login_job_t *job = calloc(1, sizeof(*job));
	if (!job) {
		return false;
	}
	job->attempt = attempt;
	job->login = login;
	if (!plexwork_run(work, done, job)) {
		free(job);
		return false;
	}
	return true;
}

static void poll_cb(lv_timer_t *timer) {
	(void)timer;
	if (lv_tick_elaps(login_started) / 1000 >= (uint32_t)login.expires_secs) {
		login_ended(tr("tidal_the_code_has_expired"));
	} else if (!polling) {
		polling = run_job(poll_work, poll_done);
	}
}

static void login_start(void) {
	attempt++;
	lv_timer_pause(poll_timer);
	show_code(false);
	lv_obj_set_hidden(spin, false);
	lv_obj_set_hidden(retry, true);
	lv_label_set_text(hint, tr("plex_asking_code"));
	if (!run_job(begin_work, begin_done)) {
		login_ended(NULL);
	}
}

static void retry_cb(lv_event_t *e) {
	(void)e;
	if (!switcher_back_drag_active()) {
		login_start();
	}
}

static void unloaded_cb(lv_event_t *e) {
	(void)e;
	attempt++;
	lv_timer_pause(poll_timer);
}

static void paint(void) {
	lv_obj_set_style_text_color(code, theme()->text_primary, 0);
	lv_obj_set_style_bg_color(retry, theme()->accent, 0);
	lv_obj_set_style_text_color(lv_obj_get_child(retry, 0), lv_color_white(), 0);
}

static lv_obj_t *build_column(gui_config_t *cfg) {
	lv_obj_t *box = lv_obj_create(login_screen);
	lv_obj_set_size(box, (int32_t)cfg->screen_width - 2 * cfg->padding, LV_SIZE_CONTENT);
	lv_obj_align(box, LV_ALIGN_TOP_MID, 0, settingsrow_content_top(cfg) + 20);
	lv_obj_set_style_bg_opa(box, 0, 0);
	lv_obj_set_style_border_width(box, 0, 0);
	lv_obj_set_style_pad_all(box, 0, 0);
	lv_obj_set_style_pad_row(box, 22, 0);
	lv_obj_set_scrollable(box, false);
	lv_obj_set_flex_flow(box, LV_FLEX_FLOW_COLUMN);
	lv_obj_set_flex_align(box, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
	return box;
}

static void build_qr(lv_obj_t *box) {
	qr = lv_qrcode_create(box);
	lv_qrcode_set_size(qr, QR_SIZE);
	lv_qrcode_set_dark_color(qr, lv_color_black());
	lv_qrcode_set_light_color(qr, lv_color_white());
	lv_obj_set_style_border_color(qr, lv_color_white(), 0);
	lv_obj_set_style_border_width(qr, QR_QUIET, 0);
	lv_obj_set_style_bg_color(qr, lv_color_white(), 0);
	lv_obj_set_style_bg_opa(qr, LV_OPA_COVER, 0);
}

static void build_retry(lv_obj_t *box) {
	retry = lv_btn_create(box);
	lv_obj_set_size(retry, LV_SIZE_CONTENT, 56);
	lv_obj_set_style_pad_hor(retry, 22, 0);
	lv_obj_set_style_radius(retry, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_shadow_width(retry, 0, 0);
	lv_obj_set_style_border_width(retry, 0, 0);
	lv_obj_add_event_cb(retry, retry_cb, LV_EVENT_CLICKED, NULL);

	lv_obj_t *label = lv_label_create(retry);
	lv_label_set_text(label, tr("tidal_ask_for_a_new_code"));
	lv_obj_set_style_text_font(label, &font_ui_20, 0);
	lv_obj_center(label);
}

void plexlogin_init(gui_config_t *cfg, void (*on_signed_in)(void)) {
	signed_in_cb = on_signed_in;
	login_screen = lv_obj_create(NULL);
	lv_obj_add_style(login_screen, &theme_style_screen, 0);
	settingsrow_title(login_screen, cfg, "plex_sign_in");

	lv_obj_t *box = build_column(cfg);
	hint = lv_label_create(box);
	lv_label_set_long_mode(hint, LV_LABEL_LONG_WRAP);
	lv_obj_set_width(hint, lv_pct(100));
	lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_add_style(hint, &theme_style_text, 0);
	lv_obj_set_style_text_font(hint, &font_ui_20, 0);

	build_qr(box);
	code = lv_label_create(box);
	lv_obj_set_style_text_font(code, &font_ui_36_bold, 0);
	lv_obj_set_style_text_letter_space(code, 5, 0);
	spin = spinner_create(box, &icon_loader_big);
	build_retry(box);

	poll_timer = lv_timer_create(poll_cb, POLL_MS, NULL);
	lv_timer_pause(poll_timer);

	paint();
	theme_register_refresh(paint);
	lv_obj_add_event_cb(login_screen, unloaded_cb, LV_EVENT_SCREEN_UNLOADED, NULL);
	switcher_attach_back_gesture(login_screen);
}

void plexlogin_open(void) {
	switch_screen(login_screen);
	login_start();
}
