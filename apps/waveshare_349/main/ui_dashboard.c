/*===========================================================================
  ui_dashboard.c -- VescHUD page 1, "Dual Arc v3" layout (landscape 640x172)

  Left arc   : WATTS gauge only (RPM demoted to the bottom row, not sharing
               the circle anymore)
  Right arc  : battery gauge
  Center     : hero MPH (48px is the largest built-in font -- a zoom
               transform was tried twice to go bigger and both times made
               the label stop rendering entirely, so that's abandoned)
  Top-left   : BT status is just the bluetooth glyph now -- solid blue when
               connected, blinking red when not. TAP toggles BLE on/off.
  Top-right  : gear/ride-mode chip -- small square badge, wide invisible tap
               zone around it (small buttons alone were unreliable to hit)
  Left, below BT icon: settings cog (bigger, using space freed by dropping
               the "Connected"/"Searching" text)
  Bottom row : motor temp, FET temp, RPM, odometer (all small) / battery
               amps, phase amps (medium) / pack voltage (small)
===========================================================================*/

#include <stdio.h>
#include <math.h>
#include "ui_dashboard.h"
#include "settings.h"

#define COLOR_BG        lv_color_hex(0x000000)
#define COLOR_ECO       lv_color_hex(0x30d158)
#define COLOR_NORM      lv_color_hex(0xffd60a)
#define COLOR_BOOST     lv_color_hex(0xff453a)
#define COLOR_MUTED     lv_color_hex(0x6b6b70)
#define COLOR_WARN      lv_color_hex(0xff453a)
#define COLOR_RPM       lv_color_hex(0x64d2ff)
#define COLOR_WATTS     lv_color_hex(0xffd60a)
#define COLOR_TRACK     lv_color_hex(0x151517)
#define COLOR_BT_ON     lv_color_hex(0x0a84ff)
#define COLOR_BT_OFF    lv_color_hex(0xff453a)

static lv_obj_t *bt_zone;
static lv_obj_t *bt_icon;
static lv_anim_t bt_blink_anim;
static bool bt_blink_running = false;
static bool bt_was_connected = false; // forces first-update anim state to be set

static lv_obj_t *mode_hit_zone;
static lv_obj_t *mode_chip;
static lv_obj_t *mode_chip_label;
static int mode_index = 0; // 0=ECO 1=NORM 2=BOOST

static lv_obj_t *settings_btn;

static lv_obj_t *watts_arc;
static lv_obj_t *watts_value_label;

static lv_obj_t *batt_arc;
static lv_obj_t *batt_value_label;

static lv_obj_t *speed_label;

static lv_obj_t *motor_temp_label;
static lv_obj_t *fet_temp_label;
static lv_obj_t *rpm_label;
static lv_obj_t *odo_label;
static lv_obj_t *batt_a_label;
static lv_obj_t *phase_a_label;
static lv_obj_t *pack_v_label;

static lv_obj_t *fault_popup;
static lv_obj_t *fault_popup_label;
static lv_timer_t *fault_popup_timer;
static vesc_fault_code_t last_fault_shown = VESC_FAULT_NONE;

static void (*settings_cb)(void)      = NULL;
static void (*ble_toggle_cb)(void)    = NULL;
static void (*mode_cb)(int new_mode)  = NULL;

static lv_obj_t *label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    lv_label_set_text(l, "");
    return l;
}

