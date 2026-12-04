/*
 * SETUP, page 8/8: a 3 x 4 grid of 194 x 34 cells (ChatGPT UI spec section 16).
 *   CONTROLLER   BLUETOOTH    DONE | REMOTE   (REMOTE = EMG remote support, 2026-12-03)
 *   RIDE LAYOUT  THEME        UNITS
 *   BRIGHTNESS   SCREEN       BATTERY %
 *   WHEEL - +    POLES - +    DEVICES
 * One tap per change, saved at once. Bluetooth on/off needs a restart (DONE says RESTART).
 * Auto-connect is no longer a SETUP toggle: a stray tap turned it off on 2026-11-25 and the
 * screen looked broken. BOOT held at power-up turns it back on (main.c).
 * Everything stays read-only to the controller.
 */
#include "ui_setup.h"
#include <stdio.h>
#include <string.h>
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "settings.h"
#include "theme.h"
#include "ui_ble.h"
#include "ui_pages.h"
#include "ui_common.h"
#include "ui_remote.h"
#include "remote.h"

#define L_ LV_TEXT_ALIGN_LEFT
#define C_ LV_TEXT_ALIGN_CENTER
#define R_ LV_TEXT_ALIGN_RIGHT
#define F14 (&lv_font_montserrat_14)
#define F20 (&lv_font_montserrat_20)

static const int k_bikes[4] = { BIKE_FARDRIVER, BIKE_VESC, BIKE_TORP, BIKE_SURRON };
static const char *k_bike_nm[4] = { "FARDRIVER", "VESC", "TORP", "BEELATCH" };
enum { S_CTRL = 0, S_BT, S_DONE, S_LAYOUT, S_THEME, S_UNITS, S_BRIGHT, S_FLIP, S_BATT, S_WHEEL, S_POLES, S_DEV, S_REM, S_N };   /* S_REM shares the DONE slot */
static lv_obj_t *s_scr, *s_val[S_N], *s_cell[S_N];
static bool s_boot_bt, s_have_boot;

static bool needs_restart(void) { return settings()->bt_on != s_boot_bt; }

static void restart_task(void *arg) { vTaskDelay(pdMS_TO_TICKS(400)); esp_restart(); }

static void tap(lv_event_t *e)
{
    if (!ui_tap_ok()) return;
    hud_settings_t *st = settings();
    int k = (int)(intptr_t)lv_event_get_user_data(e);
    switch (k) {
    case S_CTRL: {
        int i = 0;
        for (int j = 0; j < 4; j++) if (k_bikes[j] == st->bike) i = j;
        st->bike = (uint8_t)k_bikes[(i + 1) % 4];
        hud_apply_modes(true);
        break;
    }
    case S_BT: st->bt_on = !st->bt_on; break;
    case S_DONE:
        settings_save();
        if (needs_restart()) { lv_label_set_text(s_val[S_DONE], "RESTARTING"); xTaskCreate(restart_task, "rst", 3072, NULL, 5, NULL); return; }
        ui_pages_go_home();
        return;
    case S_LAYOUT: st->layout = (uint8_t)((st->layout + 1) & 3); break;
    case S_THEME: st->day = !st->day; break;                    /* every page is rebuilt on the next refresh */
    case S_UNITS:                                                /* MPH+F -> KMH+C -> MPH+C -> KMH+F */
        if (!st->kmh && st->temp_f) { st->kmh = true; st->temp_f = false; }
        else if (st->kmh && !st->temp_f) { st->kmh = false; }
        else if (!st->kmh && !st->temp_f) { st->kmh = true; st->temp_f = true; }
        else { st->kmh = false; st->temp_f = true; }
        break;
    case S_BRIGHT:   /* step down gently from full, wrap to full; never below the 40 % floor */
        st->bright = st->bright <= HUD_BRIGHT_MIN ? 100 : st->bright > 80 ? 80 : st->bright > 60 ? 60 : HUD_BRIGHT_MIN;
        hud_apply_bright();
        break;
    case S_FLIP: st->flip = !st->flip; ui_guard(); lv_obj_invalidate(lv_scr_act()); break;
    case S_BATT: st->volts_bms = !st->volts_bms; hud_apply_modes(true); break;
    case S_DEV: settings_save(); ui_ble_open(); return;
    case S_REM: settings_save(); ui_remote_open(); return;
    default: break;
    }
    if (k != S_BT) settings_save();
    ui_setup_refresh();
}

