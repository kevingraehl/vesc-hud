/*
 * ANT BMS over Bluetooth (aftermarket packs; Bluedroid GATT client over the C6).
 *
 * Protocol ported from the 3.5 HUD's ant.c, which ported Kevin's working client
 * (Dashboard Fardriver/main/ble_ant_bms.cpp; syssi/esphome-ant-bms based):
 *   advertised name "ANT-...", service FFE0, characteristic FFE1 = write AND notify.
 *   Request 5A 5A 00 00 01 01 every 2 s -> 140-byte status frame, header AA 55 AA FF,
 *   big-endian fields, split over several notifications.
 * NOT yet verified against a real ANT BMS on this HUD.
 *
 * Priority: CAN > BeeLatch > ANT. ANT data goes to the shared telemetry (and so
 * to RIDE / CELLS / DATA) only while no other source is live; the ANT BMS page
 * always shows the ANT values.
 */
#include "ble_ant.h"

#include <math.h>
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_gattc_api.h"
#include "esp_gatt_common_api.h"
#include "nvs.h"
#include "telemetry.h"
#include "net_ota.h"

static const char *TAG = "ant";

#define FRAME_LEN 140
static const uint8_t REQ[6] = { 0x5A, 0x5A, 0x00, 0x00, 0x01, 0x01 };

static const char *CHG_STR[16] = { "Off", "On", "Overcharge prot", "Overcurrent prot", "Battery full", "Overpressure", "Batt over temp", "MOS over temp", "Abnormal current", "Balance dropped", "Board over temp", "Unknown", "Unknown", "DSG MOS abnormal", "Unknown", "Manual off" };
static const char *DSG_STR[16] = { "Off", "On", "Overdischarge prot", "Overcurrent prot", "Unknown", "Undervoltage", "Batt over temp", "MOS over temp", "Abnormal current", "Balance dropped", "Board over temp", "CHG MOS on", "Short circuit", "DSG MOS abnormal", "Start exception", "Manual off" };
static const char *BAL_STR[11] = { "Off", "Limit equil", "CHG diff balance", "Balance over temp", "Auto equalize", "Unknown", "Unknown", "Unknown", "Unknown", "Unknown", "Board over temp" };
const char *ant_chg_str(int v) { return (v >= 0 && v < 16) ? CHG_STR[v] : "?"; }
const char *ant_dsg_str(int v) { return (v >= 0 && v < 16) ? DSG_STR[v] : "?"; }
const char *ant_bal_str(int v) { return (v >= 0 && v < 11) ? BAL_STR[v] : "?"; }

static volatile ant_state_t s_state = ANT_IDLE;
static esp_gatt_if_t s_if = ESP_GATT_IF_NONE;
static uint16_t s_conn, s_svc_start, s_svc_end, s_chr;
static esp_bd_addr_t s_peer;
static char s_name[32];
static uint8_t s_rx[FRAME_LEN];
static int s_rx_len;
static bool s_rx_on;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static ant_data_t s_data;
static int64_t s_data_us, s_last_scan_us;

static bool s_auto = true, s_saved;
static uint8_t s_saved_addr[6], s_saved_type;
static char s_saved_name[32];

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("ant", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "auto", s_auto);
    nvs_set_u8(h, "saved", s_saved);
    nvs_set_blob(h, "addr", s_saved_addr, 6);
    nvs_set_u8(h, "type", s_saved_type);
    nvs_set_str(h, "name", s_saved_name);
    nvs_commit(h);
    nvs_close(h);
}

