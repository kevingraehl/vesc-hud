/*===========================================================================
  ui_manual.c -- experimental manual/direct-current control screen.

  Large GREEN "FORWARD" / RED "BRAKE" buttons apply absolute phase-amp
  current while held (COMM_SET_CURRENT / COMM_SET_CURRENT_BRAKE, see
  ble_vesc.h), releasing coasts to zero immediately. +/- steppers adjust the
  current level in 20A jumps. The app-mode button cycles the controller's
  own app_to_use (No App / PPM / ADC) -- switch to No App first, otherwise
  the controller's normal control input keeps fighting these commands.
  Always addresses both motor stages of a dual-motor board.

  This moves the motor directly. Test with the vehicle secured and wheels
  off the ground before ever using it while riding.
===========================================================================*/

#include <stdio.h>
#include "ui_manual.h"
#include "ble_vesc.h"

#define COLOR_BG      lv_color_hex(0x000000)
#define COLOR_MUTED   lv_color_hex(0x8e8e93)
#define COLOR_GO      lv_color_hex(0x30d158)
#define COLOR_BRAKE   lv_color_hex(0xff453a)
#define COLOR_WARN    lv_color_hex(0xff9f0a)
#define COLOR_SAFE    lv_color_hex(0x30d158)
#define COLOR_STEP    lv_color_hex(0x3a3a3c)

static lv_obj_t *panel;
static lv_obj_t *amps_label;
static lv_obj_t *app_btn;
static lv_obj_t *app_btn_label;
static lv_obj_t *status_label;
static lv_obj_t *heartbeat_dot;
static lv_obj_t *telemetry_label;
static lv_obj_t *rssi_bars[4];
static lv_obj_t *loss_label;

static int g_detected_app_to_use = -1; // last known real state, read-only display

static const char *app_name(int app_to_use)
{
    switch (app_to_use) {
        case VESC_APP_NONE: return "No App";
        case VESC_APP_PPM:  return "PPM";
        case VESC_APP_ADC:  return "ADC";
        default:            return "Unknown";
    }
}

static void refresh_amps_label(void)
{
    char buf[16];
    snprintf(buf, sizeof(buf), "%d A", (int)vesc_manual_get_amps());
    lv_label_set_text(amps_label, buf);
}

static void refresh_status(void)
{
    char buf[64];
    if (g_detected_app_to_use < 0) {
        snprintf(buf, sizeof(buf), "App: reading...");
    } else {
        snprintf(buf, sizeof(buf), "App: %s", app_name(g_detected_app_to_use));
    }
    lv_label_set_text(status_label, buf);
    lv_obj_set_style_text_color(status_label,
        g_detected_app_to_use == VESC_APP_NONE ? COLOR_SAFE : COLOR_WARN, 0);
}

void ui_manual_set_appconf_detected(int app_to_use, int controller_id)
{
    g_detected_app_to_use = app_to_use;
    refresh_status();
}

static void amps_minus_cb(lv_event_t *e)
{
    vesc_manual_set_amps(vesc_manual_get_amps() - 20.0f);
    refresh_amps_label();
}

static void amps_plus_cb(lv_event_t *e)
{
    vesc_manual_set_amps(vesc_manual_get_amps() + 20.0f);
    refresh_amps_label();
}

static void app_btn_cb(lv_event_t *e)
{
    // Cycle No App -> PPM -> ADC -> No App... based on the last real
    // detected state (or start at No App if not yet known).
    int next = VESC_APP_NONE;
    if (g_detected_app_to_use == VESC_APP_NONE) next = VESC_APP_PPM;
    else if (g_detected_app_to_use == VESC_APP_PPM) next = VESC_APP_ADC;
    else next = VESC_APP_NONE;
    vesc_set_app_to_use(next);
}

static void go_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        vesc_manual_go_start();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        vesc_manual_stop();
    }
}

static void reverse_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        vesc_manual_reverse_start();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        vesc_manual_stop();
    }
}

static void brake_event_cb(lv_event_t *e)
{
    lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_PRESSED) {
        vesc_manual_brake_start();
    } else if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
        vesc_manual_stop();
    }
}

static void close_btn_cb(lv_event_t *e)
{
    ui_manual_close();
}

