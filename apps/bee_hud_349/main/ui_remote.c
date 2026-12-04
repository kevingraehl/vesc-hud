/* REMOTE SUPPORT screen (SETUP > REMOTE). Full-screen overlay on the top layer:
 *   OFF/ENDED/ERROR : what it does + START (needs Wi-Fi)
 *   OPENING         : "Getting a code..."
 *   WAITING         : the 6-digit code, big ("Read this code to Kevin")
 *   LIVE            : "REMOTE SUPPORT ACTIVE" + time left
 * STOP ends the session; CLOSE hides the screen and a live session keeps running (REMOTE chip on the alert rail).
 * Never shows raw frames, IDs or the relay address. */
#include "ui_remote.h"
#include <stdio.h>
#include "lvgl.h"
#include "remote.h"
#include "theme.h"
#include "ui_common.h"

LV_FONT_DECLARE(num_96);
bool net_up(void);

static lv_obj_t *s_ov, *s_title, *s_code, *s_msg, *s_btn, *s_btn_l, *s_close;
static lv_timer_t *s_tm;

static void close_cb(lv_event_t *e)
{
    if (!ui_tap_ok()) return;
    ui_remote_close();
}
static void btn_cb(lv_event_t *e)
{
    if (!ui_tap_ok()) return;
    hud_rs_state_t s = hud_remote_state();
    if (s == HR_OPENING || s == HR_WAITING || s == HR_LIVE) hud_remote_stop();
    else if (net_up()) hud_remote_start();
    ui_guard();
}

static void refresh(lv_timer_t *t)
{
    if (!s_ov) return;
    lv_obj_move_foreground(s_ov);
    hud_rs_state_t s = hud_remote_state();
    char b[96];
    bool running = s == HR_OPENING || s == HR_WAITING || s == HR_LIVE;
    lv_obj_add_flag(s_code, LV_OBJ_FLAG_HIDDEN);
    lv_obj_set_style_text_color(s_title, T.text, 0);
    if (!hud_remote_built()) {
        th_set(s_title, "REMOTE SUPPORT");
        th_set(s_msg, "Not in this firmware build.");
    } else if (s == HR_WAITING) {
        th_set(s_title, "READ THIS CODE TO KEVIN");
        th_set(s_code, hud_remote_code());
        lv_obj_clear_flag(s_code, LV_OBJ_FLAG_HIDDEN);
        th_set(s_msg, "");   /* the code sits where this line goes */
    } else if (s == HR_LIVE) {
        uint32_t l = hud_remote_left();
        th_set(s_title, "REMOTE SUPPORT ACTIVE");
        lv_obj_set_style_text_color(s_title, T.blue, 0);
        snprintf(b, sizeof b, "Kevin can see the Bluetooth data.  %lu:%02lu left", (unsigned long)(l / 60), (unsigned long)(l % 60));
        th_set(s_msg, b);
    } else if (s == HR_OPENING) {
        th_set(s_title, "REMOTE SUPPORT");
        th_set(s_msg, "Getting a code...");
    } else {
        th_set(s_title, "REMOTE SUPPORT");
        if (s == HR_ERROR) { snprintf(b, sizeof b, "Could not reach EMG: %s", hud_remote_error()); th_set(s_msg, b); }
        else if (s == HR_ENDED) { snprintf(b, sizeof b, "Session ended (%s). START for a new code.", hud_remote_end_reason()); th_set(s_msg, b); }
        else if (!net_up()) th_set(s_msg, "Join Wi-Fi or a phone hotspot first.");
        else th_set(s_msg, "Lets Kevin see the Bluetooth data for 30 min. Watch only.");
    }
    bool can_start = hud_remote_built() && net_up();
    th_set(s_btn_l, running ? "STOP" : "START");
    lv_obj_set_style_bg_color(s_btn, running ? T.hot : can_start ? T.blue : T.surface2, 0);
    lv_obj_set_style_text_color(s_btn_l, running || can_start ? lv_color_white() : T.muted, 0);
}

static lv_obj_t *button(int x, int w, const char *t, lv_event_cb_t cb, lv_obj_t **lbl)
{
    lv_obj_t *b = lv_btn_create(s_ov);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_pos(b, x, 124);
    lv_obj_set_size(b, w, 42);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_bg_color(b, T.surface2, 0);
    lv_obj_t *l = th_label(b, 0, 11, w, 22, &lv_font_montserrat_20, T.text, LV_TEXT_ALIGN_CENTER, t);
    if (lbl) *lbl = l;
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

void ui_remote_open(void)
{
    if (s_ov) return;
    theme_load();
    s_ov = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_ov);
    lv_obj_set_pos(s_ov, 0, 0);
    lv_obj_set_size(s_ov, 640, 172);
    lv_obj_set_style_bg_color(s_ov, T.bg, 0);
    lv_obj_set_style_bg_opa(s_ov, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_ov, LV_OBJ_FLAG_CLICKABLE);    /* swallow taps meant for the page underneath */
    lv_obj_clear_flag(s_ov, LV_OBJ_FLAG_SCROLLABLE);
    s_title = th_label(s_ov, 8, 6, 624, 24, &lv_font_montserrat_20, T.text, LV_TEXT_ALIGN_CENTER, "REMOTE SUPPORT");
    s_code = th_label(s_ov, 120, 28, 400, 94, &num_96, T.text, LV_TEXT_ALIGN_CENTER, "");
    lv_obj_set_style_text_letter_space(s_code, 6, 0);
    s_msg = th_label(s_ov, 8, 50, 624, 24, &lv_font_montserrat_20, T.secondary, LV_TEXT_ALIGN_CENTER, "");
    s_close = button(8, 200, "CLOSE", close_cb, NULL);
    s_btn = button(432, 200, "START", btn_cb, &s_btn_l);
    ui_guard();
    refresh(NULL);
    s_tm = lv_timer_create(refresh, 250, NULL);
}

void ui_remote_close(void)
{
    if (s_tm) { lv_timer_del(s_tm); s_tm = NULL; }
    if (s_ov) { lv_obj_del(s_ov); s_ov = NULL; }
    ui_guard();
}

bool ui_remote_is_open(void) { return s_ov != NULL; }
