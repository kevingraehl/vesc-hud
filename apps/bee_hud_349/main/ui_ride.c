/*
 * RIDE page, 640x172 (BeeDash HUD Wide). Built to ChatGPT's UI spec
 * (AI_MAILBOX/2026-11-25_to-claude_beedash-hud-wide-ui.md, sections 4 and 6-9):
 *   y 0..25 state row (Bluetooth glyph, ride mode, ASR, READY/STAND), 26..147 riding data,
 *   148..171 the shared alert rail (ui_alerts.c, drawn on the top layer over every page).
 * Layouts A HERO, B RACE, C ENDURO (centre-zero regen/drive strip), D GAUGES, chosen in SETUP.
 * Unknown values are "--" in MUTED. The layout is rebuilt only when layout or theme changes.
 */
#include "ui_ride.h"
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "settings.h"
#include "ui_common.h"
#include "theme.h"
#include "ui_alerts.h"
#include "stats.h"
#include "ble_ant.h"
#include "ble_fardriver.h"
#include "ble_vesc.h"
#include "ble_beelatch.h"

LV_FONT_DECLARE(num_120);
LV_FONT_DECLARE(num_96);
LV_FONT_DECLARE(num_64);

static lv_obj_t *s_scr, *s_root;
static struct {
    lv_obj_t *spd, *spd_u, *kw, *kw_u, *kw_arc, *regen, *drive, *soc, *soc_bar, *soc_arc, *volts, *amps;
    lv_obj_t *mot, *esc, *pack, *pack_l;
    lv_obj_t *bt, *mode, *mode_l, *asr, *asr_l, *rdy, *rdy_l, *rev_line;
} w;
static int s_built_layout = -1;
static bool s_built_day;
static void (*s_setup_cb)(void);

void ui_ride_set_setup_cb(void (*cb)(void)) { s_setup_cb = cb; }
lv_obj_t *ui_ride_screen(void) { return s_scr; }
static void open_setup(lv_event_t *e) { if (ui_tap_ok() && s_setup_cb) s_setup_cb(); }

#define LBL(x, y, w_, h, f, c, a, t) th_label(s_root, x, y, w_, h, f, c, a, t)
#define VAL(x, y, w_, h, f, c, a)    th_value(s_root, x, y, w_, h, f, c, a)
#define L_ LV_TEXT_ALIGN_LEFT
#define C_ LV_TEXT_ALIGN_CENTER
#define R_ LV_TEXT_ALIGN_RIGHT

