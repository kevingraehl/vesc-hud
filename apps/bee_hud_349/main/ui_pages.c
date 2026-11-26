/*
 * Swipe pages, 640x172 (BeeDash HUD Wide), built to ChatGPT's UI spec
 * (AI_MAILBOX/2026-11-25_to-claude_beedash-hud-wide-ui.md, sections 4-5 and 10-16):
 *
 *   RIDE <-> BIG SPEED <-> TEMPS <-> STATS <-> BMS <-> CELLS <-> DATA <-> SETUP   (swipe, wraps)
 *
 * Every page: HOME (4,3,38,34) top-left back to RIDE, page number "n/8" top-right, content in
 * y 0..147; the alert rail (ui_alerts.c) sits over y 148..171. Unknown = "--" in MUTED.
 * Pages are rebuilt (deleted + created) when the theme changes.
 * BMS write controls stay (Kevin asked for MOS / charger pills and reset on 2026-11-16) but each
 * needs a second tap within 3 s ("TAP AGAIN"), and the ANT client refuses them while riding.
 */
#include "ui_pages.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "settings.h"
#include "ui_common.h"
#include "theme.h"
#include "ui_alerts.h"
#include "ui_setup.h"
#include "ble_ant.h"
#include "ble_vesc.h"
#include "ble_fardriver.h"
#include "stats.h"

LV_FONT_DECLARE(num_120);
LV_FONT_DECLARE(num_64);
LV_FONT_DECLARE(num_96);

enum { PG_RIDE = 0, PG_BIG, PG_TEMPS, PG_STATS, PG_RANGE, PG_LAUNCH, PG_BMS, PG_CELLS, PG_DATA, PG_SETUP, PG_N };
static lv_obj_t *s_pg[PG_N];
static int s_cur;
static bool s_built_day;
static volatile int s_remote_pg = -1;

#define L_ LV_TEXT_ALIGN_LEFT
#define C_ LV_TEXT_ALIGN_CENTER
#define R_ LV_TEXT_ALIGN_RIGHT
#define F14 (&lv_font_montserrat_14)
#define F20 (&lv_font_montserrat_20)
#define F24 (&lv_font_montserrat_24)

/* ---------------------------------------------------------------- navigation */
static void go(int pg)
{
    s_cur = (pg + PG_N) % PG_N;
    hud_set_bms_mode(s_cur == PG_BMS || s_cur == PG_CELLS);   /* ANT only on the BMS pages */
    if (s_cur == PG_SETUP) ui_setup_refresh();
    ui_load(s_pg[s_cur]);
}
void ui_pages_open_bms(void) { go(PG_BMS); }
void ui_pages_go_home(void) { go(PG_RIDE); }
void ui_pages_go_setup(void) { go(PG_SETUP); }
void ui_pages_remote_go(int pg) { s_remote_pg = pg; }   /* Wi-Fi task: applied in ui_pages_update */

static void on_gesture(lv_event_t *e)
{
    lv_dir_t d = lv_indev_get_gesture_dir(lv_indev_get_act());
    if (d == LV_DIR_LEFT) go(s_cur + 1);
    else if (d == LV_DIR_RIGHT) go(s_cur - 1);
}
static void on_home(lv_event_t *e) { if (ui_tap_ok()) go(PG_RIDE); }
void ui_pages_attach(lv_obj_t *scr) { lv_obj_add_event_cb(scr, on_gesture, LV_EVENT_GESTURE, NULL); }

/* HOME, a small button in the top-left corner of the first card (no wasted column) */
void ui_pages_home_btn(lv_obj_t *s)
{
    lv_obj_t *h = lv_btn_create(s);
    lv_obj_set_style_pad_all(h, 0, 0);
    lv_obj_set_pos(h, 6, 5);
    lv_obj_set_size(h, 36, 30);
    lv_obj_set_style_radius(h, 7, 0);
    lv_obj_set_style_shadow_width(h, 0, 0);
    lv_obj_set_style_bg_color(h, T.surface2, 0);
    lv_obj_set_ext_click_area(h, 4);
    th_label(h, 0, 3, 36, 26, F24, T.text, C_, LV_SYMBOL_HOME);
    lv_obj_add_event_cb(h, on_home, LV_EVENT_PRESSED, NULL);
}

/* a page screen with HOME + page number */
static lv_obj_t *mk_page(int pg, bool number)
{
    lv_obj_t *s = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s, T.bg, 0);
    lv_obj_clear_flag(s, LV_OBJ_FLAG_SCROLLABLE);
    ui_pages_attach(s);
    (void)pg; (void)number;   /* HOME + page number are added on top by page_finish() */
    return s;
}

static void set_temp(lv_obj_t *l, float c, float warn, float hot)
{
    if (isnan(c)) { th_unknown(l); return; }
    char b[16];
    snprintf(b, sizeof b, "%d\xC2\xB0", (int)lroundf(th_temp_unit(c)));
    th_set(l, b);
    lv_obj_set_style_text_color(l, hot > 0 ? theme_temp(c, warn, hot) : T.text, 0);
}