static void load(void)
{
    nvs_handle_t h;
    if (nvs_open("ant", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v;
    size_t n = 6;
    if (nvs_get_u8(h, "auto", &v) == ESP_OK) s_auto = v;
    if (nvs_get_u8(h, "saved", &v) == ESP_OK) s_saved = v;
    nvs_get_blob(h, "addr", s_saved_addr, &n);
    nvs_get_u8(h, "type", &s_saved_type);
    n = sizeof s_saved_name;
    nvs_get_str(h, "name", s_saved_name, &n);
    nvs_close(h);
}

ant_state_t ant_state(void) { return s_state; }
const char *ant_name(void) { return s_state != ANT_IDLE ? s_name : s_saved_name; }
bool ant_auto(void) { return s_auto; }
bool ant_saved(void) { return s_saved; }
void ant_set_auto(bool on) { s_auto = on; save(); }

void ant_forget(void)
{
    s_saved = false;
    s_saved_name[0] = 0;
    save();
    if (s_state != ANT_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}

bool ant_get(ant_data_t *out)
{
    portENTER_CRITICAL(&s_mux);
    *out = s_data;
    int64_t at = s_data_us;
    portEXIT_CRITICAL(&s_mux);
    if (!out->valid || !at) { out->valid = false; return false; }
    out->age_ms = (int)((esp_timer_get_time() - at) / 1000);
    if (out->age_ms > 6000) { out->valid = false; return false; }   /* stale: UI shows "--" */
    return true;
}

void ant_connect(const ble_found_t *dev)
{
    if (s_if == ESP_GATT_IF_NONE || s_state != ANT_IDLE) return;
    ble_scan_stop();
    memcpy(s_peer, dev->addr, 6);
    snprintf(s_name, sizeof s_name, "%s", dev->name[0] ? dev->name : "ANT BMS");
    memcpy(s_saved_addr, dev->addr, 6);
    s_saved_type = dev->addr_type;
    snprintf(s_saved_name, sizeof s_saved_name, "%s", s_name);
    s_saved = true;
    save();
    ESP_LOGI(TAG, "connecting to %s (%d dBm)", s_name, dev->rssi);
    s_state = ANT_CONNECTING;
    if (esp_ble_gattc_open(s_if, s_peer, dev->addr_type, true) != ESP_OK) s_state = ANT_IDLE;
}

/* ---------------------------------------------------------------- frame */
static uint16_t g16(const uint8_t *d, int i) { return (uint16_t)((d[i] << 8) | d[i + 1]); }
static uint32_t g32(const uint8_t *d, int i) { return ((uint32_t)d[i] << 24) | ((uint32_t)d[i + 1] << 16) | ((uint32_t)d[i + 2] << 8) | d[i + 3]; }

static bool other_source_live(void)
{
    telemetry_t d;
    telemetry_get(&d);
    return d.link == LINK_UP && d.source && strcmp(d.source, "ANT BMS") != 0 &&
           esp_log_timestamp() - d.updated_ms < 1500;
}

static void parse(const uint8_t *d)   /* offsets exactly as the reference client */
{
    if (d[0] != 0xAA || d[1] != 0x55 || d[2] != 0xAA || d[3] != 0xFF) return;
    ant_data_t nd;
    memset(&nd, 0, sizeof nd);
    nd.volts = g16(d, 4) * 0.1f;
    uint8_t det = d[123];
    nd.n_cells = (det >= 4 && det <= 32) ? det : 0;
    if (!nd.n_cells) {
        for (int i = 0; i < 32; i++) if (g16(d, 6 + i * 2) > 500) nd.n_cells = i + 1;
        if (nd.n_cells < 4) nd.n_cells = 20;
    }
    nd.cmin = 99;
    for (int i = 0; i < 32; i++) {
        float v = g16(d, 6 + i * 2) * 0.001f;
        nd.cell_v[i] = v;
        if (i < nd.n_cells && v > 0.5f) {
            if (v < nd.cmin) { nd.cmin = v; nd.cmin_i = i; }
            if (v > nd.cmax) { nd.cmax = v; nd.cmax_i = i; }
        }
    }
    if (nd.cmax < nd.cmin) nd.cmin = nd.cmax = 0;
    nd.cdelta = nd.cmax - nd.cmin;
    nd.amps = (int32_t)g32(d, 70) * 0.1f;          /* + discharge, - charge (reference client) */
    nd.soc = d[74];
    nd.cap_set_ah = g32(d, 75) * 0.000001f;
    nd.cap_rem_ah = g32(d, 79) * 0.000001f;
    nd.cycle_ah = g32(d, 83) * 0.001f;
    nd.runtime_s = g32(d, 87);
    for (int i = 0; i < 6; i++) {
        int16_t t = (int16_t)g16(d, 91 + i * 2);
        nd.temp[i] = (t == -40) ? ANT_NO_TEMP : t;   /* -40 = no sensor */
    }
    nd.chg = d[103];
    nd.dsg = d[104];
    nd.bal = d[105];
    nd.power_w = (float)(int32_t)g32(d, 111);
    if (nd.amps == 0.0f && nd.power_w > 9000.0f) nd.power_w = 0;   /* bogus 9999 W when idle */
    nd.valid = true;

    portENTER_CRITICAL(&s_mux);
    s_data = nd;
    s_data_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_mux);

    static int n;
    if ((n++ % 10) == 0)
        ESP_LOGI(TAG, "%dS %.1f V %.1f A %.0f%% delta %.0f mV chg=%s dsg=%s", nd.n_cells, nd.volts, nd.amps,
                 nd.soc, nd.cdelta * 1000, ant_chg_str(nd.chg), ant_dsg_str(nd.dsg));

    if (other_source_live()) return;   /* CAN / BeeLatch first */
    telemetry_t t;
    telemetry_blank(&t, "ANT BMS");
    t.link = LINK_UP;
    t.pack_volts = nd.volts;
    t.battery_amps = nd.amps;
    t.watts = nd.volts * nd.amps;
    t.battery_pct = nd.soc;
    t.n_cells = nd.n_cells < TELEM_MAX_CELLS ? nd.n_cells : TELEM_MAX_CELLS;
    for (int i = 0; i < t.n_cells; i++) t.cell_mv[i] = (uint16_t)lroundf(nd.cell_v[i] * 1000);
    t.cell_low_mv = (int)lroundf(nd.cmin * 1000);
    t.cell_high_mv = (int)lroundf(nd.cmax * 1000);
    int nt = 0;
    for (int i = 0; i < 6 && nt < TELEM_MAX_TEMPS; i++) {
        if (nd.temp[i] == ANT_NO_TEMP) continue;
        t.temps_c[nt++] = nd.temp[i];
        if (i >= 2 && (isnan(t.pack_temp_c) || nd.temp[i] > t.pack_temp_c)) t.pack_temp_c = nd.temp[i];   /* T1..T4 = pack */
    }
    t.n_temps = nt;
    telemetry_publish(&t);
}

/* ------------------------------------------------------------ control writes
 * syssi/esphome-ant-bms (components/ant_bms_ble/ant_bms_ble.cpp, button/ and switch/):
 * every write is preceded by an auth frame (function 0x23, address 0x016A, ASCII
 * "123456789abc"), then 7E A1 51 <addr lo> <addr hi> 00 <crc16 lo/hi> AA 55.
 * CRC = CRC-16/MODBUS over bytes 1..n-5 (checked against the published vectors).
 * Shutdown (0x0B), factory reset (0x0C) and reset hardware (0x2A) are NOT offered. */
static uint16_t crc16m(const uint8_t *d, int n)
{
    uint16_t c = 0xFFFF;
    while (n--) { c ^= *d++; for (int i = 0; i < 8; i++) c = (c & 1) ? (c >> 1) ^ 0xA001 : c >> 1; }
    return c;
}

static const uint16_t CMD_REG[ANT_CMD_COUNT] = { 0x0009, 0x0006, 0x0004, 0x0003, 0x0001, 0x000D, 0x000E };
static const char *const CMD_NAME[ANT_CMD_COUNT] = { "RESTART", "CHG ON", "CHG OFF", "DSG ON", "DSG OFF", "BAL ON", "BAL OFF" };

const char *ant_cmd_blocked(void)
{
    if (s_state != ANT_CONNECTED || !s_chr) return "ANT BMS not connected";
    telemetry_t d;
    telemetry_get(&d);
    if (d.ready == 1) return "Bike is READY";
    if (!isnan(d.speed_mph) && d.speed_mph > 0.3f) return "Bike is moving";
    return NULL;
}

static void cmd_task(void *arg)
{
    ant_cmd_t c = (ant_cmd_t)(intptr_t)arg;
    uint8_t auth[22] = { 0x7E, 0xA1, 0x23, 0x6A, 0x01, 0x0C };
    memcpy(auth + 6, "123456789abc", 12);
    uint16_t k = crc16m(auth + 1, 17);
    auth[18] = k & 0xFF; auth[19] = k >> 8; auth[20] = 0xAA; auth[21] = 0x55;
    uint8_t w[10] = { 0x7E, 0xA1, 0x51, CMD_REG[c] & 0xFF, CMD_REG[c] >> 8, 0x00 };
    k = crc16m(w + 1, 5);
    w[6] = k & 0xFF; w[7] = k >> 8; w[8] = 0xAA; w[9] = 0x55;
    char hx[64];
    int o = 0;
    for (int i = 0; i < 22; i++) o += snprintf(hx + o, sizeof hx - o, "%02x", auth[i]);
    ESP_LOGW(TAG, "CMD %s: auth frame %s", CMD_NAME[c], hx);
    esp_err_t e1 = esp_ble_gattc_write_char(s_if, s_conn, s_chr, sizeof auth, auth, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
    vTaskDelay(pdMS_TO_TICKS(200));
    o = 0;
    for (int i = 0; i < 10; i++) o += snprintf(hx + o, sizeof hx - o, "%02x", w[i]);
    esp_err_t e2 = esp_ble_gattc_write_char(s_if, s_conn, s_chr, sizeof w, w, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
    ESP_LOGW(TAG, "CMD %s: write frame %s (auth err %d, write err %d)", CMD_NAME[c], hx, e1, e2);
    vTaskDelete(NULL);
}

bool ant_command(ant_cmd_t c)
{
    if (c < 0 || c >= ANT_CMD_COUNT) return false;
    const char *why = ant_cmd_blocked();
    if (why) { ESP_LOGW(TAG, "CMD %s refused: %s", CMD_NAME[c], why); return false; }
    return xTaskCreate(cmd_task, "antcmd", 3072, (void *)(intptr_t)c, 4, NULL) == pdPASS;
}

static void send_req(void)
{
    if (s_state == ANT_CONNECTED && s_chr)
        esp_ble_gattc_write_char(s_if, s_conn, s_chr, sizeof REQ, (uint8_t *)REQ, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
}

static void gattc_cb(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    switch (ev) {
    case ESP_GATTC_REG_EVT:
        s_if = gif;
        break;
    case ESP_GATTC_OPEN_EVT:
        if (p->open.status != ESP_GATT_OK) { ESP_LOGW(TAG, "connect failed (%d)", p->open.status); s_state = ANT_IDLE; break; }
        s_conn = p->open.conn_id;
        s_svc_start = s_svc_end = s_chr = 0;
        s_rx_on = false;
        esp_ble_gattc_send_mtu_req(gif, s_conn);
        esp_ble_gattc_search_service(gif, s_conn, NULL);
        break;
    case ESP_GATTC_SEARCH_RES_EVT:
        if (p->search_res.srvc_id.uuid.len == ESP_UUID_LEN_16 && p->search_res.srvc_id.uuid.uuid.uuid16 == 0xFFE0) {
            s_svc_start = p->search_res.start_handle;
            s_svc_end = p->search_res.end_handle;
        }
        break;
    case ESP_GATTC_SEARCH_CMPL_EVT: {
        if (!s_svc_start) { ESP_LOGW(TAG, "no FFE0 service"); esp_ble_gattc_close(gif, s_conn); break; }
        esp_gattc_char_elem_t ch;
        uint16_t cnt = 1;
        esp_bt_uuid_t u = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = 0xFFE1 };
        if (esp_ble_gattc_get_char_by_uuid(gif, s_conn, s_svc_start, s_svc_end, u, &ch, &cnt) != ESP_GATT_OK || !cnt) {
            ESP_LOGW(TAG, "no FFE1 characteristic");
            esp_ble_gattc_close(gif, s_conn);
            break;
        }
        s_chr = ch.char_handle;
        esp_ble_gattc_register_for_notify(gif, s_peer, s_chr);
        break;
    }
    case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
        esp_gattc_descr_elem_t de;
        uint16_t cnt = 1;
        esp_bt_uuid_t cccd = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG };
        if (esp_ble_gattc_get_descr_by_char_handle(gif, s_conn, s_chr, cccd, &de, &cnt) == ESP_GATT_OK && cnt) {
            uint8_t on[2] = { 1, 0 };
            esp_ble_gattc_write_char_descr(gif, s_conn, de.handle, 2, on, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
        }
        s_state = ANT_CONNECTED;
        ESP_LOGI(TAG, "connected to %s", s_name);
        send_req();
        break;
    }
    case ESP_GATTC_NOTIFY_EVT: {
        const uint8_t *b = p->notify.value;
        int n = p->notify.value_len;
        if (n >= 4 && b[0] == 0xAA && b[1] == 0x55 && b[2] == 0xAA && b[3] == 0xFF) { s_rx_len = 0; s_rx_on = true; }
        if (n >= 3 && b[0] == 0x7E && b[1] == 0xA1) {   /* reply to a control write */
            char hx[64]; int o = 0;
            for (int i = 0; i < n && i < 20; i++) o += snprintf(hx + o, sizeof hx - o, "%02x", b[i]);
            ESP_LOGW(TAG, "BMS reply (%d bytes): %s", n, hx);
            break;
        }
        if (!s_rx_on) break;
        int c = FRAME_LEN - s_rx_len;
        if (n < c) c = n;
        memcpy(s_rx + s_rx_len, b, c);
        s_rx_len += c;
        if (s_rx_len >= FRAME_LEN) { s_rx_on = false; s_rx_len = 0; parse(s_rx); }
        break;
    }
    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGI(TAG, "disconnected (0x%x)", p->disconnect.reason);
        s_state = ANT_IDLE;
        break;
    default:
        break;
    }
}

static void mgr_task(void *arg)
{
    static ble_found_t found[BLE_SCAN_MAX_DEVICES];
    bool was_scanning = false;
    int tick = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        int64_t now = esp_timer_get_time();
        /* Let Wi-Fi finish joining first (BLE + Wi-Fi share the C6 radio). */
        if (!net_up() && now < 25000000) { was_scanning = ble_scan_running(); continue; }
        if (s_state == ANT_CONNECTED && (++tick % 4) == 0) send_req();   /* every 2 s */
        if (!ble_ready() || s_state != ANT_IDLE || !s_auto) { was_scanning = ble_scan_running(); continue; }
        bool scanning = ble_scan_running();
        if (was_scanning && !scanning) {
            int n = ble_scan_results(found, BLE_SCAN_MAX_DEVICES);
            const ble_found_t *pick = NULL;
            for (int i = 0; i < n && !pick; i++) {
                if (s_saved) { if (memcmp(found[i].addr, s_saved_addr, 6) == 0) pick = &found[i]; }
                else if (strncmp(found[i].name, "ANT-", 4) == 0 && found[i].rssi > -80) pick = &found[i];
            }
            if (pick) ant_connect(pick);
        } else if (!scanning && now - s_last_scan_us > 12000000) {
            s_last_scan_us = now;
            ble_scan_start(4);
        }
        was_scanning = ble_scan_running();
    }
}

void ant_start(void)
{
    load();
    if (esp_ble_gattc_app_register(1) != ESP_OK) { ESP_LOGE(TAG, "GATT app register failed"); return; }
    xTaskCreate(mgr_task, "ant", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "auto-connect %s, saved: %s", s_auto ? "ON" : "OFF", s_saved ? s_saved_name : "none");
}

/* Bluedroid has ONE GATT-client callback for all apps; ble_beelatch.c owns it
 * and forwards events for our gatt_if here. */
bool ant_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    if (ev == ESP_GATTC_REG_EVT) {
        if (p->reg.app_id != 1) return false;
        gattc_cb(ev, gif, p);
        return true;
    }
    if (gif != s_if) return false;
    gattc_cb(ev, gif, p);
    return true;
}

void ant_disconnect(void)   /* OTA: drop the link without forgetting the device */
{
    if (s_state != ANT_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}
