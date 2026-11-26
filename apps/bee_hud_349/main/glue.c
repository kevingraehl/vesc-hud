/*
 * Board glue for the shared protocol layer (bee_proto) on the 3.49" S3:
 *  - rider settings in NVS
 *  - Bee Charger client stub: ble_beelatch.c's shared GATT callback asks every client
 *    in turn; this board has no charger page, so the charger never claims an event.
 */
#include "settings.h"
#include <string.h>
#include <stddef.h>
#include "nvs.h"
#include "ble_charger.h"

/* Defaults. Fardriver 20 / 270 mm reproduces the old Hyper Bee dash calibration
 * (raw rpm 7900 = 50 mph); VESC 24 / 100 mm and 30.0-54.6 V are the 4.3" bench values. */
static const hud_settings_t k_defaults = {
    .version = HUD_SET_VERSION, .bike = BIKE_FARDRIVER, .bt_on = true, .ant_on = true, .auto_on = true,
    .kmh = false, .demo = false, .bright = 100, .flip = true, .layout = 0, .day = false, .volts_bms = false, .temp_f = true,
    .wheel_mm = { [BIKE_SURRON] = 0, [BIKE_TORP] = 0, [BIKE_FARDRIVER] = 270, [BIKE_VESC] = 100 },
    .poles    = { [BIKE_SURRON] = 0, [BIKE_TORP] = 0, [BIKE_FARDRIVER] = 20,  [BIKE_VESC] = 24 },
    .vesc_empty_dv = 300, .vesc_full_dv = 546,
};
static hud_settings_t s_set = k_defaults;

const char *settings_bike_name(int b)
{
    switch (b) {
    case BIKE_SURRON:    return "BEELATCH";
    case BIKE_TORP:      return "TORP";
    case BIKE_FARDRIVER: return "FARDRIVER";
    case BIKE_VESC:      return "VESC";
    default:             return "ANY";
    }
}

hud_settings_t *settings(void) { return &s_set; }

void settings_load(void)
{
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READONLY, &h) != ESP_OK) return;
    size_t n = sizeof s_set;
    hud_settings_t t;
    if (nvs_get_blob(h, "set", &t, &n) == ESP_OK && n == sizeof t && t.version == HUD_SET_VERSION) s_set = t;
    else {   /* v5 -> v6: same fields up to 'flip', new ones keep their defaults */
        n = sizeof t;
        memset(&t, 0, sizeof t);
        if (nvs_get_blob(h, "set", NULL, &n) == ESP_OK && n <= sizeof t && n >= offsetof(hud_settings_t, layout) &&
            nvs_get_blob(h, "set", &t, &n) == ESP_OK && t.version == 5) {
            memcpy(&s_set, &t, offsetof(hud_settings_t, layout));
            s_set.version = HUD_SET_VERSION;
        }
    }
    nvs_close(h);
}

void settings_save(void)
{
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "set", &s_set, sizeof s_set);
    nvs_commit(h);
    nvs_close(h);
}

bool charger_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    (void)ev; (void)gif; (void)p;
    return false;
}
void charger_disconnect(void) {}

/* ---- Controller mode, applied live ------------------------------------------------
 * Every Bluetooth client is started at boot (when Bluetooth is on); the rider's choice
 * only decides which ones AUTO-connect. A device tapped on the BLUETOOTH page connects
 * through its own client whatever the mode, and switches the mode to match. */
#include "ble_beelatch.h"
#include "ble_ant.h"
#include "ble_vesc.h"
#include "ble_fardriver.h"

/* Kevin 2026-11-16: "If I select Fardriver, it should ONLY connect to Fardriver. Give me a
 * separate page where it connects to ANT. But not at the same time."
 * So exactly one Bluetooth link at a time:
 *   normal     -> only the chosen controller (auto-connect if AUTO-CONNECT is on)
 *   BMS pages  -> only the ANT BMS; the controller link is dropped while there */
static bool s_bms_mode;
bool hud_bms_mode(void) { return s_bms_mode; }
void hud_set_bms_mode(bool on)
{
    if (on == s_bms_mode) return;
    s_bms_mode = on;
    hud_apply_modes(true);
}

void hud_apply_modes(bool drop_others)
{
    hud_settings_t *st = settings();
    int b = st->bike;
    bool au = st->auto_on, bms = s_bms_mode;
    bool want_bl = !bms && au && b == BIKE_SURRON;
    bool want_vesc = !bms && au && (b == BIKE_VESC || b == BIKE_TORP);
    bool want_fd = !bms && au && b == BIKE_FARDRIVER;
    bool want_ant = bms || (st->volts_bms && au);   /* "Volts from BMS": ANT rides along with the controller */
    vesc_set_torp_only(b == BIKE_TORP);
    vesc_set_vesc_only(b == BIKE_VESC);
    if (beelatch_auto() != want_bl) beelatch_set_auto(want_bl);
    if (vesc_auto() != want_vesc) vesc_set_auto(want_vesc);
    if (fardriver_auto() != want_fd) fardriver_set_auto(want_fd);
    if (ant_auto() != want_ant) ant_set_auto(want_ant);
    if (drop_others) {
        if (bms || b != BIKE_SURRON) beelatch_disconnect();
        if (bms || (b != BIKE_VESC && b != BIKE_TORP)) vesc_disconnect();
        if (bms || b != BIKE_FARDRIVER) fardriver_disconnect();
        if (!bms && !st->volts_bms) ant_disconnect();
    }
}

#include "lcd_bl_pwm_bsp.h"
void hud_apply_bright(void)
{
    int b = settings()->bright;
    if (b < HUD_BRIGHT_MIN) b = HUD_BRIGHT_MIN;   /* never dark enough to look broken */
    if (b > 100) b = 100;
    setUpduty((uint16_t)(0xff - b * 255 / 100));   /* this panel's PWM is inverted: 0 = full on */
}

/* "Volts from BMS": the ANT then stays connected beside the controller. Its own telemetry
 * publish would overwrite the controller's (one telemetry_t), so outside the BMS pages it is
 * dropped here and RIDE reads the ANT through ant_get() instead. Linked with --wrap. */
#include <string.h>
#include "telemetry.h"
void __real_telemetry_publish(const telemetry_t *t);
void __wrap_telemetry_publish(const telemetry_t *t)
{
    if (t && t->source && !strcmp(t->source, "ANT BMS") && !hud_bms_mode()) return;
    __real_telemetry_publish(t);
}