/* two-tap button: first tap arms ("TAP AGAIN", red outline) for 3 s, second tap fires */
typedef struct { lv_obj_t *btn, *lbl; uint32_t armed; const char *idle; void (*fire)(int); int arg; } twotap_t;
static void twotap_show(twotap_t *t, bool armed)
{
    lv_obj_set_style_border_color(t->btn, armed ? T.hot : T.outline, 0);
    lv_obj_set_style_border_width(t->btn, armed ? 2 : 1, 0);
    th_set(t->lbl, armed ? "TAP AGAIN" : t->idle);
}
static void twotap_cb(lv_event_t *e)
{
    if (!ui_tap_ok()) return;
    twotap_t *t = lv_event_get_user_data(e);
    uint32_t since = t->armed ? lv_tick_elaps(t->armed) : UINT32_MAX;
    if (since < 400) return;   /* the same touch bouncing */
    if (since <= 3000) { t->armed = 0; twotap_show(t, false); t->fire(t->arg); return; }
    t->armed = lv_tick_get() | 1;
    twotap_show(t, true);
}
static void twotap_tick(twotap_t *t) { if (t->armed && lv_tick_elaps(t->armed) > 3000) { t->armed = 0; twotap_show(t, false); } }
static void twotap_make(twotap_t *t, lv_obj_t *p, int x, int y, int w, int h, lv_color_t fill, const char *idle, void (*fire)(int), int arg)
{
    t->btn = lv_btn_create(p);
    lv_obj_set_style_pad_all(t->btn, 0, 0);
    lv_obj_set_pos(t->btn, x, y);
    lv_obj_set_size(t->btn, w, h);
    lv_obj_set_style_radius(t->btn, 7, 0);
    lv_obj_set_style_shadow_width(t->btn, 0, 0);
    lv_obj_set_style_bg_color(t->btn, fill, 0);
    t->lbl = th_label(t->btn, 0, (h - 16) / 2, w, 18, F14, T.secondary, C_, idle);
    t->idle = idle; t->fire = fire; t->arg = arg; t->armed = 0;
    lv_obj_add_event_cb(t->btn, twotap_cb, LV_EVENT_PRESSED, t);
    twotap_show(t, false);
}

/* ---------------------------------------------------------------- BIG SPEED (section 10) */
static lv_obj_t *b_spd, *b_unit, *b_soc, *b_bar, *b_hot, *b_src;
static lv_obj_t *big_create(void)
{
    lv_obj_t *s = mk_page(PG_BIG, true);
    b_spd = th_value(s, 40, 4, 400, 140, &num_120, T.text, C_);
    b_unit = th_label(s, 160, 146, 160, 24, F20, T.secondary, C_, "MPH");
    th_label(s, 456, 8, 130, 18, F14, T.secondary, L_, "BATTERY");
    b_soc = th_value(s, 456, 26, 180, 52, &lv_font_montserrat_48, T.ok, L_);
    b_bar = th_bar(s, 456, 82, 176, 10);
    th_label(s, 456, 102, 176, 18, F14, T.secondary, L_, "HOTTEST");
    b_hot = th_value(s, 456, 120, 110, 44, &lv_font_montserrat_40, T.text, L_);
    b_src = th_label(s, 566, 136, 66, 20, F14, T.secondary, R_, "--");
    return s;
}
static void big_update(const telemetry_t *d)
{
    bool up = d->link == LINK_UP, kmh = settings()->kmh;
    if (up && !isnan(d->speed_mph)) {
        char b[8]; snprintf(b, sizeof b, "%d", (int)lroundf(kmh ? d->speed_mph * 1.609344f : d->speed_mph));
        th_set(b_spd, b); lv_obj_set_style_text_color(b_spd, T.text, 0);
    } else th_unknown(b_spd);
    th_set(b_unit, kmh ? "KM/H" : "MPH");
    float soc, v; hud_batt(d, &soc, &v);
    if (isnan(soc)) th_unknown(b_soc);
    else { char b[8]; snprintf(b, sizeof b, "%d%%", (int)lroundf(soc)); th_set(b_soc, b); lv_obj_set_style_text_color(b_soc, theme_batt(soc), 0); }
    th_bar_set(b_bar, isnan(soc) ? 0 : (int)lroundf(soc), theme_batt(soc));
    /* hottest of the known temps, judged against each one's own limits */
    float m = up ? d->motor_temp_c : NAN, c = up ? d->ctrl_temp_c : NAN, p = up ? d->pack_temp_c : NAN;
    float best = NAN, w = 0, h = 0, score = -1e9f; const char *src = "--";
    if (!isnan(m) && m - MOT_HOT_C > score) { score = m - MOT_HOT_C; best = m; w = MOT_WARN_C; h = MOT_HOT_C; src = "MOTOR"; }
    if (!isnan(c) && c - ESC_HOT_C > score) { score = c - ESC_HOT_C; best = c; w = ESC_WARN_C; h = ESC_HOT_C; src = "ESC"; }
    if (!isnan(p) && p - 55.0f > score) { score = p - 55.0f; best = p; w = 0; h = 0; src = "PACK"; }
    set_temp(b_hot, best, w, h);
    th_set(b_src, src);
}

/* ---------------------------------------------------------------- TEMPS (section 11) */
static lv_obj_t *t_val[3], *t_peak[3];
static float s_peak[3] = { NAN, NAN, NAN };
static twotap_t t_reset;
static void temps_reset(int a) { for (int i = 0; i < 3; i++) s_peak[i] = NAN; }
static lv_obj_t *temps_create(void)
{
    lv_obj_t *s = mk_page(PG_TEMPS, true);
    static const char *nm[3] = { "MOTOR", "ESC", "PACK" };
    for (int i = 0; i < 3; i++) {
        int x = 4 + i * 212, lx = i == 0 ? x + 46 : x + 12;   /* HOME sits in card 1's corner */
        th_card(s, x, 3, 208, 166, T.surface, 10);
        th_label(s, lx, 10, 120, 20, F20, T.secondary, L_, nm[i]);
        t_val[i] = th_value(s, x + 8, 38, 192, 70, &lv_font_montserrat_48, T.text, C_);
        th_label(s, x + 12, 118, 60, 18, F14, T.secondary, L_, "PEAK");
        t_peak[i] = th_value(s, x + 12, 134, 110, 30, F24, T.text, L_);
    }
    twotap_make(&t_reset, s, 552, 128, 80, 34, T.surface2, "RESET", temps_reset, 0);
    return s;
}
static void temps_update(const telemetry_t *d, bool shown)
{
    bool up = d->link == LINK_UP;
    float v[3] = { up ? d->motor_temp_c : NAN, up ? d->ctrl_temp_c : NAN, up ? d->pack_temp_c : NAN };
    static const float warn[3] = { MOT_WARN_C, ESC_WARN_C, 0 }, hot[3] = { MOT_HOT_C, ESC_HOT_C, 0 };
    for (int i = 0; i < 3; i++) {
        if (!isnan(v[i]) && (isnan(s_peak[i]) || v[i] > s_peak[i])) s_peak[i] = v[i];   /* unknown never feeds peaks */
        if (!shown) continue;
        set_temp(t_val[i], v[i], warn[i], hot[i]);
        set_temp(t_peak[i], s_peak[i], warn[i], hot[i]);
    }
    if (shown) twotap_tick(&t_reset);
}

