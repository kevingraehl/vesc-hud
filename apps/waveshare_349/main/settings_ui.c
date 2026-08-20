/*===========================================================================
  settings_ui.c -- settings overlay reached via the dashboard's cog button.

  Wheel diameter: 1-5000 mm (same convention as the "Wheel diameter" field
  in VESC Tool -- matches how the user already tunes speed on other builds).
  Battery empty/full V: only used to scale the dashboard's battery bar,
  since VESC's GET_VALUES has no real state-of-charge field.
  Bluetooth: on/off, so a phone app (VESC Tool) can take over the link.
===========================================================================*/

#include <stdio.h>
#include "settings_ui.h"
#include "settings.h"
#include "ble_vesc.h"

#define COLOR_BG     lv_color_hex(0x000000)
#define COLOR_PANEL  lv_color_hex(0x1c1c1e)
#define COLOR_MUTED  lv_color_hex(0x8e8e93)
#define COLOR_ACCENT lv_color_hex(0x0a84ff)

static lv_obj_t *panel;

static lv_obj_t *wheel_slider;
static lv_obj_t *wheel_value_label;

static lv_obj_t *batt_empty_slider;
static lv_obj_t *batt_empty_label;
static lv_obj_t *batt_full_slider;
static lv_obj_t *batt_full_label;

static lv_obj_t *ble_switch;

static void (*manual_cb)(void) = NULL;
void settings_ui_set_manual_cb(void (*cb)(void)) { manual_cb = cb; }

// Battery sliders work in tenths of a volt over a generic 10.0-70.0V span --
// wide enough to cover common e-bike/e-skate pack voltages without assuming
// a specific cell count or chemistry.
#define BATT_SLIDER_MIN_DV 100
#define BATT_SLIDER_MAX_DV 700

static void close_btn_cb(lv_event_t *e)
{
    settings_ui_close();
}

static void wheel_slider_cb(lv_event_t *e)
{
    int32_t mm = lv_slider_get_value(wheel_slider);
    char buf[24];
    snprintf(buf, sizeof(buf), "%ld mm", (long)mm);
    lv_label_set_text(wheel_value_label, buf);
    settings_set_wheel_diameter_mm((uint16_t)mm);
}

static void batt_range_slider_cb(lv_event_t *e)
{
    float empty_v = lv_slider_get_value(batt_empty_slider) / 10.0f;
    float full_v  = lv_slider_get_value(batt_full_slider) / 10.0f;
    char buf[24];
    snprintf(buf, sizeof(buf), "Empty %.1fV", empty_v);
    lv_label_set_text(batt_empty_label, buf);
    snprintf(buf, sizeof(buf), "Full %.1fV", full_v);
    lv_label_set_text(batt_full_label, buf);
    settings_set_batt_range_v(empty_v, full_v);
}

static void ble_switch_cb(lv_event_t *e)
{
    bool on = lv_obj_has_state(ble_switch, LV_STATE_CHECKED);
    vesc_ble_set_enabled(on);
}

static void manual_btn_cb(lv_event_t *e)
{
    settings_ui_close();
    if (manual_cb) manual_cb();
}

static lv_obj_t *row_label(lv_obj_t *parent, const char *txt, int x, int y)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(l, COLOR_MUTED, 0);
    lv_label_set_text(l, txt);
    lv_obj_set_pos(l, x, y);
    return l;
}