static lv_obj_t *arc(int x, int y, int wd, int h)
{
    lv_obj_t *a = lv_arc_create(s_root);
    int d = wd < (int)(h * 1.3f) ? wd : (int)(h * 1.3f);
    lv_obj_set_size(a, d, d);
    lv_obj_set_pos(a, x + (wd - d) / 2, y);
    lv_arc_set_bg_angles(a, 160, 20);   /* 220 degrees */
    lv_arc_set_range(a, 0, 100);
    lv_arc_set_value(a, 0);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(a, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_width(a, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(a, T.outline, LV_PART_MAIN);
    lv_obj_set_style_pad_all(a, 0, 0);
    return a;
}

static void build_a(void)   /* section 6 */
{
    LBL(12, 31, 132, 18, &lv_font_montserrat_14, T.secondary, L_, "POWER");
    w.kw = VAL(12, 45, 132, 61, &num_64, T.power, R_);
    w.kw_u = LBL(12, 108, 132, 20, &lv_font_montserrat_14, T.secondary, R_, "kW");
    w.spd = VAL(156, 18, 274, 111, &num_120, T.text, C_);
    w.spd_u = LBL(226, 124, 134, 20, &lv_font_montserrat_14, T.secondary, C_, "MPH");
    w.soc = VAL(448, 29, 102, 50, &lv_font_montserrat_48, T.ok, R_);
    w.volts = VAL(554, 46, 74, 24, &lv_font_montserrat_20, T.secondary, R_);
    w.soc_bar = th_bar(s_root, 448, 80, 180, 9);
    LBL(448, 96, 68, 18, &lv_font_montserrat_14, T.secondary, L_, "MOTOR");
    w.mot = VAL(516, 92, 52, 28, &lv_font_montserrat_24, T.text, R_);
    LBL(448, 122, 68, 18, &lv_font_montserrat_14, T.secondary, L_, "ESC");
    w.esc = VAL(516, 118, 52, 28, &lv_font_montserrat_24, T.text, R_);
    w.pack_l = LBL(574, 96, 54, 18, &lv_font_montserrat_14, T.secondary, R_, "PACK");
    w.pack = VAL(574, 116, 54, 24, &lv_font_montserrat_20, T.text, R_);
}

static void build_b(void)   /* section 7 */
{
    w.spd = VAL(20, 22, 260, 105, &num_120, T.text, C_);
    w.spd_u = LBL(96, 123, 108, 20, &lv_font_montserrat_14, T.secondary, C_, "MPH");
    th_card(s_root, 304, 5, 160, 77, T.surface, 10);
    LBL(314, 9, 140, 18, &lv_font_montserrat_14, T.secondary, L_, "POWER");
    w.kw = VAL(314, 26, 112, 49, &lv_font_montserrat_48, T.power, R_);
    w.kw_u = LBL(428, 52, 30, 18, &lv_font_montserrat_14, T.secondary, L_, "kW");
    th_card(s_root, 470, 5, 166, 77, T.surface, 10);
    LBL(480, 9, 146, 18, &lv_font_montserrat_14, T.secondary, L_, "BATTERY");
    w.soc = VAL(480, 25, 146, 43, &lv_font_montserrat_40, T.ok, L_);
    w.soc_bar = th_bar(s_root, 480, 69, 146, 7);
    th_card(s_root, 304, 87, 160, 58, T.surface, 10);
    LBL(314, 92, 66, 18, &lv_font_montserrat_14, T.secondary, L_, "MOTOR");
    w.mot = VAL(314, 110, 66, 30, &lv_font_montserrat_24, T.text, L_);
    LBL(388, 92, 66, 18, &lv_font_montserrat_14, T.secondary, L_, "ESC");
    w.esc = VAL(388, 110, 66, 30, &lv_font_montserrat_24, T.text, L_);
    th_card(s_root, 470, 87, 166, 58, T.surface, 10);
    LBL(480, 92, 68, 18, &lv_font_montserrat_14, T.secondary, L_, "VOLTS");
    w.volts = VAL(480, 111, 68, 28, &lv_font_montserrat_20, T.text, L_);
    LBL(556, 92, 70, 18, &lv_font_montserrat_14, T.secondary, L_, "AMPS");
    w.amps = VAL(556, 111, 70, 28, &lv_font_montserrat_20, T.text, L_);
}

static void build_c(void)   /* section 8: ENDURO */
{
    LBL(140, 4, 72, 18, &lv_font_montserrat_14, T.ok, R_, "REGEN");
    lv_obj_t *tr = th_card(s_root, 218, 6, 316, 14, T.outline, 7);
    lv_obj_set_style_border_width(tr, 0, 0);
    w.regen = th_card(s_root, 297, 6, 0, 14, T.ok, 7);
    lv_obj_set_style_border_width(w.regen, 0, 0);
    w.drive = th_card(s_root, 298, 6, 0, 14, T.power, 7);
    lv_obj_set_style_border_width(w.drive, 0, 0);
    lv_obj_t *z = th_card(s_root, 296, 4, 2, 18, T.secondary, 0);
    lv_obj_set_style_border_width(z, 0, 0);
    w.kw = VAL(536, 2, 62, 22, &lv_font_montserrat_20, T.power, R_);   /* left of the gear (602) */
    w.kw_u = LBL(536, 22, 62, 14, &lv_font_montserrat_14, T.secondary, R_, "kW");
    w.spd = VAL(16, 31, 276, 102, &num_96, T.text, C_);
    w.spd_u = LBL(16, 124, 80, 20, &lv_font_montserrat_14, T.secondary, L_, "MPH");
    w.soc = VAL(438, 34, 190, 50, &lv_font_montserrat_48, T.ok, R_);
    w.volts = VAL(516, 84, 112, 22, &lv_font_montserrat_20, T.secondary, R_);
    w.soc_bar = th_bar(s_root, 420, 110, 208, 9);
    th_card(s_root, 370, 125, 258, 21, T.surface, 9);
    LBL(382, 128, 40, 16, &lv_font_montserrat_14, T.secondary, L_, "MOT");
    w.mot = VAL(420, 125, 70, 21, &lv_font_montserrat_20, T.text, L_);
    LBL(506, 128, 40, 16, &lv_font_montserrat_14, T.secondary, L_, "ESC");
    w.esc = VAL(542, 125, 76, 21, &lv_font_montserrat_20, T.text, L_);
}

static void build_d(void)   /* section 9 */
{
    w.kw_arc = arc(16, 22, 158, 120);
    w.kw = VAL(42, 57, 106, 50, &lv_font_montserrat_40, T.power, C_);
    w.kw_u = LBL(58, 108, 74, 20, &lv_font_montserrat_14, T.secondary, C_, "kW");
    w.spd = VAL(210, 19, 220, 101, &num_96, T.text, C_);
    w.spd_u = LBL(266, 111, 108, 20, &lv_font_montserrat_14, T.secondary, C_, "MPH");
    w.soc_arc = arc(466, 22, 158, 120);
    w.soc = VAL(486, 57, 118, 50, &lv_font_montserrat_40, T.ok, C_);
    w.volts = VAL(506, 108, 78, 20, &lv_font_montserrat_14, T.secondary, C_);
    th_card(s_root, 194, 127, 252, 19, T.surface, 9);
    LBL(206, 129, 40, 16, &lv_font_montserrat_14, T.secondary, L_, "MOT");
    w.mot = VAL(242, 127, 70, 19, &lv_font_montserrat_20, T.text, L_);
    LBL(330, 129, 40, 16, &lv_font_montserrat_14, T.secondary, L_, "ESC");
    w.esc = VAL(366, 127, 70, 19, &lv_font_montserrat_20, T.text, L_);
}

static lv_obj_t *chip(int x, int y, int wd, int h, lv_obj_t **lbl)
{
    lv_obj_t *c = th_card(s_root, x, y, wd, h, T.surface, 7);
    *lbl = th_label(c, 0, 2, wd, h - 4, &lv_font_montserrat_14, T.secondary, C_, "");
    return c;
}

static void rebuild(void)
{
    theme_load();
    if (s_root) lv_obj_del(s_root);
    memset(&w, 0, sizeof w);
    lv_obj_set_style_bg_color(s_scr, T.bg, 0);
    s_root = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_root);
    lv_obj_set_size(s_root, 640, 172);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(s_root, LV_OBJ_FLAG_CLICKABLE);   /* long-press / swipe fall through to the screen */
    int L = settings()->layout & 3;
    switch (L) {
    case 0: build_a(); break;
    case 1: build_b(); break;
    case 2: build_c(); break;
    default: build_d(); break;
    }
    /* section 4: state row */
    w.bt = th_label(s_root, 4, 1, 22, 24, &lv_font_montserrat_20, T.search, C_, LV_SYMBOL_BLUETOOTH);
    w.mode = chip(28, 2, 76, 22, &w.mode_l);
    w.asr = chip(108, 2, 78, 22, &w.asr_l);
    w.rdy = chip(190, 2, 104, 22, &w.rdy_l);
    if (L == 2) { lv_obj_add_flag(w.rdy, LV_OBJ_FLAG_HIDDEN); lv_obj_set_width(w.asr, 30); }   /* C: strip starts at x 140 */
    w.rev_line = th_card(s_root, 0, 25, 640, 3, T.amber, 0);
    lv_obj_set_style_border_width(w.rev_line, 0, 0);
    lv_obj_add_flag(w.rev_line, LV_OBJ_FLAG_HIDDEN);
    /* gear: (602,2,34,32), hit box (596,0,44,42) */
    lv_obj_t *g = lv_btn_create(s_root);
    lv_obj_set_style_pad_all(g, 0, 0);
    lv_obj_set_pos(g, 602, 2);
    lv_obj_set_size(g, 34, 32);
    lv_obj_set_style_radius(g, 7, 0);
    lv_obj_set_style_shadow_width(g, 0, 0);
    lv_obj_set_style_bg_color(g, T.surface, 0);
    lv_obj_set_style_border_width(g, 1, 0);
    lv_obj_set_style_border_color(g, T.outline, 0);
    lv_obj_set_ext_click_area(g, 6);
    th_label(g, 0, 5, 34, 24, &lv_font_montserrat_20, T.secondary, C_, LV_SYMBOL_SETTINGS);
    lv_obj_add_event_cb(g, open_setup, LV_EVENT_PRESSED, NULL);
    s_built_layout = L;
    s_built_day = settings()->day;
}

void ui_ride_create(lv_obj_t *scr)
{
    s_scr = scr;
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(scr, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(scr, open_setup, LV_EVENT_LONG_PRESSED, NULL);
    rebuild();
}

/* ------------------------------------------------------------------ update */
static void setf(lv_obj_t *l, const char *fmt, float v, lv_color_t c)
{
    if (!l) return;
    if (isnan(v)) { th_unknown(l); return; }
    char b[24];
    snprintf(b, sizeof b, fmt, v);
    th_set(l, b);
    lv_obj_set_style_text_color(l, c, 0);
}
static void set_temp(lv_obj_t *l, float c, float warn, float hot)
{
    if (!l) return;
    if (isnan(c)) { th_unknown(l); return; }
    char b[16];
    snprintf(b, sizeof b, "%d\xC2\xB0", (int)lroundf(th_temp_unit(c)));
    th_set(l, b);
    lv_obj_set_style_text_color(l, theme_temp(c, warn, hot), 0);
}
static void set_chip(lv_obj_t *c, lv_obj_t *l, const char *t, lv_color_t col, lv_color_t outline)
{
    if (!t) { lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN); return; }
    lv_obj_clear_flag(c, LV_OBJ_FLAG_HIDDEN);
    th_set(l, t);
    lv_obj_set_style_text_color(l, col, 0);
    lv_obj_set_style_border_color(c, outline, 0);
}

void ui_ride_update(const telemetry_t *d, const char *ip, const char *ble_note)
{
    (void)ip; (void)ble_note;
    hud_settings_t *st = settings();
    if (st->layout != s_built_layout || st->day != s_built_day) rebuild();
    bool kmh = st->kmh, up = d->link == LINK_UP;
    uint32_t tick = lv_tick_get();

    /* speed */
    float spd = up ? d->speed_mph : NAN;
    if (!isnan(spd) && kmh) spd *= 1.609344f;
    setf(w.spd, "%.0f", spd, T.text);
    th_set(w.spd_u, kmh ? "KM/H" : "MPH");

    /* battery */
    float soc, volts;
    hud_batt(d, &soc, &volts);
    lv_color_t bc = theme_batt(soc);
    bool low_flash = !isnan(soc) && soc <= 15.0f && ((tick / 500) & 1);
    if (isnan(soc)) th_unknown(w.soc);
    else {
        char b[12];
        snprintf(b, sizeof b, "%d%%", (int)lroundf(soc));
        th_set(w.soc, b);
        lv_obj_set_style_text_color(w.soc, low_flash ? T.bg : bc, 0);   /* <=15 %: percent text flashes 1 Hz */
    }
    th_bar_set(w.soc_bar, isnan(soc) ? 0 : (int)lroundf(soc), bc);
    if (w.soc_arc) { lv_arc_set_value(w.soc_arc, isnan(soc) ? 0 : (int)lroundf(soc)); lv_obj_set_style_arc_color(w.soc_arc, bc, LV_PART_INDICATOR); }
    if (w.volts) {
        if (isnan(volts)) th_unknown(w.volts);
        else { char b[16]; snprintf(b, sizeof b, st->layout == 1 ? "%.1f" : "%.1f V", volts);
               th_set(w.volts, b); lv_obj_set_style_text_color(w.volts, st->layout == 1 ? T.text : T.secondary, 0); }
    }
    if (w.amps) setf(w.amps, "%.0f", up ? d->battery_amps : NAN, up && d->battery_amps < 0 ? T.ok : T.text);

    /* power: + drive (POWER), - regen (OK); fixed scale, no per-frame rescaling */
    float kw = NAN;
    if (up && !isnan(d->watts)) kw = d->watts / 1000.0f;
    else if (up && !isnan(d->pack_volts) && !isnan(d->battery_amps)) kw = d->pack_volts * d->battery_amps / 1000.0f;
    lv_color_t kc = !isnan(kw) && kw < 0 ? T.ok : T.power;
    if (st->layout == 2) setf(w.kw, "%+.1f", kw, kc);
    else setf(w.kw, "%.1f", isnan(kw) ? NAN : fabsf(kw), kc);
    const float max_drive = 20.0f, max_regen = 5.0f;   /* kW full scale (stable, not auto-rescaled) */
    if (w.drive) {
        int dw = (!isnan(kw) && kw > 0) ? (int)lroundf(fminf(kw / max_drive, 1.0f) * 236) : 0;
        int rw = (!isnan(kw) && kw < 0) ? (int)lroundf(fminf(-kw / max_regen, 1.0f) * 79) : 0;
        lv_obj_set_width(w.drive, dw);
        lv_obj_set_x(w.regen, 297 - rw);
        lv_obj_set_width(w.regen, rw);
    }
    if (w.kw_arc) {
        int pct = isnan(kw) ? 0 : (int)lroundf(fminf(fabsf(kw) / max_drive, 1.0f) * 100);
        lv_arc_set_value(w.kw_arc, pct);
        lv_obj_set_style_arc_color(w.kw_arc, kc, LV_PART_INDICATOR);
    }

    /* temps */
    set_temp(w.mot, up ? d->motor_temp_c : NAN, MOT_WARN_C, MOT_HOT_C);
    set_temp(w.esc, up ? d->ctrl_temp_c : NAN, ESC_WARN_C, ESC_HOT_C);
    if (w.pack) {   /* no pack threshold confirmed: TEXT; hidden when unsupported */
        bool has = up && !isnan(d->pack_temp_c);
        if (has) {
            lv_obj_clear_flag(w.pack, LV_OBJ_FLAG_HIDDEN); lv_obj_clear_flag(w.pack_l, LV_OBJ_FLAG_HIDDEN);
            char b[12]; snprintf(b, sizeof b, "%d\xC2\xB0", (int)lroundf(th_temp_unit(d->pack_temp_c)));
            th_set(w.pack, b); lv_obj_set_style_text_color(w.pack, T.text, 0);
        } else { lv_obj_add_flag(w.pack, LV_OBJ_FLAG_HIDDEN); lv_obj_add_flag(w.pack_l, LV_OBJ_FLAG_HIDDEN); }
    }

    /* state row */
    bool link = fardriver_state() == FD_CONNECTED || vesc_state() == VESC_CONNECTED ||
                beelatch_state() == BL_CONNECTED || ant_state() == ANT_CONNECTED;
    lv_obj_set_style_text_color(w.bt, !st->bt_on ? T.off : link ? T.blue : ((tick / 625) & 1) ? T.search : T.bg, 0);
    static const char *gn[] = { NULL, "ECO", "DAILY", "SPORT" };
    const char *mode = !up ? NULL : d->reverse ? "REV" : (d->gear > 0 && d->gear <= 3) ? gn[d->gear] : NULL;
    if (!st->auto_on && st->bt_on && !up) mode = "AUTO OFF";
    bool rev = mode && !strcmp(mode, "REV");
    set_chip(w.mode, w.mode_l, mode, rev ? T.amber : T.secondary, rev ? T.amber : T.outline);
    if (up && d->reverse) lv_obj_clear_flag(w.rev_line, LV_OBJ_FLAG_HIDDEN); else lv_obj_add_flag(w.rev_line, LV_OBJ_FLAG_HIDDEN);
    char asr[12] = "";
    if (up && d->traction_on == 1) { if (d->traction_level > 0) snprintf(asr, sizeof asr, "ASR %d", d->traction_level); else snprintf(asr, sizeof asr, "ASR"); }
    else if (up && d->traction_on == 0) snprintf(asr, sizeof asr, "ASR OFF");
    set_chip(w.asr, w.asr_l, asr[0] && settings()->layout != 2 ? asr : NULL, up && d->traction_on == 1 ? T.ok : T.muted, T.outline);
    const char *rdy = NULL;   /* only when the controller reports it; never guessed */
    if (up && d->kickstand_down == 1) rdy = "STAND";
    else if (up && d->ready == 1) rdy = "READY";
    else if (up && d->ready == 0) rdy = "NOT READY";
    set_chip(w.rdy, w.rdy_l, settings()->layout != 2 ? rdy : NULL, rdy && !strcmp(rdy, "READY") ? T.ok : T.amber, T.outline);
}