static lv_obj_t *make_arc(lv_obj_t *parent, int cx, int cy, int r, lv_color_t color)
{
    lv_obj_t *arc = lv_arc_create(parent);
    lv_obj_set_size(arc, r * 2, r * 2);
    lv_obj_set_pos(arc, cx - r, cy - r);
    lv_arc_set_bg_angles(arc, 0, 360);
    lv_arc_set_rotation(arc, 270);
    lv_arc_set_range(arc, 0, 100);
    lv_arc_set_value(arc, 0);
    lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(arc, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(arc, 10, LV_PART_MAIN);
    lv_obj_set_style_arc_color(arc, COLOR_TRACK, LV_PART_MAIN);
    lv_obj_set_style_arc_width(arc, 10, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(arc, color, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(arc, true, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(arc, LV_OPA_TRANSP, 0);
    return arc;
}

static void bt_zone_cb(lv_event_t *e)
{
    if (ble_toggle_cb) ble_toggle_cb();
}

static void bt_blink_anim_cb(void *var, int32_t v)
{
    lv_obj_set_style_text_opa((lv_obj_t *)var, (lv_opa_t)v, 0);
}

static void mode_chip_cb(lv_event_t *e)
{
    // Deliberately does NOT touch the display. A tap only REQUESTS a mode --
    // if the VESC is off or the link is down, that request goes nowhere,
    // and the screen must not claim a mode that was never actually applied
    // (that's the dangerous direction: HUD says "restricted" while the bike
    // is actually wide open). The display only ever updates from confirmed
    // reality, via ui_dashboard_set_mode_display() driven by the periodic
    // live-state poll in ble_vesc.c.
    int next_mode = (mode_index + 1) % 3;
    if (mode_cb) mode_cb(next_mode);
}

void ui_dashboard_set_mode_display(int mode_or_unknown)
{
    if (mode_or_unknown < 0) {
        mode_index = -1;
        lv_label_set_text(mode_chip_label, "?");
        lv_obj_set_style_text_color(mode_chip_label, COLOR_MUTED, 0);
        lv_obj_set_style_border_color(mode_chip, COLOR_MUTED, 0);
        return;
    }
    mode_index = mode_or_unknown;
    lv_color_t c = mode_index == 0 ? COLOR_ECO : (mode_index == 1 ? COLOR_NORM : COLOR_BOOST);
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", mode_index + 1);
    lv_label_set_text(mode_chip_label, buf);
    lv_obj_set_style_text_color(mode_chip_label, c, 0);
    lv_obj_set_style_border_color(mode_chip, c, 0);
}

static void settings_btn_cb(lv_event_t *e)
{
    if (settings_cb) settings_cb();
}

static void fault_popup_timer_cb(lv_timer_t *t)
{
    lv_obj_add_flag(fault_popup, LV_OBJ_FLAG_HIDDEN);
    fault_popup_timer = NULL;
}

void ui_dashboard_set_settings_cb(void (*cb)(void)) { settings_cb = cb; }
void ui_dashboard_set_ble_toggle_cb(void (*cb)(void)) { ble_toggle_cb = cb; }
void ui_dashboard_set_mode_cb(void (*cb)(int new_mode)) { mode_cb = cb; }

void ui_dashboard_create(lv_obj_t *parent)
{
    lv_obj_set_style_bg_color(parent, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, 0);
    lv_obj_clear_flag(parent, LV_OBJ_FLAG_SCROLLABLE);

    /* ---- BT status, top-left -- icon only, TAP toggles BLE ---- */
    bt_zone = lv_obj_create(parent);
    lv_obj_remove_style_all(bt_zone);
    lv_obj_set_size(bt_zone, 48, 34);
    lv_obj_set_pos(bt_zone, 2, 2);
    lv_obj_add_flag(bt_zone, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(bt_zone, bt_zone_cb, LV_EVENT_CLICKED, NULL);
    bt_icon = lv_label_create(bt_zone);
    lv_obj_set_style_text_font(bt_icon, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(bt_icon, COLOR_BT_OFF, 0);
    lv_label_set_text(bt_icon, LV_SYMBOL_BLUETOOTH);
    lv_obj_center(bt_icon);

    /* ---- settings cog, below the BT icon -- bigger now that the status
       text is gone and there's real room here ---- */
    settings_btn = lv_btn_create(parent);
    lv_obj_set_size(settings_btn, 44, 40);
    lv_obj_set_pos(settings_btn, 4, 38);
    lv_obj_set_style_bg_opa(settings_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(settings_btn, 1, 0);
    lv_obj_set_style_border_color(settings_btn, COLOR_MUTED, 0);
    lv_obj_set_style_radius(settings_btn, 6, 0);
    lv_obj_add_event_cb(settings_btn, settings_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *settings_icon = lv_label_create(settings_btn);
    lv_obj_set_style_text_font(settings_icon, &lv_font_montserrat_20, 0);
    lv_label_set_text(settings_icon, LV_SYMBOL_SETTINGS);
    lv_obj_center(settings_icon);

    /* ---- gear/mode chip, top-right -- small visual badge, wide tap zone ---- */
    mode_hit_zone = lv_obj_create(parent);
    lv_obj_remove_style_all(mode_hit_zone);
    lv_obj_set_size(mode_hit_zone, 78, 48);
    lv_obj_set_pos(mode_hit_zone, 556, 2);
    lv_obj_add_flag(mode_hit_zone, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(mode_hit_zone, mode_chip_cb, LV_EVENT_CLICKED, NULL);

    mode_chip = lv_obj_create(mode_hit_zone);
    lv_obj_remove_style_all(mode_chip);
    lv_obj_set_size(mode_chip, 34, 34);
    lv_obj_center(mode_chip);
    lv_obj_set_style_radius(mode_chip, 6, 0);
    lv_obj_set_style_border_width(mode_chip, 2, 0);
    lv_obj_set_style_border_color(mode_chip, COLOR_ECO, 0);
    lv_obj_set_style_bg_opa(mode_chip, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(mode_chip, LV_OBJ_FLAG_CLICKABLE); // hit_zone parent handles the tap
    mode_chip_label = lv_label_create(mode_chip);
    lv_obj_set_style_text_font(mode_chip_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(mode_chip_label, COLOR_ECO, 0);
    lv_label_set_text(mode_chip_label, "1");
    lv_obj_center(mode_chip_label);

    /* ---- left arc: WATTS only ---- */
    watts_arc = make_arc(parent, 106, 84, 52, COLOR_WATTS);
    watts_value_label = label(parent, &lv_font_montserrat_32, lv_color_hex(0xffffff));
    lv_label_set_text(watts_value_label, "0W");
    lv_obj_align_to(watts_value_label, watts_arc, LV_ALIGN_CENTER, 0, -6);
    lv_obj_t *watts_hdr = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(watts_hdr, "WATTS");
    lv_obj_align_to(watts_hdr, watts_arc, LV_ALIGN_CENTER, 0, 20);

    /* ---- right arc: battery ---- */
    batt_arc = make_arc(parent, 534, 84, 52, COLOR_ECO);
    batt_value_label = label(parent, &lv_font_montserrat_32, lv_color_hex(0xffffff));
    lv_label_set_text(batt_value_label, "0%");
    lv_obj_align_to(batt_value_label, batt_arc, LV_ALIGN_CENTER, 0, -6);
    lv_obj_t *batt_hdr = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(batt_hdr, "BATTERY");
    lv_obj_align_to(batt_hdr, batt_arc, LV_ALIGN_CENTER, 0, 20);

    /* ---- center hero: MPH (48px, the largest built-in font) ---- */
    speed_label = label(parent, &lv_font_montserrat_48, lv_color_hex(0xffffff));
    lv_label_set_text(speed_label, "0");
    lv_obj_align(speed_label, LV_ALIGN_TOP_MID, 0, 28);

    lv_obj_t *speed_unit = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(speed_unit, "mph");
    lv_obj_align(speed_unit, LV_ALIGN_TOP_MID, 78, 108);

    /* ---- bottom row: temps/RPM/odo (small) + battery/phase amps (medium) + pack V (small) ---- */
    lv_obj_t *h_motor = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(h_motor, "MOTOR");
    lv_obj_set_pos(h_motor, 4, 140);
    motor_temp_label = label(parent, &lv_font_montserrat_14, COLOR_RPM);
    lv_label_set_text(motor_temp_label, "--F");
    lv_obj_set_pos(motor_temp_label, 4, 154);

    lv_obj_t *h_fet = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(h_fet, "FET");
    lv_obj_set_pos(h_fet, 62, 140);
    fet_temp_label = label(parent, &lv_font_montserrat_14, COLOR_RPM);
    lv_label_set_text(fet_temp_label, "--F");
    lv_obj_set_pos(fet_temp_label, 62, 154);

    lv_obj_t *h_rpm = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(h_rpm, "RPM");
    lv_obj_set_pos(h_rpm, 120, 140);
    rpm_label = label(parent, &lv_font_montserrat_14, lv_color_hex(0xffffff));
    lv_label_set_text(rpm_label, "0");
    lv_obj_set_pos(rpm_label, 120, 154);

    lv_obj_t *h_odo = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(h_odo, "ODO");
    lv_obj_set_pos(h_odo, 190, 140);
    odo_label = label(parent, &lv_font_montserrat_14, lv_color_hex(0xffffff));
    lv_label_set_text(odo_label, "0.0mi");
    lv_obj_set_pos(odo_label, 190, 154);

    lv_obj_t *h_batt_a = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(h_batt_a, "BATTERY A");
    lv_obj_set_pos(h_batt_a, 270, 140);
    batt_a_label = label(parent, &lv_font_montserrat_20, lv_color_hex(0xffffff));
    lv_label_set_text(batt_a_label, "0.0");
    lv_obj_set_pos(batt_a_label, 270, 150);

    lv_obj_t *h_phase_a = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(h_phase_a, "PHASE A");
    lv_obj_set_pos(h_phase_a, 410, 140);
    phase_a_label = label(parent, &lv_font_montserrat_20, lv_color_hex(0xffffff));
    lv_label_set_text(phase_a_label, "0.0");
    lv_obj_set_pos(phase_a_label, 410, 150);

    lv_obj_t *h_pack_v = label(parent, &lv_font_montserrat_14, COLOR_MUTED);
    lv_label_set_text(h_pack_v, "PACK V");
    lv_obj_set_pos(h_pack_v, 560, 140);
    pack_v_label = label(parent, &lv_font_montserrat_14, lv_color_hex(0xffffff));
    lv_label_set_text(pack_v_label, "0.0V");
    lv_obj_set_pos(pack_v_label, 560, 154);

    /* ---- Fault popup, full-page overlay, hidden until a fault fires ---- */
    fault_popup = lv_obj_create(parent);
    lv_obj_set_size(fault_popup, 640, 172);
    lv_obj_set_pos(fault_popup, 0, 0);
    lv_obj_set_style_bg_color(fault_popup, lv_color_hex(0x1a0000), 0);
    lv_obj_set_style_bg_opa(fault_popup, LV_OPA_90, 0);
    lv_obj_set_style_border_width(fault_popup, 4, 0);
    lv_obj_set_style_border_color(fault_popup, COLOR_WARN, 0);
    lv_obj_clear_flag(fault_popup, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(fault_popup, LV_OBJ_FLAG_HIDDEN);

    fault_popup_label = label(fault_popup, &lv_font_montserrat_32, COLOR_WARN);
    lv_label_set_text(fault_popup_label, "");
    lv_obj_center(fault_popup_label);
}

static float c_to_f(int c)
{
    return (float)c * 9.0f / 5.0f + 32.0f;
}

void ui_dashboard_update(const vesc_data_t *d)
{
    char buf[24];

    /* BT status -- solid blue icon when connected, blinking red when not.
       Only touch the animation on an actual state TRANSITION, not every
       150ms update tick, or the blink would keep resetting instead of
       blinking. */
    if (d->ble_connected != bt_was_connected || (!bt_blink_running && !d->ble_connected)) {
        bt_was_connected = d->ble_connected;
        if (d->ble_connected) {
            if (bt_blink_running) {
                lv_anim_del(bt_icon, bt_blink_anim_cb);
                bt_blink_running = false;
            }
            lv_obj_set_style_text_opa(bt_icon, LV_OPA_COVER, 0);
            lv_obj_set_style_text_color(bt_icon, COLOR_BT_ON, 0);
        } else {
            lv_obj_set_style_text_color(bt_icon, COLOR_BT_OFF, 0);
            lv_anim_init(&bt_blink_anim);
            lv_anim_set_var(&bt_blink_anim, bt_icon);
            lv_anim_set_values(&bt_blink_anim, LV_OPA_COVER, LV_OPA_TRANSP);
            lv_anim_set_time(&bt_blink_anim, 400);
            lv_anim_set_playback_time(&bt_blink_anim, 400);
            lv_anim_set_repeat_count(&bt_blink_anim, LV_ANIM_REPEAT_INFINITE);
            lv_anim_set_exec_cb(&bt_blink_anim, bt_blink_anim_cb);
            lv_anim_start(&bt_blink_anim);
            bt_blink_running = true;
        }
    }

    /* Speed (mph) */
    snprintf(buf, sizeof(buf), "%.0f", d->speed_mph);
    lv_label_set_text(speed_label, buf);

    /* Watts arc + value (shown as W below 1000W, kW above) */
    float watts = d->power_watts;
    if (fabsf(watts) >= 1000.0f) {
        snprintf(buf, sizeof(buf), "%.2fkW", watts / 1000.0f);
    } else {
        snprintf(buf, sizeof(buf), "%.0fW", watts);
    }
    lv_label_set_text(watts_value_label, buf);
    // Arc headroom purely a display scale, not a hard limit -- 3kW covers
    // most e-bike/esk8 setups without the needle pinning at everyday power.
    float watts_pct = fabsf(watts) / 3000.0f * 100.0f;
    if (watts_pct > 100.0f) watts_pct = 100.0f;
    lv_arc_set_value(watts_arc, (int16_t)watts_pct);

    /* RPM -- demoted to the bottom row, not sharing the watts circle */
    snprintf(buf, sizeof(buf), "%.0f", d->erpm);
    lv_label_set_text(rpm_label, buf);

    /* Odometer -- lifetime distance from the VESC's own tachometer */
    snprintf(buf, sizeof(buf), "%.1fmi", d->odometer_miles);
    lv_label_set_text(odo_label, buf);

    /* Motor temp */
    snprintf(buf, sizeof(buf), "%.0fF", c_to_f(d->motor_temp));
    lv_label_set_text(motor_temp_label, buf);
    lv_obj_set_style_text_color(motor_temp_label, d->motor_temp >= 100 ? COLOR_WARN : COLOR_RPM, 0);

    /* FET temp */
    snprintf(buf, sizeof(buf), "%.0fF", c_to_f(d->fet_temp));
    lv_label_set_text(fet_temp_label, buf);
    lv_obj_set_style_text_color(fet_temp_label, d->fet_temp >= 100 ? COLOR_WARN : COLOR_RPM, 0);

    /* Battery current (medium) */
    snprintf(buf, sizeof(buf), "%.1f", d->battery_current);
    lv_label_set_text(batt_a_label, buf);

    /* Phase current (medium) */
    snprintf(buf, sizeof(buf), "%.1f", d->phase_current);
    lv_label_set_text(phase_a_label, buf);

    /* Pack voltage */
    snprintf(buf, sizeof(buf), "%.1fV", d->voltage);
    lv_label_set_text(pack_v_label, buf);

    /* Battery: no true SOC from VESC GET_VALUES -- estimate a rough % from
       pack voltage between the configurable empty/full range in Settings. */
    float empty_v = settings_get_batt_empty_v();
    float full_v  = settings_get_batt_full_v();
    float frac = (full_v > empty_v) ? (d->voltage - empty_v) / (full_v - empty_v) : 0.0f;
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    int soc_pct = (int)(frac * 100.0f + 0.5f);

    snprintf(buf, sizeof(buf), "%d%%", soc_pct);
    lv_label_set_text(batt_value_label, buf);
    lv_arc_set_value(batt_arc, soc_pct);
    lv_color_t soc_color = soc_pct < 20 ? COLOR_WARN : (soc_pct < 50 ? COLOR_NORM : COLOR_ECO);
    lv_obj_set_style_text_color(batt_value_label, soc_color, 0);
    lv_obj_set_style_arc_color(batt_arc, soc_color, LV_PART_INDICATOR);

    /* Fault popup -- pops up for 5s whenever a new (non-OK) fault appears */
    if (d->fault_code != VESC_FAULT_NONE && d->fault_code != last_fault_shown) {
        lv_label_set_text(fault_popup_label, vesc_fault_name(d->fault_code));
        lv_obj_clear_flag(fault_popup, LV_OBJ_FLAG_HIDDEN);
        if (fault_popup_timer) lv_timer_del(fault_popup_timer);
        fault_popup_timer = lv_timer_create(fault_popup_timer_cb, 5000, NULL);
        lv_timer_set_repeat_count(fault_popup_timer, 1);
    }
    last_fault_shown = d->fault_code;
}
