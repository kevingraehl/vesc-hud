/* EMG remote support glue for the 3.49 (see remote.h). Product slug "hud-349".
 * Feeds every Bluetooth exchange on the HUD's OWN connections (FarDriver, VESC/TORP, BeeLatch, ANT BMS) into the
 * library: live while a session runs, and into a 512 KB PSRAM history ring the rest of the time, so Kevin's
 * Snapshot shows what happened before the customer pressed REMOTE. No scan results, no MAC addresses.
 * The 3.49 has no wired CAN, so there is no CAN feed. */
#include "remote.h"
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "esp_gattc_api.h"
#include "esp_app_desc.h"
#include "esp_wifi.h"
#include "settings.h"
#include "telemetry.h"

#if HUD_REMOTE
#include "emg_remote.h"

/* gattc_if -> link (= the client's GATT app id: 0 BeeLatch, 1 ANT BMS, 3 VESC/TORP, 4 FarDriver) */
static int8_t s_link[32];
static bool s_ok;

static const char *link_name(int app)
{
    switch (app) {
    case 0: return "BeeLatch";
    case 1: return "ANT BMS";
    case 3: return "VESC/TORP";
    case 4: return "FarDriver";
    default: return "BLE";
    }
}
static int link_of(int gif) { return gif >= 0 && gif < 32 && s_link[gif] >= 0 ? s_link[gif] : -1; }

static void ev(int link, const char *fmt, int a, int b)
{
    char t[48];
    int n = snprintf(t, sizeof t, fmt, a, b);
    emg_rs_feed_ble((uint8_t)link, EMG_RS_BLE_EVENT, false, 0, (const uint8_t *)t, n > 0 ? (size_t)n : 0);
}

void hud_remote_gattc_evt(int event, int gif, const void *param)
{
    if (!s_ok) return;
    const esp_ble_gattc_cb_param_t *p = param;
    if (event == ESP_GATTC_REG_EVT) {
        if (gif >= 0 && gif < 32 && p->reg.app_id < 16) {
            s_link[gif] = (int8_t)p->reg.app_id;
            emg_rs_ble_link_name((uint8_t)p->reg.app_id, link_name(p->reg.app_id));
        }
        return;
    }
    int l = link_of(gif);
    if (l < 0) return;
    switch (event) {
    case ESP_GATTC_NOTIFY_EVT:
        emg_rs_feed_ble((uint8_t)l, EMG_RS_BLE_NOTIFY, false, p->notify.handle, p->notify.value, p->notify.value_len);
        break;
    case ESP_GATTC_READ_CHAR_EVT:
        if (p->read.status == ESP_GATT_OK)
            emg_rs_feed_ble((uint8_t)l, EMG_RS_BLE_READ, false, p->read.handle, p->read.value, p->read.value_len);
        break;
    case ESP_GATTC_OPEN_EVT:       ev(l, "open status %d mtu %d", p->open.status, p->open.mtu); break;
    case ESP_GATTC_CFG_MTU_EVT:    ev(l, "mtu %d status %d", p->cfg_mtu.mtu, p->cfg_mtu.status); break;
    case ESP_GATTC_DISCONNECT_EVT: ev(l, "disconnect reason 0x%02x%.0d", p->disconnect.reason, 0); break;
    case ESP_GATTC_CLOSE_EVT:      ev(l, "close reason 0x%02x status %d", p->close.reason, p->close.status); break;
    case ESP_GATTC_SEARCH_CMPL_EVT: ev(l, "services found, status %d%.0d", p->search_cmpl.status, 0); break;
    case ESP_GATTC_WRITE_DESCR_EVT: ev(l, "notify enable status %d handle 0x%04x", p->write.status, p->write.handle); break;
    default: break;
    }
}

void hud_remote_gattc_write(int gif, uint16_t handle, const uint8_t *data, uint16_t len, bool no_rsp)
{
    if (!s_ok) return;
    int l = link_of(gif);
    if (l < 0) return;
    emg_rs_feed_ble((uint8_t)l, no_rsp ? EMG_RS_BLE_WRITE_NR : EMG_RS_BLE_WRITE, true, handle, data, len);
}