/* ---------------------------------------------------------------- STATS (section 12) */
static lv_obj_t *st_tab[2], *st_tab_l[2], *st_val[9];
static int st_sel;
static twotap_t st_clear;
static void st_show_tabs(void)
{
    for (int i = 0; i < 2; i++) {
        lv_obj_set_style_bg_color(st_tab[i], i == st_sel ? T.surface2 : T.surface, 0);
        lv_obj_set_style_border_width(st_tab[i], 1, 0);
        lv_obj_set_style_border_color(st_tab[i], i == st_sel ? T.blue : T.outline, 0);
        lv_obj_set_style_text_color(st_tab_l[i], i == st_sel ? T.text : T.secondary, 0);
    }
}
static void st_tab_cb(lv_event_t *e) { if (!ui_tap_ok()) return; st_sel = (int)(intptr_t)lv_event_get_user_data(e); st_show_tabs(); }
static void st_do_clear(int a) { stats_clear(st_sel == 1); }
static lv_obj_t *stats_create(void)
{
    lv_obj_t *s = mk_page(PG_STATS, false);
    static const short tx[2] = { 46, 172 }, tw[2] = { 122, 108 };
    static const char *tn[2] = { "SINCE BOOT", "ALL TIME" };
    for (int i = 0; i < 2; i++) {
        st_tab[i] = lv_btn_create(s);
        lv_obj_set_style_pad_all(st_tab[i], 0, 0);
        lv_obj_set_pos(st_tab[i], tx[i], 3);
        lv_obj_set_size(st_tab[i], tw[i], 34);
        lv_obj_set_style_radius(st_tab[i], 7, 0);
        lv_obj_set_style_shadow_width(st_tab[i], 0, 0);
        st_tab_l[i] = th_label(st_tab[i], 0, 8, tw[i], 18, F14, T.secondary, C_, tn[i]);
        lv_obj_add_event_cb(st_tab[i], st_tab_cb, LV_EVENT_PRESSED, (void *)(intptr_t)i);
    }
    st_show_tabs();
    twotap_make(&st_clear, s, 512, 3, 124, 34, T.surface2, "CLEAR", st_do_clear, 0);
    static const char *nm[9] = { "TOP SPEED", "PEAK POWER", "PEAK AMPS", "MOTOR MAX", "ESC MAX", "PACK MAX", "LOWEST V", "DISTANCE", "RIDE TIME" };
    for (int i = 0; i < 9; i++) {
        int r = i / 3, c = i % 3, x = 4 + c * 212, y = 41 + r * 43;
        th_card(s, x, y, 208, 40, T.surface, 7);
        th_label(s, x + 8, y + 12, 96, 18, F14, T.secondary, L_, nm[i]);
        st_val[i] = th_value(s, x + 96, y, 104, 40, F24, T.text, R_);
    }
    return s;
}
static void stats_update(void)
{
    const hud_stats_t *s = st_sel ? stats_all() : stats_boot();
    bool kmh = settings()->kmh;
    char b[24];
    snprintf(b, sizeof b, "%.0f %s", kmh ? s->top_mph * 1.609344f : s->top_mph, kmh ? "km/h" : "mph"); th_set(st_val[0], b);
    snprintf(b, sizeof b, "%.1f kW", s->peak_kw); th_set(st_val[1], b);
    snprintf(b, sizeof b, "%.0f A", s->peak_amps); th_set(st_val[2], b);
    for (int i = 0; i < 3; i++) lv_obj_set_style_text_color(st_val[i], T.text, 0);
    set_temp(st_val[3], s->peak_mot_c, MOT_WARN_C, MOT_HOT_C);
    set_temp(st_val[4], s->peak_esc_c, ESC_WARN_C, ESC_HOT_C);
    set_temp(st_val[5], s->peak_pack_c, 0, 0);
    if (isnan(s->min_volts)) th_unknown(st_val[6]); else { snprintf(b, sizeof b, "%.1f V", s->min_volts); th_set(st_val[6], b); lv_obj_set_style_text_color(st_val[6], T.text, 0); }
    snprintf(b, sizeof b, "%.1f %s", kmh ? s->trip_mi * 1.609344f : s->trip_mi, kmh ? "km" : "mi"); th_set(st_val[7], b);
    snprintf(b, sizeof b, "%lu:%02lu", (unsigned long)(s->ride_s / 3600), (unsigned long)(s->ride_s / 60 % 60)); th_set(st_val[8], b);
    lv_obj_set_style_text_color(st_val[7], T.text, 0);
    lv_obj_set_style_text_color(st_val[8], T.text, 0);
    twotap_tick(&st_clear);
}

/* ---------------------------------------------------------------- RANGE (Kevin 2026-11-25)
 * Estimated range, Wh per mile (last mile / trip / right now), energy used and recovered,
 * average speed, best 0-30 mph. Everything "--" until there is real data behind it. */