void settings_ui_create(lv_obj_t *parent)
{
    panel = lv_obj_create(parent);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 640, 172);
    lv_obj_set_pos(panel, 0, 0);
    lv_obj_set_style_bg_color(panel, COLOR_PANEL, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(panel);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), 0);
    lv_label_set_text(title, "SETTINGS");
    lv_obj_set_pos(title, 10, 6);

    lv_obj_t *close_btn = lv_btn_create(panel);
    lv_obj_set_size(close_btn, 40, 34);
    lv_obj_set_pos(close_btn, 590, 4);
    lv_obj_set_style_bg_opa(close_btn, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(close_btn, 1, 0);
    lv_obj_set_style_border_color(close_btn, COLOR_MUTED, 0);
    lv_obj_add_event_cb(close_btn, close_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *close_icon = lv_label_create(close_btn);
    lv_obj_set_style_text_font(close_icon, &lv_font_montserrat_20, 0);
    lv_label_set_text(close_icon, LV_SYMBOL_CLOSE);
    lv_obj_center(close_icon);

    /* ---- Wheel diameter ---- */
    row_label(panel, "Wheel diameter", 10, 42);
    wheel_slider = lv_slider_create(panel);
    lv_obj_set_size(wheel_slider, 260, 14);
    lv_obj_set_pos(wheel_slider, 10, 60);
    lv_slider_set_range(wheel_slider, WHEEL_DIAMETER_MM_MIN, WHEEL_DIAMETER_MM_MAX);
    lv_obj_add_event_cb(wheel_slider, wheel_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
    wheel_value_label = row_label(panel, "-- mm", 280, 55);
    lv_obj_set_style_text_color(wheel_value_label, lv_color_hex(0xffffff), 0);

    /* ---- Battery range (drives the dashboard % bar only) ---- */
    row_label(panel, "Battery range (for % bar)", 10, 88);
    batt_empty_slider = lv_slider_create(panel);
    lv_obj_set_size(batt_empty_slider, 260, 14);
    lv_obj_set_pos(batt_empty_slider, 10, 106);
    lv_slider_set_range(batt_empty_slider, BATT_SLIDER_MIN_DV, BATT_SLIDER_MAX_DV);
    lv_obj_add_event_cb(batt_empty_slider, batt_range_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
    batt_empty_label = row_label(panel, "Empty --V", 280, 102);
    lv_obj_set_style_text_color(batt_empty_label, lv_color_hex(0xffffff), 0);

    batt_full_slider = lv_slider_create(panel);
    lv_obj_set_size(batt_full_slider, 260, 14);
    lv_obj_set_pos(batt_full_slider, 10, 134);
    lv_slider_set_range(batt_full_slider, BATT_SLIDER_MIN_DV, BATT_SLIDER_MAX_DV);
    lv_obj_add_event_cb(batt_full_slider, batt_range_slider_cb, LV_EVENT_VALUE_CHANGED, NULL);
    batt_full_label = row_label(panel, "Full --V", 280, 130);
    lv_obj_set_style_text_color(batt_full_label, lv_color_hex(0xffffff), 0);

    /* ---- Bluetooth on/off (lets a phone app / VESC Tool connect) ---- */
    row_label(panel, "Bluetooth (HUD)", 460, 60);
    ble_switch = lv_switch_create(panel);
    lv_obj_set_pos(ble_switch, 460, 78);
    lv_obj_set_style_bg_color(ble_switch, COLOR_ACCENT, LV_PART_INDICATOR | LV_STATE_CHECKED);
    lv_obj_add_event_cb(ble_switch, ble_switch_cb, LV_EVENT_VALUE_CHANGED, NULL);

    /* ---- Manual control (experimental direct throttle) ---- */
    lv_obj_t *manual_btn = lv_btn_create(panel);
    lv_obj_set_size(manual_btn, 150, 34);
    lv_obj_set_pos(manual_btn, 460, 120);
    lv_obj_set_style_bg_color(manual_btn, lv_color_hex(0xff9f0a), 0);
    lv_obj_add_event_cb(manual_btn, manual_btn_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *manual_lbl = lv_label_create(manual_btn);
    lv_obj_set_style_text_font(manual_lbl, &lv_font_montserrat_14, 0);
    lv_label_set_text(manual_lbl, "Manual Control");
    lv_obj_center(manual_lbl);
}

void settings_ui_open(void)
{
    char buf[24];

    uint16_t mm = settings_get_wheel_diameter_mm();
    lv_slider_set_value(wheel_slider, mm, LV_ANIM_OFF);
    snprintf(buf, sizeof(buf), "%u mm", mm);
    lv_label_set_text(wheel_value_label, buf);

    float empty_v = settings_get_batt_empty_v();
    float full_v  = settings_get_batt_full_v();
    lv_slider_set_value(batt_empty_slider, (int32_t)(empty_v * 10.0f), LV_ANIM_OFF);
    lv_slider_set_value(batt_full_slider, (int32_t)(full_v * 10.0f), LV_ANIM_OFF);
    snprintf(buf, sizeof(buf), "Empty %.1fV", empty_v);
    lv_label_set_text(batt_empty_label, buf);
    snprintf(buf, sizeof(buf), "Full %.1fV", full_v);
    lv_label_set_text(batt_full_label, buf);

    if (vesc_ble_enabled()) {
        lv_obj_add_state(ble_switch, LV_STATE_CHECKED);
    } else {
        lv_obj_clear_state(ble_switch, LV_STATE_CHECKED);
    }

    lv_obj_clear_flag(panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(panel);
}

void settings_ui_close(void)
{
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
}