/* every 2 s while live: what the HUD is connected to and the key values. No personal data, no Wi-Fi name. */
static int status_json(char *buf, size_t cap, void *ctx)
{
    static telemetry_t d;   /* big struct: keep it off the 6 KB sender stack (only this task calls it) */
    telemetry_get(&d);
    static const char *ln[4] = { "down", "scanning", "connecting", "up" };
    wifi_ap_record_t ap;
    int rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
    hud_settings_t *st = settings();
    return snprintf(buf, cap,
        "{\"ctrl\":\"%s\",\"src\":\"%s\",\"link\":\"%s\",\"mph\":%.1f,\"v\":%.1f,\"soc\":%.0f,\"kw\":%.2f,"
        "\"esc_c\":%.0f,\"motor_c\":%.0f,\"bms_mode\":%d,\"volts_bms\":%d,\"wheel_mm\":%d,\"poles\":%d,\"wifi_rssi\":%d}",
        settings_bike_name(st->bike), d.source ? d.source : "", ln[d.link & 3],
        isnan(d.speed_mph) ? -1.0f : d.speed_mph, isnan(d.pack_volts) ? -1.0f : d.pack_volts,
        isnan(d.battery_pct) ? -1.0f : d.battery_pct, isnan(d.watts) ? 0.0f : d.watts / 1000.0f,
        isnan(d.ctrl_temp_c) ? -99.0f : d.ctrl_temp_c, isnan(d.motor_temp_c) ? -99.0f : d.motor_temp_c,
        hud_bms_mode(), st->volts_bms, st->wheel_mm[st->bike], st->poles[st->bike], rssi);
}

bool hud_remote_built(void) { return true; }

void hud_remote_init(void)
{
    memset(s_link, -1, sizeof s_link);
    emg_rs_config_t c = {
        .product = "hud-349",
        .fw = esp_app_get_description()->version,
        .queue_bytes = 128 * 1024,
        .history_bytes = 512 * 1024,   /* "off memory": minutes of BLE before the session */
        .pin_core = 0,                 /* any core: no CAN task here; prio 3 stays below LVGL (4) */
        .task_prio = 3,
        .status_fn = status_json,
    };
    s_ok = emg_rs_init(&c) == ESP_OK;
}
esp_err_t hud_remote_start(void) { return s_ok ? emg_rs_start() : ESP_ERR_INVALID_STATE; }
void hud_remote_stop(void) { if (s_ok) emg_rs_stop(); }
hud_rs_state_t hud_remote_state(void) { return s_ok ? (hud_rs_state_t)emg_rs_state() : HR_OFF; }
const char *hud_remote_code(void) { return s_ok ? emg_rs_code() : ""; }
uint32_t hud_remote_left(void) { return s_ok ? emg_rs_seconds_left() : 0; }
const char *hud_remote_end_reason(void) { return s_ok ? emg_rs_end_reason() : ""; }
const char *hud_remote_error(void) { return s_ok ? emg_rs_last_error() : "not started"; }

#else   /* public build without the private library */
bool hud_remote_built(void) { return false; }
void hud_remote_init(void) {}
esp_err_t hud_remote_start(void) { return ESP_ERR_NOT_SUPPORTED; }
void hud_remote_stop(void) {}
hud_rs_state_t hud_remote_state(void) { return HR_OFF; }
const char *hud_remote_code(void) { return ""; }
uint32_t hud_remote_left(void) { return 0; }
const char *hud_remote_end_reason(void) { return ""; }
const char *hud_remote_error(void) { return "not in this build"; }
void hud_remote_gattc_evt(int event, int gif, const void *param) {}
void hud_remote_gattc_write(int gif, uint16_t handle, const uint8_t *data, uint16_t len, bool no_rsp) {}
#endif