static lv_obj_t *r_range, *r_range_u, *r_left, *r_whpm, *r_whpm_u, *r_whpm_sub, *r_tile[4];
static twotap_t r_reset;
static void r_do_reset(int a) { stats_energy_clear(); }
static lv_obj_t *range_create(void)
{
    lv_obj_t *s = mk_page(PG_RANGE, true);
    th_card(s, 4, 3, 232, 166, T.surface, 10);
    th_label(s, 50, 10, 180, 20, F20, T.secondary, L_, "EST RANGE");
    r_range = th_value(s, 10, 34, 160, 84, &num_96, T.text, R_);
    r_range_u = th_label(s, 174, 84, 60, 26, F24, T.secondary, L_, "mi");
    r_left = th_label(s, 14, 116, 216, 18, F14, T.secondary, L_, "");
    twotap_make(&r_reset, s, 14, 134, 212, 30, T.surface2, "RESET TRIP", r_do_reset, 0);
    th_card(s, 240, 3, 200, 166, T.surface, 10);
    r_whpm_u = th_label(s, 250, 10, 180, 18, F14, T.secondary, L_, "Wh / MILE");
    r_whpm = th_value(s, 250, 30, 180, 80, &num_64, T.power, C_);
    r_whpm_sub = th_label(s, 250, 116, 180, 44, F14, T.secondary, C_, "");
    lv_label_set_long_mode(r_whpm_sub, LV_LABEL_LONG_WRAP);
    static const char *nm[4] = { "USED", "REGEN", "AVG SPEED", "0-30 MPH" };
    for (int i = 0; i < 4; i++) {
        int y = 3 + i * 42;
        th_card(s, 444, y, 192, 40, T.surface, 7);
        th_label(s, 452, y + 3, 120, 16, F14, T.secondary, L_, nm[i]);
        r_tile[i] = th_label(s, 452, y + 18, 176, 22, F20, T.text, R_, "--");
    }
    return s;
}
static void range_update(void)
{
    const hud_energy_t *e = stats_energy();
    bool km = settings()->kmh;
    float k = km ? 1.609344f : 1.0f;   /* per mile -> per km divides Wh/mi by k */
    char b[48];
    if (isnan(e->range_mi)) th_unknown(r_range);
    else { snprintf(b, sizeof b, "%d", (int)lroundf(e->range_mi * k)); th_set(r_range, b);
           lv_obj_set_style_text_color(r_range, e->range_mi < 5 ? T.hot : e->range_mi < 10 ? T.amber : T.text, 0); }
    th_set(r_range_u, km ? "km" : "mi");
    if (isnan(e->wh_left)) th_set(r_left, isnan(e->pack_wh) ? "pack size: open BMS page once" : "-- Wh left");
    else { snprintf(b, sizeof b, "%.0f Wh left", e->wh_left); th_set(r_left, b); }
    float main = !isnan(e->whpm_mile) ? e->whpm_mile : e->whpm_trip;
    th_set(r_whpm_u, km ? (!isnan(e->whpm_mile) ? "Wh / KM  (last mile)" : "Wh / KM  (trip)") : (!isnan(e->whpm_mile) ? "Wh / MILE  (last mile)" : "Wh / MILE  (trip)"));
    if (isnan(main)) th_unknown(r_whpm);
    else { snprintf(b, sizeof b, "%d", (int)lroundf(main / k)); th_set(r_whpm, b); lv_obj_set_style_text_color(r_whpm, T.power, 0); }
    char t1[16] = "--", t2[16] = "--", t3[16] = "--";
    if (!isnan(e->whpm_trip)) snprintf(t1, sizeof t1, "%d", (int)lroundf(e->whpm_trip / k));
    if (!isnan(e->whpm_now)) snprintf(t2, sizeof t2, "%d", (int)lroundf(e->whpm_now / k));
    if (!isnan(main) && main > 1) snprintf(t3, sizeof t3, "%.1f", (km ? 1000.0f / (main / k) : 1000.0f / main));
    snprintf(b, sizeof b, "trip %s   now %s\n%s %s per kWh", t1, t2, t3, km ? "km" : "mi");
    th_set(r_whpm_sub, b);
    snprintf(b, sizeof b, "%.0f Wh  %.1f %s", e->wh_used, e->miles * k, km ? "km" : "mi"); th_set(r_tile[0], b);
    float pct = e->wh_used > 1 ? e->wh_regen * 100.0f / e->wh_used : 0;
    snprintf(b, sizeof b, "%.0f Wh  %d%%", e->wh_regen, (int)lroundf(pct)); th_set(r_tile[1], b);
    lv_obj_set_style_text_color(r_tile[1], e->wh_regen > 0.5f ? T.ok : T.text, 0);
    if (isnan(e->avg_mph)) th_unknown(r_tile[2]); else { snprintf(b, sizeof b, "%.0f %s", e->avg_mph * k, km ? "km/h" : "mph"); th_set(r_tile[2], b); lv_obj_set_style_text_color(r_tile[2], T.text, 0); }
    if (isnan(e->best_0_30_boot) && isnan(e->best_0_30_all)) th_unknown(r_tile[3]);
    else {
        char x[8] = "--", y[8] = "--";
        if (!isnan(e->best_0_30_boot)) snprintf(x, sizeof x, "%.1f", e->best_0_30_boot);
        if (!isnan(e->best_0_30_all)) snprintf(y, sizeof y, "%.1f", e->best_0_30_all);
        snprintf(b, sizeof b, "%s s  best %s", x, y); th_set(r_tile[3], b); lv_obj_set_style_text_color(r_tile[3], T.text, 0);
    }
    twotap_tick(&r_reset);
}

/* ---------------------------------------------------------------- LAUNCH (Kevin 2026-11-25)
 * Stop, then go: live timer, 0-30 / 0-50 / 0-60 mph and 1/8 mile, last run and best ever. */