static void step(lv_event_t *e)   /* wheel / poles - + */
{
    if (!ui_tap_ok()) return;
    hud_settings_t *st = settings();
    int v = (int)(intptr_t)lv_event_get_user_data(e), b = st->bike;
    if (b != BIKE_FARDRIVER && b != BIKE_VESC) return;
    if (v == -5 || v == 5) { int m = st->wheel_mm[b] + v; st->wheel_mm[b] = (uint16_t)(m < 50 ? 50 : m > 1000 ? 1000 : m); }
    else { int p = st->poles[b] + v; st->poles[b] = (uint8_t)(p < 1 ? 1 : p > 60 ? 60 : p); }
    settings_save();
    ui_setup_refresh();
}

static lv_obj_t *cell(int i, const char *label, bool whole_tap)
{
    static const short cx[3] = { 46, 244, 442 }, ry[4] = { 3, 45, 87, 129 };   /* full height: 4 x 40 */
    int x = cx[i % 3], y = ry[i / 3];
    lv_obj_t *c;
    if (whole_tap) {
        c = lv_btn_create(s_scr);
        lv_obj_set_style_pad_all(c, 0, 0);
        lv_obj_set_style_shadow_width(c, 0, 0);
        lv_obj_add_event_cb(c, tap, LV_EVENT_CLICKED, (void *)(intptr_t)i);
    } else {
        c = lv_obj_create(s_scr);
        lv_obj_remove_style_all(c);
        lv_obj_clear_flag(c, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    }
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, 194, 40);
    lv_obj_set_style_bg_color(c, T.surface, 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(c, 7, 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_border_color(c, T.outline, 0);
    lv_obj_set_style_pad_all(c, 0, 0);
    if (label && label[0]) th_label(c, 8, 11, 100, 18, F14, T.secondary, L_, label);
    s_cell[i] = c;
    return c;
}
static lv_obj_t *small_btn(lv_obj_t *p, int x, const char *t, int v)
{
    lv_obj_t *b = lv_btn_create(p);
    lv_obj_set_style_pad_all(b, 0, 0);
    lv_obj_set_pos(b, x, 3);
    lv_obj_set_size(b, 32, 34);
    lv_obj_set_style_radius(b, 6, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_bg_color(b, T.surface2, 0);
    lv_obj_set_ext_click_area(b, 3);
    th_label(b, 0, 4, 30, 22, F20, T.text, C_, t);
    lv_obj_add_event_cb(b, step, LV_EVENT_CLICKED, (void *)(intptr_t)v);
    return b;
}

static lv_obj_t *build(void)
{
    theme_load();
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, T.bg, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);
    ui_pages_attach(s_scr);
    ui_pages_home_btn(s_scr);
    static const char *lab[S_REM] = { "CTRL", "BLUETOOTH", "", "LAYOUT", "THEME", "UNITS",
                                      "BRIGHT", "SCREEN", "BATTERY %", "WHEEL", "POLES", "DEVICES" };
    for (int i = 0; i < S_REM; i++) {
        bool steps = i == S_WHEEL || i == S_POLES;
        lv_obj_t *c = cell(i, lab[i], !steps);
        if (i == S_DONE) s_val[i] = th_label(c, 0, 9, 194, 24, F20, T.text, C_, "DONE");
        else if (steps) {
            small_btn(c, 80, "-", i == S_WHEEL ? -5 : -1);
            s_val[i] = th_label(c, 112, 9, 48, 24, F20, T.text, C_, "--");
            small_btn(c, 162, "+", i == S_WHEEL ? 5 : 1);
            if (i == S_POLES) lv_obj_set_width(lv_obj_get_child(c, 0), 70);
        } else s_val[i] = th_label(c, i == S_CTRL ? 48 : 84, 9, i == S_CTRL ? 138 : 102, 24, F20, T.text, R_, "");
    }
    /* DONE gives half its slot to REMOTE (customer-started remote support) */
    lv_obj_set_width(s_cell[S_DONE], 95);
    lv_obj_set_width(s_val[S_DONE], 95);
    lv_obj_t *r = lv_btn_create(s_scr);
    lv_obj_set_style_pad_all(r, 0, 0);
    lv_obj_set_style_shadow_width(r, 0, 0);
    lv_obj_set_pos(r, 541, 3);
    lv_obj_set_size(r, 95, 40);
    lv_obj_set_style_bg_color(r, T.surface, 0);
    lv_obj_set_style_radius(r, 7, 0);
    lv_obj_set_style_border_width(r, 1, 0);
    lv_obj_set_style_border_color(r, T.outline, 0);
    lv_obj_add_event_cb(r, tap, LV_EVENT_CLICKED, (void *)(intptr_t)S_REM);
    s_cell[S_REM] = r;
    s_val[S_REM] = th_label(r, 0, 11, 95, 18, F14, T.text, C_, "REMOTE");
    ui_setup_refresh();
    return s_scr;
}

void ui_setup_refresh(void)
{
    if (!s_scr) return;
    hud_settings_t *st = settings();
    char b[24];
    const char *bn = "--";
    for (int j = 0; j < 4; j++) if (k_bikes[j] == st->bike) bn = k_bike_nm[j];
    th_set(s_val[S_CTRL], bn);
    th_set(s_val[S_BT], needs_restart() ? "RESTART" : st->bt_on ? "ON" : "OFF");
    lv_obj_set_style_text_color(s_val[S_BT], !st->bt_on ? T.hot : T.blue, 0);
    th_set(s_val[S_DONE], needs_restart() ? "RESTART" : "DONE");
    static const char *lay[4] = { "A HERO", "B RACE", "C ENDURO", "D GAUGES" };
    th_set(s_val[S_LAYOUT], lay[st->layout & 3]);
    th_set(s_val[S_THEME], st->day ? "DAY" : "NIGHT");
    snprintf(b, sizeof b, "%s / \xC2\xB0%s", st->kmh ? "KM/H" : "MPH", st->temp_f ? "F" : "C");
    th_set(s_val[S_UNITS], b);
    snprintf(b, sizeof b, "%d%%", st->bright); th_set(s_val[S_BRIGHT], b);
    th_set(s_val[S_FLIP], st->flip ? "FLIP 180" : "NORMAL");
    th_set(s_val[S_BATT], st->volts_bms ? "ANT BMS" : "CTRL");
    int bk = st->bike;
    bool cfg = bk == BIKE_FARDRIVER || bk == BIKE_VESC;
    if (cfg) { snprintf(b, sizeof b, "%d", st->wheel_mm[bk]); th_set(s_val[S_WHEEL], b); snprintf(b, sizeof b, "%d", st->poles[bk]); th_set(s_val[S_POLES], b); }
    else { th_set(s_val[S_WHEEL], "CTRL"); th_set(s_val[S_POLES], "--"); }
    th_set(s_val[S_DEV], st->auto_on ? "AUTO" : "MANUAL");
    hud_rs_state_t rs = hud_remote_state();
    bool on = rs == HR_OPENING || rs == HR_WAITING || rs == HR_LIVE;
    th_set(s_val[S_REM], rs == HR_LIVE ? "REMOTE ON" : "REMOTE");
    lv_obj_set_style_text_color(s_val[S_REM], on ? T.blue : T.text, 0);
}

void ui_setup_create(void)
{
    if (!s_have_boot) { s_boot_bt = settings()->bt_on; s_have_boot = true; }
    build();
}
lv_obj_t *ui_setup_screen(void) { return s_scr; }
lv_obj_t *ui_setup_rebuild(void) { return build(); }
void ui_setup_open(void) { ui_pages_go_setup(); }
