/*
 * Fardriver (YuanQu FOC, ND-series) motor controller over its BLE dongle.
 * READ-ONLY: the only thing ever sent is the short "send me address X" request the
 * FarDriver app uses to pull telemetry. No setting write frame exists in this file.
 *
 * Sources
 *  - Frame, CRC, address table, field layouts (E2/E8/D6/EE/F4):
 *      https://github.com/jackhumbert/fardriver-controllers  (README.md, fardriver.hpp)
 *    status packet = 0xAA, id(6 bit)|flags(2 bit), 12 data bytes, CRC16 (2 bytes, LE);
 *    id indexes flash_read_addr[55].
 *  - BLE service 0xFFE0 / characteristic 0xFFEC (notify + write-no-rsp), the CRC form
 *    (init 0x7F3C, poly 0xA001, LE) and the 4-byte read request 09 01 <addr> <crc lo>:
 *    Kevin's own working NimBLE dashboard, "Dashboard Fardriver/main/ble_fardriver.cpp"
 *    (ran against a real ND72450 controller). No public document found for the request frame.
 *  - Serial/BLE background: https://endless-sphere.com/sphere/threads/fardriver-ble-communication.128344/
 *    (page blocked automated fetch; listed for Kevin to read, nothing was taken from it).
 *
 * Priority: CAN > BeeLatch > Fardriver/VESC > ANT BMS (same rule as the VESC client).
 * Speed needs motor pole pairs + wheel size (HUD_FARDRIVER_*), 0 = "--".
 * NOT yet verified on a real controller through this HUD.
 */
#include "ble_fardriver.h"

#include <math.h>
#include <string.h>
#include <stdio.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_gattc_api.h"
#include "esp_gatt_common_api.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "telemetry.h"
#include "net_ota.h"

static const char *TAG = "fard";

#define GATT_APP_ID 4
#define SVC_UUID16  0xFFE0
#define CHR_UUID16  0xFFEC

static const uint8_t ADDR_TABLE[55] = {
    0xE2,0xE8,0xEE,0xE4,0x06,0x0C,0x12,0xE2,0xE8,0xEE,0x18,0x1E,0x24,0x2A,
    0xE2,0xE8,0xEE,0x30,0x5D,0x63,0x69,0xE2,0xE8,0xEE,0x7C,0x82,0x88,0x8E,
    0xE2,0xE8,0xEE,0x94,0x9A,0xA0,0xA6,0xE2,0xE8,0xEE,0xAC,0xB2,0xB8,0xBE,
    0xE2,0xE8,0xEE,0xC4,0xCA,0xD0,0xE2,0xE8,0xEE,0xD6,0xDC,0xF4,0xFA
};
/* Addresses we actually use; E2 (speed, gear, faults) and E8 (volts, amps) most often. */
static const uint8_t POLL_SEQ[] = { 0xE2, 0xE8, 0xEE, 0xE2, 0xE8, 0xD6, 0xE2, 0xE8, 0xF4 };

static volatile fd_state_t s_state = FD_IDLE;
static esp_gatt_if_t s_if = ESP_GATT_IF_NONE;
static uint16_t s_conn, s_svc_start, s_svc_end, s_chr;
static esp_bd_addr_t s_peer;
static char s_name[32];
static int64_t s_last_scan_us, s_last_data_us, s_last_poll_us;
static int s_poll_i;

static int64_t s_connect_us;
static int s_poles = CONFIG_HUD_FARDRIVER_POLE_PAIRS, s_wheel_mm = CONFIG_HUD_FARDRIVER_WHEEL_MM;   /* runtime speed calibration */
static bool s_auto = true, s_saved;
static uint8_t s_saved_addr[6], s_saved_type;
static char s_saved_name[32];

/* newest decoded values, each with its own receive time (us) */
typedef struct { float v; int64_t us; } fv_t;
static struct {
    fv_t volts, amps, phase_a, rpm_raw, ctrl_t, motor_t, soc;
    int gear; bool reverse; int64_t status_us; uint32_t faults;
} s_d;