static lv_obj_t *l_state, *l_time, *l_last[LN_N], *l_best[LN_N], *l_peak;
static twotap_t l_clear;
static void l_do_clear(int a) { stats_launch_clear_best(); }
static lv_obj_t *launch_create(void)
{
    lv_obj_t *s = mk_page(PG_LAUNCH, true);
    th_card(s, 4, 3, 300, 166, T.surface, 10);
    l_state = th_label(s, 48, 10, 250, 22, F20, T.secondary, L_, "");
    l_time = th_value(s, 10, 34, 230, 92, &num_96, T.text, R_);
    th_label(s, 244, 90, 40, 26, F24, T.secondary, L_, "s");
    l_peak = th_label(s, 14, 134, 140, 20, F14, T.secondary, L_, "");
    twotap_make(&l_clear, s, 160, 128, 136, 34, T.surface2, "CLEAR BEST", l_do_clear, 0);
    static const char *nm[LN_N] = { "0-30 MPH", "0-50 MPH", "0-60 MPH", "1/8 MILE" };
    for (int i = 0; i < LN_N; i++) {
        int y = 3 + i * 42;
        th_card(s, 308, y, 328, 40, T.surface, 7);
        th_label(s, 318, y + 11, 90, 18, F14, T.secondary, L_, nm[i]);
        l_last[i] = th_value(s, 400, y, 110, 40, F24, T.text, R_);
        l_best[i] = th_label(s, 516, y + 11, 112, 18, F14, T.ok, R_, "");
    }
    return s;
}
static void launch_update(void)
{
    const hud_launch_t *L = stats_launch();
    static const char *st[] = { "STOP FIRST", "READY  -  GO", "TIMING", "DONE  -  STOP AGAIN" };
    th_set(l_state, st[L->state]);
    lv_obj_set_style_text_color(l_state, L->state == LN_READY ? T.ok : L->state == LN_RUN ? T.power : T.secondary, 0);
    char b[32];
    if (L->state == LN_RUN || L->state == LN_DONE) { snprintf(b, sizeof b, "%.2f", L->elapsed); th_set(l_time, b); lv_obj_set_style_text_color(l_time, L->state == LN_RUN ? T.power : T.text, 0); }
    else { th_set(l_time, "0.00"); lv_obj_set_style_text_color(l_time, T.muted, 0); }
    if (L->state == LN_DONE && !isnan(L->last[LN_30])) {   /* show the finished run's time, not the clock */
        float t = NAN;
        for (int i = LN_N - 1; i >= 0 && isnan(t); i--) t = L->last[i];
        snprintf(b, sizeof b, "%.2f", t); th_set(l_time, b);
    }
    if (isnan(L->peak_kw)) th_set(l_peak, "peak -- kW"); else { snprintf(b, sizeof b, "peak %.1f kW", L->peak_kw); th_set(l_peak, b); }
    for (int i = 0; i < LN_N; i++) {
        if (isnan(L->last[i])) th_unknown(l_last[i]);
        else {
            if (i == LN_8TH && !isnan(L->trap_mph)) snprintf(b, sizeof b, "%.2f s %.0f", L->last[i], L->trap_mph);
            else snprintf(b, sizeof b, "%.2f s", L->last[i]);
            th_set(l_last[i], b);
            bool pb = !isnan(L->best[i]) && fabsf(L->last[i] - L->best[i]) < 0.005f;
            lv_obj_set_style_text_color(l_last[i], pb ? T.ok : T.text, 0);
        }
        if (isnan(L->best[i])) th_set(l_best[i], "best --"); else { snprintf(b, sizeof b, "best %.2f", L->best[i]); th_set(l_best[i], b); }
    }
    twotap_tick(&l_clear);
}