void ui_manual_create(lv_obj_t *parent)
{
    panel = lv_obj_create(parent);
    lv_obj_remove_style_all(panel);
    lv_obj_set_size(panel, 640, 172);
    lv_obj_set_pos(panel, 0, 0);
    lv_obj_set_style_bg_color(panel, COLOR_BG, 0);
    lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, 0);
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);

    lv_obj_t *title = lv_label_create(panel);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(title, COLOR_WARN, 0);
    lv_label_set_text(title, "MANUAL CONTROL -- wheels off ground first");
    lv_obj_set_pos(title, 10, 4);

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

    /* ---- App mode toggle (top-left, below title) ---- */
    app_btn = lv_btn_create(panel);
    lv_obj_set_size(app_btn, 110, 40);
    lv_obj_set_pos(app_btn, 10, 40);
    lv_obj_set_style_bg_color(app_btn, COLOR_STEP, 0);
    lv_obj_add_event_cb(app_btn, app_btn_cb, LV_EVENT_CLICKED, NULL);
    app_btn_label = lv_label_create(app_btn);
    lv_obj_set_style_text_font(app_btn_label, &lv_font_montserrat_14, 0);
    lv_label_set_text(app_btn_label, "Cycle App");
    lv_obj_center(app_btn_label);

    status_label = lv_label_create(panel);
    lv_obj_set_style_text_font(status_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(status_label, COLOR_MUTED, 0);
    lv_label_set_text(status_label, "App: reading...");
    lv_obj_set_pos(status_label, 10, 88);

    /* ---- Current level stepper (+/- 20A jumps) ---- */
    lv_obj_t *minus_btn = lv_btn_create(panel);
    lv_obj_set_size(minus_btn, 50, 50);
    lv_obj_set_pos(minus_btn, 130, 55);
    lv_obj_set_style_bg_color(minus_btn, COLOR_STEP, 0);
    lv_obj_add_event_cb(minus_btn, amps_minus_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *minus_lbl = lv_label_create(minus_btn);
    lv_obj_set_style_text_font(minus_lbl, &lv_font_montserrat_32, 0);
    lv_label_set_text(minus_lbl, "-");
    lv_obj_center(minus_lbl);

    amps_label = lv_label_create(panel);
    lv_obj_set_style_text_font(amps_label, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(amps_label, lv_color_hex(0xffffff), 0);
    lv_label_set_text(amps_label, "20 A");
    lv_obj_set_pos(amps_label, 195, 68);

    lv_obj_t *plus_btn = lv_btn_create(panel);
    lv_obj_set_size(plus_btn, 50, 50);
    lv_obj_set_pos(plus_btn, 260, 55);
    lv_obj_set_style_bg_color(plus_btn, COLOR_STEP, 0);
    lv_obj_add_event_cb(plus_btn, amps_plus_cb, LV_EVENT_CLICKED, NULL);
    lv_obj_t *plus_lbl = lv_label_create(plus_btn);
    lv_obj_set_style_text_font(plus_lbl, &lv_font_montserrat_32, 0);
    lv_label_set_text(plus_lbl, "+");
    lv_obj_center(plus_lbl);

    /* ---- FORWARD / REVERSE / BRAKE (hold to apply) ---- */
    lv_obj_t *go_btn = lv_btn_create(panel);
    lv_obj_set_size(go_btn, 100, 120);
    lv_obj_set_pos(go_btn, 320, 40);
    lv_obj_set_style_bg_color(go_btn, COLOR_GO, 0);
    lv_obj_add_event_cb(go_btn, go_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(go_btn, go_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(go_btn, go_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_t *go_lbl = lv_label_create(go_btn);
    lv_obj_set_style_text_font(go_lbl, &lv_font_montserrat_14, 0);
    lv_label_set_text(go_lbl, "FORWARD");
    lv_obj_center(go_lbl);

    lv_obj_t *rev_btn = lv_btn_create(panel);
    lv_obj_set_size(rev_btn, 100, 120);
    lv_obj_set_pos(rev_btn, 425, 40);
    lv_obj_set_style_bg_color(rev_btn, lv_color_hex(0x0a84ff), 0);
    lv_obj_add_event_cb(rev_btn, reverse_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(rev_btn, reverse_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(rev_btn, reverse_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_t *rev_lbl = lv_label_create(rev_btn);
    lv_obj_set_style_text_font(rev_lbl, &lv_font_montserrat_14, 0);
    lv_label_set_text(rev_lbl, "REVERSE");
    lv_obj_center(rev_lbl);

    lv_obj_t *brake_btn = lv_btn_create(panel);
    lv_obj_set_size(brake_btn, 110, 120);
    lv_obj_set_pos(brake_btn, 530, 40);
    lv_obj_set_style_bg_color(brake_btn, COLOR_BRAKE, 0);
    lv_obj_add_event_cb(brake_btn, brake_event_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(brake_btn, brake_event_cb, LV_EVENT_RELEASED, NULL);
    lv_obj_add_event_cb(brake_btn, brake_event_cb, LV_EVENT_PRESS_LOST, NULL);
    lv_obj_t *brake_lbl = lv_label_create(brake_btn);
    lv_obj_set_style_text_font(brake_lbl, &lv_font_montserrat_20, 0);
    lv_label_set_text(brake_lbl, "BRAKE");
    lv_obj_center(brake_lbl);

    /* ---- Live heartbeat + telemetry (bottom-left) ---- */
    heartbeat_dot = lv_obj_create(panel);
    lv_obj_remove_style_all(heartbeat_dot);
    lv_obj_set_size(heartbeat_dot, 10, 10);
    lv_obj_set_style_radius(heartbeat_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(heartbeat_dot, COLOR_MUTED, 0);
    lv_obj_set_style_bg_opa(heartbeat_dot, LV_OPA_COVER, 0);
    lv_obj_set_pos(heartbeat_dot, 10, 152);

    telemetry_label = lv_label_create(panel);
    lv_obj_set_style_text_font(telemetry_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(telemetry_label, COLOR_MUTED, 0);
    lv_label_set_text(telemetry_label, "-- V   -- ERPM");
    lv_obj_set_pos(telemetry_label, 26, 148);

    /* ---- RSSI bar graph + packet loss (left column, above heartbeat row --
       there's open space here between the stepper row and the bottom row,
       and this keeps it clear of the FORWARD/REVERSE/BRAKE buttons) ---- */
    for (int i = 0; i < 4; i++) {
        rssi_bars[i] = lv_obj_create(panel);
        lv_obj_remove_style_all(rssi_bars[i]);
        lv_obj_set_size(rssi_bars[i], 8, 8 + i * 6);
        lv_obj_set_pos(rssi_bars[i], 10 + i * 12, 132 - (8 + i * 6));
        lv_obj_set_style_bg_color(rssi_bars[i], COLOR_MUTED, 0);
        lv_obj_set_style_bg_opa(rssi_bars[i], LV_OPA_COVER, 0);
    }

    loss_label = lv_label_create(panel);
    lv_obj_set_style_text_font(loss_label, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(loss_label, COLOR_MUTED, 0);
    lv_label_set_text(loss_label, "loss --%");
    lv_obj_set_pos(loss_label, 65, 112);
}

void ui_manual_open(void)
{
    refresh_amps_label();
    g_detected_app_to_use = -1;
    refresh_status();
    vesc_request_appconf();
    lv_obj_clear_flag(panel, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(panel);
}

void ui_manual_update(const vesc_data_t *d)
{
    lv_obj_set_style_bg_color(heartbeat_dot, d->ble_connected ? COLOR_SAFE : COLOR_BRAKE, 0);

    char buf[64];
    if (d->ble_connected) {
        // Counts real valid packets received back from the controller (see
        // vesc_get_frame_count()) -- the VESC protocol has no sequence
        // number of its own, so this is counted on our end: if it's still
        // climbing, round-trip traffic is genuinely flowing, not stalled.
        snprintf(buf, sizeof(buf), "HB #%lu   %.1fV   %.0f ERPM",
                 (unsigned long)vesc_get_frame_count(), d->voltage, d->erpm);
    } else {
        snprintf(buf, sizeof(buf), "NOT CONNECTED");
    }
    lv_label_set_text(telemetry_label, buf);

    // RSSI bar graph -- thresholds are the common rule-of-thumb bands for
    // BLE signal strength (dBm, less negative = stronger).
    int8_t rssi = vesc_get_rssi();
    int lit = 0;
    if (rssi != 0) {
        if (rssi >= -60) lit = 4;
        else if (rssi >= -70) lit = 3;
        else if (rssi >= -80) lit = 2;
        else lit = 1;
    }
    for (int i = 0; i < 4; i++) {
        lv_obj_set_style_bg_color(rssi_bars[i], (i < lit) ? COLOR_SAFE : COLOR_MUTED, 0);
    }

    int loss = vesc_get_packet_loss_pct();
    char lbuf[24];
    if (loss < 0) {
        snprintf(lbuf, sizeof(lbuf), "loss --%%");
    } else {
        snprintf(lbuf, sizeof(lbuf), "loss %d%%", loss);
    }
    lv_label_set_text(loss_label, lbuf);
    lv_obj_set_style_text_color(loss_label, loss > 10 ? COLOR_BRAKE : COLOR_MUTED, 0);
}

void ui_manual_close(void)
{
    vesc_manual_stop(); // safety: never leave the screen with a command still armed
    lv_obj_add_flag(panel, LV_OBJ_FLAG_HIDDEN);
}