static uint8_t s_ring[64];
static int s_ring_len;

/* ---------------------------------------------------------------- NVS */
static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("fard", NVS_READWRITE, &h) != ESP_OK) return;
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
    if (nvs_open("fard", NVS_READONLY, &h) != ESP_OK) return;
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

fd_state_t fardriver_state(void) { return s_state; }
const char *fardriver_name(void) { return s_state != FD_IDLE ? s_name : s_saved_name; }
bool fardriver_auto(void) { return s_auto; }
bool fardriver_saved(void) { return s_saved; }
void fardriver_set_speed_cal(int pole_pairs, int wheel_mm) { s_poles = pole_pairs; s_wheel_mm = wheel_mm; }
float fardriver_raw_speed(void) { return s_d.rpm_raw.us ? s_d.rpm_raw.v : NAN; }
void fardriver_set_auto(bool on) { s_auto = on; save(); }

void fardriver_forget(void)
{
    s_saved = false;
    s_saved_name[0] = 0;
    save();
    if (s_state != FD_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}

void fardriver_connect(const ble_found_t *dev)
{
    if (s_if == ESP_GATT_IF_NONE || s_state != FD_IDLE) return;
    ble_scan_stop();
    memcpy(s_peer, dev->addr, 6);
    snprintf(s_name, sizeof s_name, "%s", dev->name[0] ? dev->name : "Fardriver");
    memcpy(s_saved_addr, dev->addr, 6);
    s_saved_type = dev->addr_type;
    snprintf(s_saved_name, sizeof s_saved_name, "%s", s_name);
    s_saved = true;
    save();
    ESP_LOGI(TAG, "connecting to %s (%d dBm)", s_name, dev->rssi);
    s_state = FD_CONNECTING;
    s_connect_us = esp_timer_get_time();
    if (esp_ble_gattc_open(s_if, s_peer, dev->addr_type, true) != ESP_OK) s_state = FD_IDLE;
}

/* ---------------------------------------------------------------- protocol */
/* CRC-16/ARC variant: init 0x7F3C, poly 0xA001 (reflected), stored little-endian. */
static uint16_t crc16(const uint8_t *d, int n)
{
    uint16_t c = 0x7F3C;
    for (int i = 0; i < n; i++) {
        c ^= d[i];
        for (int k = 0; k < 8; k++) c = (c & 1) ? (uint16_t)((c >> 1) ^ 0xA001) : (uint16_t)(c >> 1);
    }
    return c;
}

static bool other_source_live(void)
{
    telemetry_t d;
    telemetry_get(&d);
    return d.link == LINK_UP && d.source && strcmp(d.source, "FARDRIVER") != 0 && strcmp(d.source, "VESC") != 0 && strcmp(d.source, "TORP") != 0 &&
           strcmp(d.source, "ANT BMS") != 0 && esp_log_timestamp() - d.updated_ms < 1500;
}

#define FRESH_US 3000000
#define HOLD_US 15000000   /* temps arrive one packet type at a time: hold the last value */
static float fresh(const fv_t *f, int64_t now) { return (f->us && now - f->us < FRESH_US) ? f->v : NAN; }
static float fresh_hold(const fv_t *f, int64_t now) { return (f->us && now - f->us < HOLD_US) ? f->v : NAN; }

static void publish(void)
{
    int64_t now = esp_timer_get_time();
    if (!s_d.status_us || now - s_d.status_us > FRESH_US) return;
    if (other_source_live()) return;
    telemetry_t t;
    telemetry_blank(&t, "FARDRIVER");
    t.link = LINK_UP;
    t.pack_volts = fresh(&s_d.volts, now);
    t.battery_amps = fresh(&s_d.amps, now);
    if (!isnan(t.pack_volts) && !isnan(t.battery_amps)) t.watts = t.pack_volts * t.battery_amps;
    t.ctrl_temp_c = fresh_hold(&s_d.ctrl_t, now);
    t.motor_temp_c = fresh_hold(&s_d.motor_t, now);
    t.phase_amps = fresh(&s_d.phase_a, now);
    t.battery_pct = fresh(&s_d.soc, now);    /* the controller's own estimate; NAN when it reports 0 */
    t.gear = s_d.gear == 0 ? GEAR_ECO : s_d.gear == 1 ? GEAR_DAILY : GEAR_SPORT;   /* 3 = boost, shown as SPORT */
    t.reverse = s_d.reverse;
    t.fault_bits = s_d.faults;
    float rpm = fresh(&s_d.rpm_raw, now);
    if (!isnan(rpm) && s_poles > 0 && s_wheel_mm > 0) {
        /* raw speed word x4 / pole pairs = wheel rpm (formula from Kevin's Dashboard Fardriver) */
        float wheel_rpm = rpm * 4.0f / s_poles;
        t.speed_mph = wheel_rpm * (float)M_PI * (s_wheel_mm / 1000.0f) * 60.0f / 1000.0f * 0.621371f;
    }
    telemetry_publish(&t);
}

static uint16_t u16(const uint8_t *p, int i) { return (uint16_t)(p[i] | (p[i + 1] << 8)); }
static int16_t s16(const uint8_t *p, int i) { return (int16_t)u16(p, i); }
static float phase24(const uint8_t *p, int i)   /* big_end_24b: 1.953125 * sqrt(raw) (jackhumbert; unverified) */
{
    uint32_t r = ((uint32_t)p[i] << 16) | ((uint32_t)p[i + 1] << 8) | p[i + 2];
    return 1.953125f * sqrtf((float)r);
}

static void on_packet(const uint8_t *k)
{
    int id = k[1] & 0x3F;
    if (id >= 55) return;
    uint8_t addr = ADDR_TABLE[id];
    const uint8_t *p = k + 2;       /* the 12 data bytes */
    int64_t now = esp_timer_get_time();
    s_last_data_us = now;
    switch (addr) {
    case 0xE2:   /* status bits, protect flags, speed word */
        s_d.gear = (p[0] >> 2) & 3;
        s_d.reverse = (p[0] & 0x02) != 0;                 /* jackhumbert: bit0 forward, bit1 reverse (verify) */
        s_d.faults = p[2] | ((uint32_t)(p[3] & 0x7F) << 8);   /* bit 15 of the flag word is "brake", not a fault */
        s_d.rpm_raw = (fv_t){ fabsf((float)s16(p, 6)), now };
        s_d.status_us = now;
        break;
    case 0xE8: {
        float v = u16(p, 0) / 10.0f, a = s16(p, 4) / 4.0f;
        if (v >= 0 && v <= 200) s_d.volts = (fv_t){ v, now };
        if (a >= -200 && a <= 600) s_d.amps = (fv_t){ a, now };   /* + draw, - regen (as the old dashboard) */
        break;
    }
    case 0xEE: {
        float a = phase24(p, 4), c = phase24(p, 7);
        s_d.phase_a = (fv_t){ a > c ? a : c, now };
        static int n;
        if ((n++ % 50) == 0) ESP_LOGI(TAG, "EE raw %02X%02X%02X %02X%02X%02X -> A %.0f C %.0f", p[4], p[5], p[6], p[7], p[8], p[9], a, c);
        break;
    }
    case 0xD6:   /* MOSFET temperature */
        s_d.ctrl_t = (fv_t){ (float)s16(p, 10), now };
        break;
    case 0xF4:   /* motor temperature, controller SOC */
        s_d.motor_t = (fv_t){ (float)s16(p, 0), now };
        s_d.soc = (fv_t){ p[3] >= 1 && p[3] <= 100 ? (float)p[3] : NAN, p[3] >= 1 && p[3] <= 100 ? now : 0 };
        break;
    default:
        return;
    }
    static int c;
    if (addr == 0xE8 && (c++ % 25) == 0)
        ESP_LOGI(TAG, "%.1f V %.1f A ph %.0f ctrl %.0f mot %.0f gear %d flt 0x%04lX", s_d.volts.v, s_d.amps.v,
                 isnan(fresh(&s_d.phase_a, now)) ? -1.0 : (double)s_d.phase_a.v, s_d.ctrl_t.v, s_d.motor_t.v, s_d.gear, (unsigned long)s_d.faults);
    publish();
}

static void feed(const uint8_t *b, int n)
{
    if (n > (int)sizeof s_ring) return;
    if (s_ring_len + n > (int)sizeof s_ring) s_ring_len = 0;
    memcpy(s_ring + s_ring_len, b, n);
    s_ring_len += n;
    for (;;) {
        while (s_ring_len && s_ring[0] != 0xAA) memmove(s_ring, s_ring + 1, --s_ring_len);
        if (s_ring_len < 16) return;
        uint16_t want = (uint16_t)(s_ring[14] | (s_ring[15] << 8));
        if (crc16(s_ring, 14) == want) {
            on_packet(s_ring);
            memmove(s_ring, s_ring + 16, s_ring_len - 16);
            s_ring_len -= 16;
        } else {
            memmove(s_ring, s_ring + 1, --s_ring_len);   /* resync */
        }
    }
}

/* The app's "read address" request: 09 01 <addr> <crc lo>. This is a read; nothing is changed. */
static void request(uint8_t addr)
{
    if (s_state != FD_CONNECTED || !s_chr) return;
    uint8_t pkt[4] = { 0x09, 0x01, addr, 0 };
    pkt[3] = (uint8_t)(crc16(pkt, 3) & 0xFF);
    esp_ble_gattc_write_char(s_if, s_conn, s_chr, 4, pkt, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
}

/* ---------------------------------------------------------------- faults */
static const char *FAULT_NAMES[15] = { "HALL", "THROTTLE", "OVERCURRENT", "PHASE SURGE", "VOLTAGE", "ALARM", "MOTOR TEMP", "CTRL TEMP",
                                       "PHASE OVERFLOW", "PHASE ZERO", "PHASE PROT", "LINE ZERO", "MOSFET HIGH", "MOSFET LOW", "MOE CURRENT" };
void fardriver_fault_text(uint32_t bits, char *out, size_t n)
{
    if (!n) return;
    out[0] = 0;
    size_t len = 0;
    for (int i = 0; i < 15; i++) {
        if (!(bits & (1u << i))) continue;
        int w = snprintf(out + len, n - len, "%s%s", len ? ", " : "", FAULT_NAMES[i]);
        if (w < 0 || (size_t)w >= n - len) { out[n - 1] = 0; return; }
        len += w;
    }
}

/* ---------------------------------------------------------------- GATT */
static void gattc_cb(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    switch (ev) {
    case ESP_GATTC_REG_EVT:
        s_if = gif;
        break;
    case ESP_GATTC_OPEN_EVT:
        if (p->open.status != ESP_GATT_OK) { ESP_LOGW(TAG, "connect failed (%d)", p->open.status); s_state = FD_IDLE; break; }
        s_conn = p->open.conn_id;
        s_svc_start = s_svc_end = s_chr = 0;
        s_ring_len = 0;
        memset(&s_d, 0, sizeof s_d);
        esp_ble_gattc_send_mtu_req(gif, s_conn);
        esp_ble_gattc_search_service(gif, s_conn, NULL);
        break;
    case ESP_GATTC_SEARCH_RES_EVT: {
        const esp_bt_uuid_t *u = &p->search_res.srvc_id.uuid;
        if (u->len == ESP_UUID_LEN_16 && u->uuid.uuid16 == SVC_UUID16) { s_svc_start = p->search_res.start_handle; s_svc_end = p->search_res.end_handle; }
        break;
    }
    case ESP_GATTC_SEARCH_CMPL_EVT: {
        if (!s_svc_start) { ESP_LOGW(TAG, "no FFE0 service (not a Fardriver dongle?)"); esp_ble_gattc_close(gif, s_conn); break; }
        esp_bt_uuid_t cu = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = CHR_UUID16 };
        esp_gattc_char_elem_t ch;
        uint16_t cnt = 1;
        if (esp_ble_gattc_get_char_by_uuid(gif, s_conn, s_svc_start, s_svc_end, cu, &ch, &cnt) != ESP_GATT_OK || !cnt) {
            ESP_LOGW(TAG, "no FFEC characteristic"); esp_ble_gattc_close(gif, s_conn); break;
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
        s_state = FD_CONNECTED;
        s_last_data_us = esp_timer_get_time();
        s_poll_i = 0;
        ESP_LOGI(TAG, "connected to %s", s_name);
        break;
    }
    case ESP_GATTC_NOTIFY_EVT:
        feed(p->notify.value, p->notify.value_len);
        break;
    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGI(TAG, "disconnected (0x%x)", p->disconnect.reason);
        s_state = FD_IDLE;
        break;
    default:
        break;
    }
}

bool fardriver_name_match(const char *n)
{
    return n && n[0] && (strcasestr(n, "yuanqu") || strcasestr(n, "yuan qu") || strcasestr(n, "fardriver"));
}

static void mgr_task(void *arg)
{
    static ble_found_t found[BLE_SCAN_MAX_DEVICES];
    bool was_scanning = false;
    int tick = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(50));
        int64_t now = esp_timer_get_time();
        if (!net_up() && now < 25000000) { was_scanning = ble_scan_running(); continue; }
        if (s_state == FD_CONNECTED) {
            if (now - s_last_poll_us > 100000) {
                s_last_poll_us = now;
                request(POLL_SEQ[s_poll_i]);
                s_poll_i = (s_poll_i + 1) % (int)sizeof POLL_SEQ;
            }
            if (now - s_last_data_us > 8000000) { ESP_LOGW(TAG, "no data, reconnecting"); esp_ble_gattc_close(s_if, s_conn); s_last_data_us = now; }
            continue;
        }
        if (s_state == FD_CONNECTING && now - s_connect_us > 10000000) {
            ESP_LOGW(TAG, "connect timeout, cancelling");
            esp_ble_gattc_close(s_if, s_conn);
            s_state = FD_IDLE;   /* a late OPEN_EVT is handled like a fresh connect */
            s_connect_us = now;
        }
        if ((tick++ % 10) != 0) continue;   /* idle: act every 500 ms */
        if (!ble_ready() || s_state != FD_IDLE || !s_auto) { was_scanning = ble_scan_running(); continue; }
        bool scanning = ble_scan_running();
        if (was_scanning && !scanning) {
            int n = ble_scan_results(found, BLE_SCAN_MAX_DEVICES);
            const ble_found_t *pick = NULL;
            for (int i = 0; i < n && !pick; i++) {
                /* the dongle changes its BT address, so a saved one also matches by name at any RSSI */
                if (s_saved) {
                    if (!memcmp(found[i].addr, s_saved_addr, 6) ||
                        (s_saved_name[0] && found[i].name[0] && !strcmp(found[i].name, s_saved_name))) pick = &found[i];
                } else if (fardriver_name_match(found[i].name) && found[i].rssi > -97) pick = &found[i];
            }
            if (pick) fardriver_connect(pick);
        } else if (!scanning && now - s_last_scan_us > 14000000) {
            s_last_scan_us = now;
            ble_scan_start(4);
        }
        was_scanning = ble_scan_running();
    }
}

void fardriver_start(void)
{
    load();
    if (esp_ble_gattc_app_register(GATT_APP_ID) != ESP_OK) { ESP_LOGE(TAG, "GATT app register failed"); return; }
    xTaskCreate(mgr_task, "fard", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "auto-connect %s, saved: %s", s_auto ? "ON" : "OFF", s_saved ? s_saved_name : "none");
}

bool fardriver_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    if (ev == ESP_GATTC_REG_EVT) {
        if (p->reg.app_id != GATT_APP_ID) return false;
        gattc_cb(ev, gif, p);
        return true;
    }
    if (s_if == ESP_GATT_IF_NONE || gif != s_if) return false;
    if (s_state == FD_IDLE && ev != ESP_GATTC_OPEN_EVT) return false;
    gattc_cb(ev, gif, p);
    return true;
}

void fardriver_disconnect(void)
{
    if (s_state != FD_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}