/* ---------------------------------------------------------------- BMS (section 13) */
/* ant_get() is only true while a frame is fresh: keep the last good one for 4 s (no flicker) */
static bool ant_get_held(ant_data_t *out)
{
    static ant_data_t last;
    static uint32_t last_ms;
    static bool have;
    ant_data_t a;
    if (ant_get(&a) && a.valid) { last = a; have = true; last_ms = lv_tick_get(); }
    if (!have || lv_tick_elaps(last_ms) > 4000) return false;
    *out = last;
    return true;
}
static lv_obj_t *m_src, *m_soc, *m_v, *m_a, *m_kw, *m_ah, *m_delta, *m_hi, *m_lo, *m_temps, *m_status;
static twotap_t m_cmd[4];
static char m_txt[4][24];
enum { P_CHG = 0, P_DSG, P_BAL, P_RST };
static void bms_fire(int which)
{
    ant_data_t a;
    if (!ant_get_held(&a)) { th_set(m_status, "NO DATA"); return; }
    const char *why = ant_cmd_blocked();
    if (why) { th_set(m_status, "REFUSED"); return; }
    ant_cmd_t c;
    switch (which) {
    case P_CHG: c = a.chg == 1 ? ANT_CMD_CHG_OFF : ANT_CMD_CHG_ON; break;
    case P_DSG: c = a.dsg == 1 ? ANT_CMD_DSG_OFF : ANT_CMD_DSG_ON; break;
    case P_BAL: c = a.bal != 0 ? ANT_CMD_BAL_OFF : ANT_CMD_BAL_ON; break;
    default:    c = ANT_CMD_RESTART; break;
    }
    th_set(m_status, ant_command(c) ? "SENT" : "REFUSED");
}
static lv_obj_t *bms_create(void)
{
    lv_obj_t *s = mk_page(PG_BMS, false);
    th_card(s, 4, 3, 232, 166, T.surface, 10);
    m_src = th_label(s, 48, 10, 184, 18, F14, T.secondary, L_, "ANT BMS");
    m_soc = th_value(s, 14, 32, 212, 56, &lv_font_montserrat_48, T.ok, L_);
    m_v = th_value(s, 14, 92, 106, 30, F24, T.text, L_);
    m_a = th_value(s, 120, 92, 106, 30, F24, T.text, R_);
    m_kw = th_value(s, 14, 128, 100, 30, F20, T.power, L_);
    m_ah = th_label(s, 116, 136, 110, 18, F14, T.secondary, R_, "");
    th_card(s, 240, 3, 214, 166, T.surface, 10);
    th_label(s, 250, 10, 194, 18, F14, T.secondary, L_, "CELL DELTA");
    m_delta = th_value(s, 250, 30, 194, 50, &lv_font_montserrat_48, T.ok, L_);
    m_hi = th_label(s, 250, 88, 194, 24, F20, T.text, L_, "");
    m_lo = th_label(s, 250, 114, 194, 24, F20, T.text, L_, "");
    m_temps = th_label(s, 250, 142, 198, 20, F14, T.secondary, L_, "");
    th_card(s, 458, 3, 178, 166, T.surface, 10);
    for (int i = 0; i < 4; i++) strcpy(m_txt[i], "--");
    twotap_make(&m_cmd[P_CHG], s, 466, 10, 162, 34, T.surface2, "CHARGE --", bms_fire, P_CHG);
    twotap_make(&m_cmd[P_DSG], s, 466, 50, 162, 34, T.surface2, "DISCHARGE --", bms_fire, P_DSG);
    twotap_make(&m_cmd[P_BAL], s, 466, 90, 162, 34, T.surface2, "BALANCE --", bms_fire, P_BAL);
    m_status = th_label(s, 466, 138, 80, 20, F14, T.secondary, L_, "--S");
    twotap_make(&m_cmd[P_RST], s, 548, 130, 80, 34, T.surface2, "RESTART", bms_fire, P_RST);
    return s;
}
static void bms_chip(int i, const char *name, int state, lv_color_t on_col)
{
    twotap_t *t = &m_cmd[i];
    snprintf(m_txt[i], sizeof m_txt[i], "%s %s", name, state < 0 ? "--" : state ? "ON" : "OFF");
    t->idle = m_txt[i];
    if (!t->armed) th_set(t->lbl, m_txt[i]);
    lv_obj_set_style_bg_color(t->btn, state == 1 ? on_col : T.surface2, 0);
    lv_obj_set_style_text_color(t->lbl, state == 1 ? (T.day ? lv_color_hex(0xFFFFFF) : lv_color_hex(0x04140A)) : T.secondary, 0);
    twotap_tick(t);
}
static void bms_update(void)
{
    ant_data_t a;
    bool ok = ant_get_held(&a);
    char b[64];
    if (!ok) {
        th_unknown(m_soc); th_unknown(m_v); th_unknown(m_a); th_unknown(m_kw); th_set(m_ah, "");
        th_unknown(m_delta); th_set(m_hi, "HI --"); th_set(m_lo, "LO --"); th_set(m_temps, "");
        th_set(m_status, ant_state() == ANT_CONNECTED ? "--S WAIT" : "--S SEARCH");
        bms_chip(P_CHG, "CHARGE", -1, T.ok); bms_chip(P_DSG, "DISCHARGE", -1, T.ok); bms_chip(P_BAL, "BALANCE", -1, T.blue);
        twotap_tick(&m_cmd[P_RST]);
        return;
    }
    th_set(m_src, ant_name()[0] ? ant_name() : "ANT BMS");
    snprintf(b, sizeof b, "%d%%", (int)lroundf(a.soc)); th_set(m_soc, b); lv_obj_set_style_text_color(m_soc, theme_batt(a.soc), 0);
    snprintf(b, sizeof b, "%.1f V", a.volts); th_set(m_v, b); lv_obj_set_style_text_color(m_v, T.text, 0);
    snprintf(b, sizeof b, "%.1f A", a.amps); th_set(m_a, b); lv_obj_set_style_text_color(m_a, a.amps < 0 ? T.ok : T.text, 0);
    snprintf(b, sizeof b, "%+.1f kW", a.power_w / 1000.0f); th_set(m_kw, b); lv_obj_set_style_text_color(m_kw, a.power_w < 0 ? T.ok : T.power, 0);
    snprintf(b, sizeof b, "%.1f/%.0f Ah", a.cap_rem_ah, a.cap_set_ah); th_set(m_ah, b);
    int dmv = (int)lroundf(a.cdelta * 1000.0f);
    snprintf(b, sizeof b, "%d mV", dmv); th_set(m_delta, b);
    lv_obj_set_style_text_color(m_delta, dmv > 60 ? T.hot : dmv > 30 ? T.amber : T.ok, 0);
    snprintf(b, sizeof b, "HI %.3f  #%d", a.cmax, a.cmax_i + 1); th_set(m_hi, b);
    snprintf(b, sizeof b, "LO %.3f  #%d", a.cmin, a.cmin_i + 1); th_set(m_lo, b);
    static const char *tn[6] = { "M", "B", "T1", "T2", "T3", "T4" };
    int w = 0; b[0] = 0;
    for (int i = 0; i < 6; i++) {
        if (a.temp[i] == ANT_NO_TEMP) continue;
        char f[16];
        int n = snprintf(f, sizeof f, "%s%s %d\xC2\xB0", w ? "  " : "", tn[i], (int)lroundf(th_temp_unit((float)a.temp[i])));
        if (w + n > 30) break;   /* clip between fields, never mid-number */
        memcpy(b + w, f, n + 1); w += n;
    }
    th_set(m_temps, b);
    snprintf(b, sizeof b, "%dS LIVE", a.n_cells); th_set(m_status, b);
    bms_chip(P_CHG, "CHARGE", a.chg == 1, T.ok);
    bms_chip(P_DSG, "DISCHARGE", a.dsg == 1, T.ok);
    bms_chip(P_BAL, "BALANCE", a.bal != 0, T.blue);
    twotap_tick(&m_cmd[P_RST]);
}

