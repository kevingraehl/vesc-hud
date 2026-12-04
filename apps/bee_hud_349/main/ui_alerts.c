#include "ui_alerts.h"
#include <stdio.h>
#include "theme.h"
#include "settings.h"
#include "ble_ant.h"
#include "remote.h"

#define ALERT_BATT_C   55.0f   /* family limits (UI lead 2026-11-18) */
#define ALERT_CELL_MV  3300
#define ALERT_PACK_PCT 15.0f

enum { A_CEL = 0, A_HOT, A_CELL, A_LOW, A_TURBO, A_REM, A_N };
/* REMOTE (2026-12-03): shown while a remote support session is live, so the customer always knows */
static const short k_box[A_N][4] = { { 4, 149, 120, 22 }, { 128, 149, 108, 22 }, { 240, 149, 86, 22 }, { 330, 149, 110, 22 },
                                     { 444, 149, 104, 22 }, { 552, 149, 84, 22 } };
static const char *k_txt[A_N] = { "CHECK ENGINE", "BATTERY HOT", "LOW CELL", "LOW BATTERY", "TURBO", "REMOTE" };
static lv_obj_t *s_rail, *s_chip[A_N], *s_lbl[A_N];

void hud_batt(const telemetry_t *d, float *soc, float *volts)
{
    bool up = d->link == LINK_UP;
    *soc = up ? d->battery_pct : NAN;
    *volts = up ? d->pack_volts : NAN;
    ant_data_t a;
    if (settings()->volts_bms && ant_get(&a) && a.valid) { *soc = a.soc; *volts = a.volts; }
}

void ui_alerts_create(void)
{
    if (s_rail) lv_obj_del(s_rail);
    s_rail = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(s_rail);
    lv_obj_set_pos(s_rail, 0, 148);
    lv_obj_set_size(s_rail, 640, 24);
    lv_obj_clear_flag(s_rail, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(s_rail, LV_OBJ_FLAG_SCROLLABLE);
    for (int i = 0; i < A_N; i++) {
        lv_obj_t *c = lv_obj_create(s_rail);
        lv_obj_remove_style_all(c);
        lv_obj_set_pos(c, k_box[i][0], k_box[i][1] - 148);
        lv_obj_set_size(c, k_box[i][2], k_box[i][3]);
        lv_obj_set_style_radius(c, 7, 0);
        lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(c, 1, 0);
        lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE);
        s_lbl[i] = th_label(c, 0, 3, k_box[i][2], 18, &lv_font_montserrat_14, T.text, LV_TEXT_ALIGN_CENTER, k_txt[i]);
        lv_obj_add_flag(c, LV_OBJ_FLAG_HIDDEN);
        s_chip[i] = c;
    }
}

static void chip(int i, bool on, lv_color_t fill, lv_color_t text, lv_color_t outline, bool pulse, bool fade)
{
    if (!on) { lv_obj_add_flag(s_chip[i], LV_OBJ_FLAG_HIDDEN); return; }
    lv_obj_clear_flag(s_chip[i], LV_OBJ_FLAG_HIDDEN);
    uint32_t t = lv_tick_get();
    lv_obj_set_style_bg_color(s_chip[i], fill, 0);
    lv_obj_set_style_bg_opa(s_chip[i], fade && ((t / 500) & 1) ? LV_OPA_60 : LV_OPA_COVER, 0);   /* 1 Hz, text stays */
    lv_obj_set_style_border_color(s_chip[i], outline, 0);
    lv_obj_set_style_border_width(s_chip[i], pulse && ((t / 250) & 1) ? 2 : 1, 0);              /* 2 Hz outline pulse */
    lv_obj_set_style_text_color(s_lbl[i], text, 0);
}

void ui_alerts_update(const telemetry_t *d)
{
    if (!s_rail) return;
    bool up = d->link == LINK_UP;
    float soc, volts;
    hud_batt(d, &soc, &volts);
    lv_color_t rf = T.day ? lv_color_hex(0xFFD8D3) : lv_color_hex(0x3A0B0B);
    lv_color_t rt = T.day ? lv_color_hex(0x750000) : lv_color_hex(0xFFFFFF);
    /* independent conditions, never an else-if priority chain */
    chip(A_CEL,  up && d->check_engine == 1, rf, rt, T.hot, true, false);
    chip(A_HOT,  up && !isnan(d->pack_temp_c) && d->pack_temp_c >= ALERT_BATT_C, rf, rt, T.hot, true, false);
    chip(A_CELL, up && d->cell_low_mv > 0 && d->cell_low_mv < ALERT_CELL_MV, rf, rt, T.hot, true, false);
    chip(A_LOW,  !isnan(soc) && soc <= ALERT_PACK_PCT, rf, rt, T.hot, false, true);
    bool tr = up && d->turbo == 2, ta = up && d->turbo == 1;
    if (tr) chip(A_TURBO, true, T.day ? lv_color_hex(0xFFF1A8) : lv_color_hex(0x3B3000), T.day ? lv_color_hex(0x4A3500) : T.text, T.power, false, true);
    else chip(A_TURBO, ta, T.day ? lv_color_hex(0xFFE0B2) : lv_color_hex(0x352000), T.day ? lv_color_hex(0x5A2800) : T.text, T.amber, false, false);
    th_set(s_lbl[A_TURBO], ta ? "TURBO ARMED" : "TURBO");
    hud_rs_state_t rs = hud_remote_state();
    chip(A_REM, rs == HR_LIVE || rs == HR_WAITING, T.day ? lv_color_hex(0xD6E8FF) : lv_color_hex(0x0B2140),
         T.day ? lv_color_hex(0x0A3A80) : T.text, T.blue, false, rs == HR_WAITING);
}