/* ---------------------------------------------------------------- CELLS (section 14) */
#define CELL_MAX 30
static lv_obj_t *c_box[CELL_MAX], *c_lbl[CELL_MAX], *c_sum;
static lv_obj_t *cells_create(void)
{
    lv_obj_t *s = mk_page(PG_CELLS, true);
    c_sum = th_label(s, 48, 7, 540, 26, F20, T.text, L_, "");
    for (int i = 0; i < CELL_MAX; i++) {
        int c = i % 10, r = i / 10, x = 4 + 63 * c, y = 38 + 45 * r;
        lv_obj_t *t = th_card(s, x, y, 61, 42, T.surface, 7);
        char n[4]; snprintf(n, sizeof n, "%d", i + 1);
        th_label(t, 4, 1, 22, 14, &lv_font_montserrat_14, T.secondary, L_, n);
        c_lbl[i] = th_label(t, 0, 18, 61, 22, F20, T.text, C_, "--");
        c_box[i] = t;
    }
    return s;
}
static void cells_update(const telemetry_t *d)
{
    ant_data_t a;
    bool ant = ant_get_held(&a);
    int n = ant ? a.n_cells : d->n_cells;
    if (n > CELL_MAX) n = CELL_MAX;
    float hi = 0, lo = 99; int hi_i = -1, lo_i = -1;
    for (int i = 0; i < n; i++) {
        float v = ant ? a.cell_v[i] : d->cell_mv[i] / 1000.0f;
        if (v > 0.5f) { if (v > hi) { hi = v; hi_i = i; } if (v < lo) { lo = v; lo_i = i; } }
    }
    /* up to 20 cells: two tall rows (number and voltage no longer touch); 21-30: the 10 x 3 grid */
    static int rows_built = 3;
    int rows = n <= 20 ? 2 : 3;
    if (rows != rows_built) {
        int h = rows == 2 ? 63 : 42, pitch = rows == 2 ? 67 : 45;
        for (int i = 0; i < CELL_MAX; i++) {
            lv_obj_set_y(c_box[i], 38 + pitch * (i / 10));
            lv_obj_set_height(c_box[i], h);
            lv_obj_set_y(c_lbl[i], rows == 2 ? 30 : 18);
        }
        rows_built = rows;
    }
    int dmv = hi_i >= 0 ? (int)lroundf((hi - lo) * 1000) : 0;
    lv_color_t dcol = dmv > 60 ? T.hot : dmv > 30 ? T.amber : T.text;
    for (int i = 0; i < CELL_MAX; i++) {
        if (i >= n) { lv_obj_add_flag(c_box[i], LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_clear_flag(c_box[i], LV_OBJ_FLAG_HIDDEN);
        float v = ant ? a.cell_v[i] : d->cell_mv[i] / 1000.0f;
        if (v < 0.5f) { th_unknown(c_lbl[i]); lv_obj_set_style_border_width(c_box[i], 1, 0); lv_obj_set_style_border_color(c_box[i], T.outline, 0); continue; }
        char b[8]; int mv = (int)lroundf(v * 1000.0f);
        snprintf(b, sizeof b, "%d.%03d", mv / 1000, mv % 1000);
        th_set(c_lbl[i], b);
        bool low_cell = mv < 3300, is_lo = i == lo_i && dmv > 0, is_hi = i == hi_i && dmv > 0;
        lv_color_t oc = low_cell ? T.hot : (dmv > 30 && (is_lo || is_hi)) ? dcol : is_lo ? T.blue : is_hi ? T.amber : T.outline;
        lv_obj_set_style_border_width(c_box[i], (low_cell || is_lo || is_hi) ? 2 : 1, 0);
        lv_obj_set_style_border_color(c_box[i], oc, 0);
        lv_obj_set_style_text_color(c_lbl[i], low_cell ? T.hot : T.text, 0);
    }
    if (n == 0 || hi_i < 0) { th_set(c_sum, "no cell data: needs an ANT BMS or BeeLatch"); lv_obj_set_style_text_color(c_sum, T.muted, 0); }
    else {
        char h[96];
        snprintf(h, sizeof h, "%dS   HI %.3f #%d   LO %.3f #%d   DELTA %d mV", n, hi, hi_i + 1, lo, lo_i + 1, dmv);
        th_set(c_sum, h);
        lv_obj_set_style_text_color(c_sum, dcol, 0);
    }
}

/* ---------------------------------------------------------------- DATA (section 15) */
static lv_obj_t *x_src, *x_flt, *x_val[3][6];
static lv_obj_t *data_create(void)
{
    lv_obj_t *s = mk_page(PG_DATA, true);
    x_src = th_label(s, 48, 7, 340, 20, F14, T.text, L_, "");
    x_flt = th_label(s, 392, 7, 196, 20, F14, T.ok, L_, "");
    static const char *hd[3] = { "DRIVE", "POWER", "SYSTEM" };
    static const char *rows[3][6] = { { "SPEED", "GEAR", "CTRL", "REVERSE", "ASR", "TURBO" },
                                      { "PACK V", "BATTERY A", "POWER kW", "PHASE A", "SOC", "LOWEST V" },
                                      { "MOTOR", "ESC", "PACK T", "CELLS", "DELTA", "READY/STAND" } };
    for (int c = 0; c < 3; c++) {
        int x = 4 + c * 212;
        th_card(s, x, 30, 208, 139, T.surface, 10);
        th_label(s, x + 8, 34, 190, 18, F14, T.secondary, L_, hd[c]);
        for (int r = 0; r < 6; r++) {
            th_label(s, x + 8, 54 + r * 19, 100, 18, F14, T.secondary, L_, rows[c][r]);
            x_val[c][r] = th_label(s, x + 78, 52 + r * 19, 122, 20, F20, T.text, R_, "--");
        }
    }
    return s;
}
static void dv(lv_obj_t *l, const char *fmt, float v)
{
    if (isnan(v)) { th_unknown(l); return; }
    char b[24]; snprintf(b, sizeof b, fmt, v); th_set(l, b); lv_obj_set_style_text_color(l, T.text, 0);
}
static void ds(lv_obj_t *l, const char *t)
{
    if (!t) { th_unknown(l); return; }
    th_set(l, t); lv_obj_set_style_text_color(l, T.text, 0);
}
static void data_update(const telemetry_t *d)
{
    static const char *lk[] = { "DOWN", "SCAN", "CONNECTING", "LIVE" };
    static const char *gr[] = { NULL, "ECO", "DAILY", "SPORT" };
    bool up = d->link == LINK_UP, kmh = settings()->kmh;
    char b[64];
    snprintf(b, sizeof b, "SOURCE  %s  /  %s", d->source && d->source[0] ? d->source : "--", lk[d->link & 3]);
    th_set(x_src, b);
    char flt[96] = "";
    if (d->fault_bits) fardriver_fault_text(d->fault_bits, flt, sizeof flt);
    else if (d->check_engine == 1 || d->n_fault_codes > 0) {
        int n = snprintf(flt, sizeof flt, "%s", d->check_engine == 1 ? "CHECK ENGINE" : "");
        for (int i = 0; i < d->n_fault_codes && i < 8 && n < (int)sizeof flt - 8; i++)
            n += snprintf(flt + n, sizeof flt - n, " %s-%u", d->fault_codes[i] >= 148 ? "AL" : "ER", d->fault_codes[i]);
    }
    snprintf(b, sizeof b, "FAULTS  %s", flt[0] ? flt : "none");
    th_set(x_flt, b);
    lv_obj_set_style_text_color(x_flt, flt[0] ? T.hot : T.ok, 0);
    /* DRIVE */
    float spd = up ? d->speed_mph : NAN;
    dv(x_val[0][0], kmh ? "%.1f km/h" : "%.1f mph", isnan(spd) ? NAN : kmh ? spd * 1.609344f : spd);
    ds(x_val[0][1], up && d->gear > 0 && d->gear <= 3 ? gr[d->gear] : NULL);
    ds(x_val[0][2], settings_bike_name(settings()->bike));
    ds(x_val[0][3], up ? (d->reverse ? "YES" : "no") : NULL);
    char asr[12] = "ON";
    if (d->traction_on == 1 && d->traction_level > 0) snprintf(asr, sizeof asr, "ON %d", d->traction_level);
    ds(x_val[0][4], !up || d->traction_on < 0 ? NULL : d->traction_on == 1 ? asr : "OFF");
    ds(x_val[0][5], !up || d->turbo < 0 ? NULL : d->turbo == 2 ? "RUNNING" : d->turbo == 1 ? "ARMED" : "OFF");
    /* POWER */
    dv(x_val[1][0], "%.1f V", up ? d->pack_volts : NAN);
    dv(x_val[1][1], "%.1f A", up ? d->battery_amps : NAN);
    float kw = NAN;
    if (up && !isnan(d->watts)) kw = d->watts / 1000.0f;
    else if (up && !isnan(d->pack_volts) && !isnan(d->battery_amps)) kw = d->pack_volts * d->battery_amps / 1000.0f;
    dv(x_val[1][2], "%+.1f", kw);
    dv(x_val[1][3], "%.0f A", up ? d->phase_amps : NAN);
    dv(x_val[1][4], "%.0f %%", up ? d->battery_pct : NAN);
    dv(x_val[1][5], "%.1f V", stats_boot()->min_volts);
    /* SYSTEM */
    set_temp(x_val[2][0], up ? d->motor_temp_c : NAN, MOT_WARN_C, MOT_HOT_C);
    set_temp(x_val[2][1], up ? d->ctrl_temp_c : NAN, ESC_WARN_C, ESC_HOT_C);
    set_temp(x_val[2][2], up ? d->pack_temp_c : NAN, 0, 0);
    if (d->n_cells > 0) { snprintf(b, sizeof b, "%dS", d->n_cells); ds(x_val[2][3], b); } else ds(x_val[2][3], NULL);
    if (d->n_cells > 0 && d->cell_high_mv > 0) { snprintf(b, sizeof b, "%d mV", d->cell_high_mv - d->cell_low_mv); ds(x_val[2][4], b); } else ds(x_val[2][4], NULL);
    const char *rs = !up ? NULL : d->kickstand_down == 1 ? "STAND" : d->ready == 1 ? "READY" : d->ready == 0 ? "NOT READY" : NULL;
    ds(x_val[2][5], rs);
}

/* ---------------------------------------------------------------- public */
static void page_finish(lv_obj_t *s, int pg)
{
    ui_pages_home_btn(s);
    if (pg != PG_STATS && pg != PG_BMS && pg != PG_LAUNCH) {
        char b[8];
        snprintf(b, sizeof b, "%d/%d", pg + 1, PG_N);
        th_label(s, 600, 6, 34, 18, F14, T.muted, R_, b);
    }
}
static lv_obj_t *(*const k_create[PG_N])(void) = { NULL, big_create, temps_create, stats_create, range_create, launch_create, bms_create, cells_create, data_create, NULL };

void ui_pages_create(lv_obj_t *ride_scr)
{
    theme_load();
    s_pg[PG_RIDE] = ride_scr;
    ui_pages_attach(ride_scr);
    for (int p = PG_BIG; p <= PG_DATA; p++) { s_pg[p] = k_create[p](); page_finish(s_pg[p], p); }
    s_pg[PG_SETUP] = ui_setup_screen();
    ui_alerts_create();
    s_built_day = settings()->day;
}

static void rebuild_theme(void)
{
    theme_load();
    lv_obj_t *act = lv_scr_act();
    for (int p = PG_BIG; p <= PG_DATA; p++) {
        lv_obj_t *old = s_pg[p];
        s_pg[p] = k_create[p]();
        page_finish(s_pg[p], p);
        if (act == old) lv_scr_load(s_pg[p]);
        lv_obj_del(old);
    }
    lv_obj_t *old = s_pg[PG_SETUP];
    s_pg[PG_SETUP] = ui_setup_rebuild();
    if (act == old) lv_scr_load(s_pg[PG_SETUP]);
    lv_obj_del(old);
    ui_alerts_create();
    s_built_day = settings()->day;
}

void ui_pages_update(const telemetry_t *d)
{
    if (settings()->day != s_built_day) rebuild_theme();
    if (s_remote_pg >= 0) { int p = s_remote_pg; s_remote_pg = -1; go(p); }
    lv_obj_t *act = lv_scr_act();
    int cur = -1;
    for (int p = 0; p < PG_N; p++) if (act == s_pg[p]) cur = p;
    if (cur >= 0) s_cur = cur;
    if (cur != PG_BMS && cur != PG_CELLS && hud_bms_mode()) hud_set_bms_mode(false);   /* left via HOME / SETUP etc. */
    temps_update(d, cur == PG_TEMPS);   /* peaks run even when not shown */
    if (cur == PG_BIG) big_update(d);
    else if (cur == PG_STATS) stats_update();
    else if (cur == PG_RANGE) range_update();
    else if (cur == PG_LAUNCH) launch_update();
    else if (cur == PG_BMS) bms_update();
    else if (cur == PG_CELLS) cells_update(d);
    else if (cur == PG_DATA) data_update(d);
    else if (cur == PG_SETUP) ui_setup_refresh();
    ui_alerts_update(d);
}
