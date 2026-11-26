/*
 * VESC controller over Bluetooth (read-only; Bluedroid GATT client over the C6).
 *
 * Protocol ported from the VESC HUD (ESP32 Display/vesc-hud/components/vesc_core/ble_vesc.c),
 * which is verified on a real FOCBOX Unity: standard VESC serial packets
 *   start(2 = 8-bit len | 3 = 16-bit len) len payload crc16(CCITT, init 0, payload only) 0x03
 * over a BLE UART (Nordic UART 6e400001..., or HM-10 style FFE0/FFE1[/FFE2]).
 * Only COMM_GET_VALUES (id 4) is sent. This client NEVER writes settings.
 * Stock VESC (Bee HUD VESC 4.3, 2026-11-16): reads COMM_FW_VERSION (0) once, then polls
 * COMM_GET_VALUES_SETUP_SELECTIVE (51), which returns the controller's OWN speed (m/s, from
 * its motor poles / gear ratio / wheel setup), battery level (from its battery setup) and
 * currents already summed over every VESC on its CAN bus. Firmware without 51 falls back to
 * the GET_VALUES + CAN-forward path below. Field order checked against vedderb/bldc
 * master comm/commands.c. Still read-only.
 *
 * Priority: CAN > BeeLatch > VESC > ANT BMS.
 * Speed needs the motor pole pairs and wheel size, battery % needs the pack's
 * empty/full voltage; those are per-vehicle Kconfig values (HUD_VESC_*) until a
 * settings page exists. Battery % is a straight voltage-range estimate.
 * NOT yet verified on this HUD.
 *
 * TORP TC500/TC1000 (VESC-based) on its own service ebd40001-0082-4944-9afd-24162b54118c:
 * write ...0002 (no response, 20-byte chunks), notify ...0003. Same framing, but the
 * checksum is the CRC-16/ARC table applied MSB-first. READ-ONLY allowlist: 0 fw version,
 * 4 values, 50 selective values, 96 BMS values, 159 sub 0 (enter password). Nothing
 * else can be sent to a TORP (send_pkt refuses it). It takes ONE Bluetooth link, so
 * while the HUD holds it the phone/TORP app can't connect.
 * Speed = |eRPM| / eRPM-per-mph (default 470, measured at 4-5 mph on the bench);
 * auto-calibrates against the bike's own speed whenever CAN/BeeLatch is also live.
 */
#include "ble_vesc.h"

#include <math.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <strings.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_gattc_api.h"
#include "esp_gatt_common_api.h"
#include "nvs.h"
#include "sdkconfig.h"
#include "telemetry.h"
#include "net_ota.h"

static const char *TAG = "vesc";

#define GATT_APP_ID 3
#define COMM_GET_VALUES 4

static const uint8_t NUS_SVC[16] = { 0x9e,0xca,0xdc,0x24,0x0e,0xe5,0xa9,0xe0,0x93,0xf3,0xa3,0xb5,0x01,0x00,0x40,0x6e };
static const uint8_t TORP_SVC[16] = { 0x8c,0x11,0x54,0x2b,0x16,0x24,0xfd,0x9a,0x44,0x49,0x82,0x00,0x01,0x00,0xd4,0xeb };
#define COMM_FW_VERSION 0
#define COMM_GET_VALUES_SELECTIVE 50
#define COMM_GET_VALUES_SETUP_SEL 51   /* stock VESC: speed + battery level from the controller's own setup */
#define COMM_BMS_GET_VALUES 96
#define COMM_TORP_PASS 159
#define TORP_MASK_FULL 0xFF9FFFFFu   /* bits 21/22 are never parsed by the TORP app */
#define TORP_MASK_STD  0x001FFFFFu
/* eRPM per mph from the controller's own gearing (2026-11-16): 4 pole pairs, 8:1, 0.66 m wheel
 * -> 4 * 8 * 1609 / (pi * 0.66 * 60) = 413.9 */
#define TORP_EPM_DEFAULT 413.9f

static bool s_torp;                  /* connected device is a TORP */
static int  s_setup;                 /* stock VESC: 1 = answers 51, -1 = doesn't (old fw), 0 = unknown */
static int  s_setup_tries;
static char s_fw[40];                /* stock VESC firmware + hardware name, for the log/UI */
static bool s_vesc_only;             /* VESC bike mode: also auto-pick devices advertising the VESC (NUS) service */
static uint32_t s_pass;              /* TORP password, 0 = none */
static float s_epm = TORP_EPM_DEFAULT;
static bool s_epm_cal;              /* s_epm learned from the bike's own speed */
static uint32_t s_mask = TORP_MASK_FULL;
static int s_tpoll, s_tvals;

static volatile vesc_state_t s_state = VESC_IDLE;
static esp_gatt_if_t s_if = ESP_GATT_IF_NONE;
static uint16_t s_conn, s_svc_start, s_svc_end, s_tx, s_rx;
static bool s_nus;
static esp_bd_addr_t s_peer;
static char s_name[32];
static int64_t s_last_scan_us, s_last_data_us;

static bool s_auto = true, s_saved;
static uint8_t s_saved_addr[6], s_saved_type;
static char s_saved_name[32];

static uint8_t s_ring[1400];   /* TORP config replies are up to 501 bytes */
static int s_ring_len;

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("vesc", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u32(h, "pass", s_pass);
    if (s_epm_cal) nvs_set_u32(h, "epmc", (uint32_t)(s_epm * 10.0f));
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
    if (nvs_open("vesc", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v;
    size_t n = 6;
    if (nvs_get_u8(h, "auto", &v) == ESP_OK) s_auto = v;
    if (nvs_get_u8(h, "saved", &v) == ESP_OK) s_saved = v;
    nvs_get_blob(h, "addr", s_saved_addr, &n);
    nvs_get_u8(h, "type", &s_saved_type);
    n = sizeof s_saved_name;
    nvs_get_str(h, "name", s_saved_name, &n);
    uint32_t u;
    if (nvs_get_u32(h, "pass", &u) == ESP_OK) s_pass = u;
    if (nvs_get_u32(h, "epmc", &u) == ESP_OK && u >= 1000 && u <= 30000) { s_epm = u / 10.0f; s_epm_cal = true; }
    nvs_close(h);
}

vesc_state_t vesc_state(void) { return s_state; }
const char *vesc_name(void) { return s_state != VESC_IDLE ? s_name : s_saved_name; }
bool vesc_auto(void) { return s_auto; }
bool vesc_saved(void) { return s_saved; }
void vesc_set_auto(bool on) { s_auto = on; save(); }

static bool s_torp_only;
void vesc_set_torp_only(bool on) { s_torp_only = on; }
void vesc_set_vesc_only(bool on) { s_vesc_only = on; }
const char *vesc_fw(void) { return s_state == VESC_CONNECTED ? s_fw : ""; }
bool vesc_is_torp(void) { return s_torp && s_state != VESC_IDLE; }
bool vesc_has_password(void) { return s_pass != 0; }
float vesc_torp_epm(void) { return s_epm; }
void vesc_set_password(uint32_t pass)
{
    s_pass = pass;
    save();
    if (s_state != VESC_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);   /* reconnect logs in */
}

void vesc_forget(void)
{
    s_saved = false;
    s_pass = 0;
    s_saved_name[0] = 0;
    save();
    if (s_state != VESC_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}

void vesc_connect(const ble_found_t *dev)
{
    if (s_if == ESP_GATT_IF_NONE || s_state != VESC_IDLE) return;
    ble_scan_stop();
    memcpy(s_peer, dev->addr, 6);
    snprintf(s_name, sizeof s_name, "%s", dev->name[0] ? dev->name : "VESC");
    memcpy(s_saved_addr, dev->addr, 6);
    s_saved_type = dev->addr_type;
    snprintf(s_saved_name, sizeof s_saved_name, "%s", s_name);
    s_saved = true;
    save();
    ESP_LOGI(TAG, "connecting to %s (%d dBm)", s_name, dev->rssi);
    s_state = VESC_CONNECTING;
    if (esp_ble_gattc_open(s_if, s_peer, dev->addr_type, true) != ESP_OK) s_state = VESC_IDLE;
}

/* ---------------------------------------------------------------- protocol */
static uint16_t crc16(const uint8_t *b, unsigned n)
{
    uint16_t c = 0;
    for (unsigned i = 0; i < n; i++) {
        c ^= (uint16_t)b[i] << 8;
        for (int k = 0; k < 8; k++) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
    }
    return c;
}
/* TORP: CRC-16/ARC table (0xA001 reflected) applied MSB-first, as the TORP app does. */
static uint16_t crc_torp(const uint8_t *b, unsigned n)
{
    static uint16_t tab[256];
    static bool init;
    if (!init) {
        for (int i = 0; i < 256; i++) {
            uint16_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (uint16_t)((c >> 1) ^ 0xA001) : (uint16_t)(c >> 1);
            tab[i] = c;
        }
        init = true;
    }
    uint16_t c = 0;
    for (unsigned i = 0; i < n; i++) c = (uint16_t)(tab[((c >> 8) ^ b[i]) & 0xFF] ^ (c << 8));
    return c;
}
static int16_t i16(const uint8_t *b, int *i) { int16_t v = (int16_t)((b[*i] << 8) | b[*i + 1]); *i += 2; return v; }
static int32_t i32(const uint8_t *b, int *i)
{
    int32_t v = ((int32_t)b[*i] << 24) | ((int32_t)b[*i + 1] << 16) | ((int32_t)b[*i + 2] << 8) | b[*i + 3];
    *i += 4;
    return v;
}

static uint32_t be32_(const uint8_t *b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3]; }

static bool other_source_live_d(telemetry_t *dd)
{
    telemetry_t d;
    telemetry_get(&d);
    if (dd) *dd = d;
    return d.link == LINK_UP && d.source && strcmp(d.source, "VESC") != 0 && strcmp(d.source, "TORP") != 0 && strcmp(d.source, "ANT BMS") != 0 &&
           esp_log_timestamp() - d.updated_ms < 1500;
}
static bool other_source_live(void) { return other_source_live_d(NULL); }

/* Up to 4 motors: the controller we're linked to ("local", slot 0) plus up to 3
 * more on its internal CAN bus, found with COMM_PING_CAN and read with
 * COMM_FORWARD_CAN + GET_VALUES (one request in flight at a time; replies carry
 * no id, so the reply belongs to the request we last sent). */
#define COMM_FORWARD_CAN 34
#define COMM_PING_CAN 62
#define MAX_NODES 4
typedef struct { bool ok; int64_t us; float amps, fet, mot, volts; int32_t erpm; uint8_t fault; } node_t;
static node_t s_node[MAX_NODES];
static uint8_t s_ids[MAX_NODES - 1];
static int s_n_ids;
static int s_pending = -9;          /* -9 none, -2 ping, -1 local, 0.. = index into s_ids */
static int64_t s_req_us;
static int s_rr, s_since_ping;

static void publish_all(void)
{
    int64_t now = esp_timer_get_time();
    node_t *l = &s_node[0];
    if (!l->ok || now - l->us > 1500000) return;
    float amps = 0, fet = l->fet, mot = l->mot;
    int32_t erpm = l->erpm;
    uint8_t fault = l->fault;
    int motors = 0;
    for (int i = 0; i <= s_n_ids; i++) {
        node_t *n = &s_node[i];
        if (!n->ok || now - n->us > 1500000) continue;
        motors++;
        amps += n->amps;
        if (n->fet > fet) fet = n->fet;
        if (n->mot > mot) mot = n->mot;
        if (labs(n->erpm) > labs(erpm)) erpm = n->erpm;
        if (n->fault) fault = n->fault;
    }
    static int c;
    if ((c++ % 25) == 0)
        ESP_LOGI(TAG, "%d motor(s) %.1f V %.1f A erpm %ld fet %.1f mot %.1f fault %u", motors, l->volts, amps, (long)erpm, fet, mot, fault);
    if (other_source_live()) return;

    telemetry_t t;
    telemetry_blank(&t, "VESC");
    t.link = LINK_UP;
    t.pack_volts = l->volts;
    t.battery_amps = amps;       /* pack current = sum of each controller's input current */
    t.watts = l->volts * amps;
    t.ctrl_temp_c = fet;
    if (mot > -100 && mot != 0.0f) t.motor_temp_c = mot;   /* exactly 0.0 = no sensor */
    float span = CONFIG_HUD_VESC_FULL_DECIV - CONFIG_HUD_VESC_EMPTY_DECIV;
    if (span > 0) {
        float pct = (l->volts * 10.0f - CONFIG_HUD_VESC_EMPTY_DECIV) / span * 100.0f;
        t.battery_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    }
    if (CONFIG_HUD_VESC_POLE_PAIRS > 0 && CONFIG_HUD_VESC_WHEEL_MM > 0) {
        float rpm = fabsf((float)erpm) / CONFIG_HUD_VESC_POLE_PAIRS;
        t.speed_mph = rpm * (float)M_PI * (CONFIG_HUD_VESC_WHEEL_MM / 1000.0f) * 60.0f / 1000.0f * 0.621371f;
        t.reverse = erpm < 0;
    }
    telemetry_publish(&t);
}

static void on_values(const uint8_t *p, int len)
{
    if (len < 54 || s_pending < -1) return;
    int slot = s_pending + 1;           /* local = 0, CAN node k = k + 1 */
    s_pending = -9;
    if (slot >= MAX_NODES) return;
    int i = 1;   /* skip command id */
    int fet = i16(p, &i), mot = i16(p, &i);
    i += 4;      /* motor current */
    int32_t iin = i32(p, &i);
    i += 8;      /* id, iq */
    i16(p, &i);  /* duty */
    int32_t erpm = i32(p, &i);
    int vin = i16(p, &i);
    i += 4 * 6;                      /* ah, ah_charged, wh, wh_charged, tachometer, tachometer_abs */
    node_t *n = &s_node[slot];
    n->ok = true; n->us = esp_timer_get_time();
    n->volts = vin / 10.0f; n->amps = iin / 100.0f; n->erpm = erpm;
    n->fet = fet / 10.0f; n->mot = mot / 10.0f; n->fault = p[i];
    s_last_data_us = n->us;
    if (slot == 0) publish_all();
}

/* COMM_GET_VALUES_SETUP_SELECTIVE reply: cmd, uint32 mask, then fields in bit order.
 * Bits used: 0 fet (/10), 1 motor temp (/10), 2 motor A total (/100), 3 battery A total (/100),
 * 4 duty (/1000), 5 rpm (int32), 6 speed m/s (/1000), 7 volts (/10), 8 battery level 0..1 (/1000),
 * 16 fault (u8). Sizes from bldc commands.c. */
#define SETUP_MASK 0x000101FFu
static void on_setup(const uint8_t *p, int len)
{
    if (len < 5) return;
    uint32_t mask = be32_(p + 1);
    static const uint8_t SZ[17] = { 2,2,4,4,2,4,4,2,2,4,4,4,4,4,4,4,1 };
    float fet = NAN, mot = NAN, imot = 0, iin = 0, duty = 0, mps = NAN, volts = NAN, lvl = NAN;
    int32_t rpm = 0; uint8_t fault = 0;
    int i = 5;
    for (int bit = 0; bit < 17; bit++) {
        if (!((mask >> bit) & 1)) continue;
        if (i + SZ[bit] > len) return;   /* short reply: drop it */
        int k = i;
        switch (bit) {
        case 0: fet = i16(p, &k) / 10.0f; break;
        case 1: mot = i16(p, &k) / 10.0f; break;
        case 2: imot = i32(p, &k) / 100.0f; break;
        case 3: iin = i32(p, &k) / 100.0f; break;
        case 4: duty = i16(p, &k) / 1000.0f; break;
        case 5: rpm = i32(p, &k); break;
        case 6: mps = i32(p, &k) / 1000.0f; break;
        case 7: volts = i16(p, &k) / 10.0f; break;
        case 8: lvl = i16(p, &k) / 1000.0f; break;
        case 16: fault = p[k]; break;
        default: break;
        }
        i += SZ[bit];
    }
    if (isnan(volts)) return;
    if (s_setup != 1) ESP_LOGI(TAG, "stock VESC answers setup values (51): speed + battery from the controller's setup");
    s_setup = 1;
    s_pending = -9;
    s_last_data_us = esp_timer_get_time();
    s_node[0] = (node_t){ .ok = true, .us = s_last_data_us, .amps = iin, .fet = fet, .mot = mot, .volts = volts, .erpm = rpm, .fault = fault };
    s_n_ids = 0;
    static int c;
    if ((c++ % 25) == 0)
        ESP_LOGI(TAG, "VESC %.1f V in %.1f A mot %.1f A duty %.2f rpm %ld %.1f mph batt %.0f%% fet %.1f mot %.1f fault %u",
                 volts, iin, imot, duty, (long)rpm, isnan(mps) ? -1.0f : fabsf(mps) * 2.23694f, isnan(lvl) ? -1.0f : lvl * 100, fet, mot, fault);
    if (other_source_live()) return;
    telemetry_t t;
    telemetry_blank(&t, "VESC");
    t.link = LINK_UP;
    t.pack_volts = volts;
    t.battery_amps = iin;
    t.watts = volts * iin;
    t.phase_amps = fabsf(imot);
    if (!isnan(fet)) t.ctrl_temp_c = fet;
    /* exactly 0.0 = no motor sensor wired (3Shul fw 7.00 sends 0.0 on every packet): show -- */
    if (!isnan(mot) && mot > -100 && mot != 0.0f) t.motor_temp_c = mot;
    /* Kconfig per-bike values win when set; otherwise trust the controller's own setup */
    float span = CONFIG_HUD_VESC_FULL_DECIV - CONFIG_HUD_VESC_EMPTY_DECIV;
    if (span > 0) {
        float pct = (volts * 10.0f - CONFIG_HUD_VESC_EMPTY_DECIV) / span * 100.0f;
        t.battery_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    } else if (!isnan(lvl) && lvl >= -0.02f && lvl <= 1.02f) {
        /* the controller's own battery setup; a value outside 0..1 means its cell count / battery
         * type is set wrong (a 3Shul fw 7.00 sent 3.51), so show -- rather than a false 100 % */
        t.battery_pct = lvl < 0 ? 0 : lvl > 1 ? 100 : lvl * 100.0f;
    }
    if (CONFIG_HUD_VESC_POLE_PAIRS > 0 && CONFIG_HUD_VESC_WHEEL_MM > 0) {
        float r = fabsf((float)rpm) / CONFIG_HUD_VESC_POLE_PAIRS;
        t.speed_mph = r * (float)M_PI * (CONFIG_HUD_VESC_WHEEL_MM / 1000.0f) * 60.0f / 1000.0f * 0.621371f;
    } else if (!isnan(mps)) {
        t.speed_mph = fabsf(mps) * 2.23694f;
    }
    t.reverse = rpm < 0 && t.speed_mph > 2.0f;
    telemetry_publish(&t);
}

static void on_fw(const uint8_t *p, int len)
{
    if (len < 3) return;
    int n = 0;
    while (3 + n < len && p[3 + n] && n < 24) n++;   /* hardware name is a C string after major/minor */
    snprintf(s_fw, sizeof s_fw, "fw %u.%02u %.*s", p[1], p[2], n, (const char *)p + 3);
    ESP_LOGI(TAG, "VESC %s", s_fw);
}

static void on_ping(const uint8_t *p, int len)
{
    if (s_pending != -2) return;
    s_pending = -9;
    int n = len - 1;
    if (n > MAX_NODES - 1) n = MAX_NODES - 1;
    if (n < 0) n = 0;
    if (n != s_n_ids || memcmp(s_ids, p + 1, n)) {
        memcpy(s_ids, p + 1, n);
        s_n_ids = n;
        memset(&s_node[1], 0, sizeof s_node - sizeof s_node[0]);
        ESP_LOGI(TAG, "CAN bus: %d extra controller(s) -> %d motor(s)", n, n + 1);
    }
}

/* ---------------------------------------------------------------- TORP */
static void torp_cfg_rx(const uint8_t *pl, int plen);
typedef struct {
    bool ok; int64_t us;
    float fet, mot, i_in, iq, duty, volts, throttle; int32_t erpm; int fault, mode; bool have_warn; uint64_t warn;
} torp_v_t;
typedef struct {
    bool ok; int64_t us;
    float volts, soc; int n_cells; uint16_t mv[TELEM_MAX_CELLS]; int n_temps; float temps[TELEM_MAX_TEMPS]; float tmax;
} torp_b_t;
static torp_v_t s_tv;
static torp_b_t s_tb;

/* bytes per selective-values field (bit 0..31); 0 = unknown size, stop parsing */
static const uint8_t SEL_SZ[32] = { 2,2,4,4,4,4,2,4, 2,4,4,4,4,4,4,1, 4,1,6,4,4,0,0,2, 1,2,2,4,1,8,2,1 };

static void torp_publish(void);

static void torp_values(const uint8_t *b, int len, uint32_t mask)
{
    torp_v_t v = s_tv;
    int i = 0;
    for (int bit = 0; bit < 32; bit++) {
        if (!((mask >> bit) & 1)) continue;
        int sz = SEL_SZ[bit];
        if (!sz || i + sz > len) break;
        int k = i;
        switch (bit) {
        case 0: v.fet = i16(b, &k) / 10.0f; break;
        case 1: v.mot = i16(b, &k) / 10.0f; break;
        case 3: v.i_in = i32(b, &k) / 100.0f; break;
        case 5: v.iq = i32(b, &k) / 100.0f; break;
        case 6: v.duty = i16(b, &k) / 1000.0f; break;
        case 7: v.erpm = i32(b, &k); break;
        case 8: v.volts = i16(b, &k) / 10.0f; break;
        case 15: v.fault = (int8_t)b[k]; break;
        case 26: v.throttle = i16(b, &k) / 10.0f; break;
        case 28: v.mode = b[k] + 1; break;   /* +1 so 0 = not received */
        case 29: { uint64_t hi = (uint32_t)i32(b, &k); v.warn = (hi << 32) | (uint32_t)i32(b, &k); v.have_warn = true; break; }
        default: break;
        }
        i += sz;
    }
    if (!((mask >> 8) & 1) || i == 0) return;
    v.ok = true;
    v.us = esp_timer_get_time();
    s_tv = v;
    s_tvals++;
    s_last_data_us = v.us;
    torp_publish();
}

static void torp_bms(const uint8_t *b, int len)
{
    int i = 0;
    if (len < 25) return;
    torp_b_t o = { 0 };
    o.tmax = NAN;
    o.volts = i32(b, &i) / 1e6f;
    i += 4 * 5;                          /* v_charge, i_in, i_in_ic, ah, wh */
    int n = b[i++];
    if (i + n * 3 + 1 > len) return;
    for (int c = 0; c < n; c++) { int16_t mv = i16(b, &i); if (c < TELEM_MAX_CELLS) o.mv[c] = mv > 0 ? mv : 0; }
    o.n_cells = n < TELEM_MAX_CELLS ? n : TELEM_MAX_CELLS;
    i += n;                              /* balancing flags */
    int t = b[i++];
    if (i + t * 2 + 10 > len) return;
    for (int c = 0; c < t; c++) {
        float v = i16(b, &i) / 100.0f;
        if (v > 127) v -= 256;           /* as the TORP app decodes it */
        if (c < TELEM_MAX_TEMPS) o.temps[c] = v;
        if (isnan(o.tmax) || v > o.tmax) o.tmax = v;   /* hottest of ALL channels (TORP gives 9) */
    }
    o.n_temps = t < TELEM_MAX_TEMPS ? t : TELEM_MAX_TEMPS;
    i += 2 * 4;                          /* temp_ic, temp_hum, humidity, temp_cell_max */
    o.soc = i16(b, &i) / 10.0f;          /* 0..1000 -> % */
    o.ok = true;
    o.us = esp_timer_get_time();
    s_tb = o;
}

static void torp_publish(void)
{
    int64_t now = esp_timer_get_time();
    const torp_v_t *v = &s_tv;
    float aerpm = fabsf((float)v->erpm);
    telemetry_t o;
    if (other_source_live_d(&o)) {
        /* bike's own speed is live: learn eRPM per mph from it (steady riding only) */
        if (!isnan(o.speed_mph) && o.speed_mph > 8.0f && aerpm > 1000.0f) {
            float r = aerpm / o.speed_mph;
            if (r > 100.0f && r < 3000.0f) {
                s_epm += (r - s_epm) * 0.02f;
                s_epm_cal = true;
                static int64_t last_save;
                if (now - last_save > 60000000) { last_save = now; save(); ESP_LOGI(TAG, "TORP speed cal: %.0f eRPM/mph", s_epm); }
            }
        }
        return;
    }
    telemetry_t t;
    telemetry_blank(&t, "TORP");
    t.link = LINK_UP;
    t.pack_volts = v->volts;
    t.battery_amps = v->i_in;
    t.watts = v->volts * v->i_in;
    t.ctrl_temp_c = v->fet;
    if (v->mot > -100) t.motor_temp_c = v->mot;
    t.phase_amps = fabsf(v->iq);       /* VESC signs total current by duty direction; iq is cleaner */
    t.speed_mph = aerpm / s_epm;
    t.reverse = v->erpm < 0 && t.speed_mph > 2.0f;
    /* TORP mode_button_state: 0 Sport, 1 Eco, 3 Daily (2 = Stock, no HUD gear for it) */
    /* TORP warnings (verified 2026-11-16): bit0 kickstand down, bit37 not READY */
    if (v->have_warn) { t.kickstand_down = (v->warn & 1) ? 1 : 0; t.ready = (v->warn >> 37) & 1 ? 0 : 1; }
    t.gear = v->mode == 1 ? GEAR_SPORT : v->mode == 2 ? GEAR_ECO : v->mode == 4 ? GEAR_DAILY : GEAR_UNKNOWN;
    const torp_b_t *b = &s_tb;
    if (b->ok && now - b->us < 5000000) {
        t.battery_pct = b->soc < 0 ? 0 : b->soc > 100 ? 100 : b->soc;
        t.n_cells = b->n_cells;
        int hi = 0, lo = 0;
        for (int c = 0; c < b->n_cells; c++) {
            t.cell_mv[c] = b->mv[c];
            if (!b->mv[c]) continue;
            if (b->mv[c] > hi) hi = b->mv[c];
            if (!lo || b->mv[c] < lo) lo = b->mv[c];
        }
        t.cell_high_mv = hi; t.cell_low_mv = lo;
        t.n_temps = b->n_temps;
        for (int c = 0; c < b->n_temps; c++) t.temps_c[c] = b->temps[c];
        t.pack_temp_c = b->tmax;
    } else {
        float span = CONFIG_HUD_VESC_FULL_DECIV - CONFIG_HUD_VESC_EMPTY_DECIV;
        if (span > 0) {
            float pct = (v->volts * 10.0f - CONFIG_HUD_VESC_EMPTY_DECIV) / span * 100.0f;
            t.battery_pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
        }
    }
    static int c;
    if ((c++ % 25) == 0)
        ESP_LOGI(TAG, "TORP %.1f V %.1f A iq %.1f erpm %ld (%.1f mph) fet %.1f mot %.1f soc %.1f", v->volts, v->i_in, v->iq,
                 (long)v->erpm, t.speed_mph, v->fet, v->mot, b->ok ? b->soc : -1.0f);
    telemetry_publish(&t);
}

static void feed(const uint8_t *b, int n)
{
    if (n > (int)sizeof s_ring) return;
    if (s_ring_len + n > (int)sizeof s_ring) s_ring_len = 0;
    memcpy(s_ring + s_ring_len, b, n);
    s_ring_len += n;
    for (;;) {
        while (s_ring_len && s_ring[0] != 2 && s_ring[0] != 3) { memmove(s_ring, s_ring + 1, --s_ring_len); }
        if (s_ring_len < 3) return;
        int hdr, plen;
        if (s_ring[0] == 2) { hdr = 2; plen = s_ring[1]; } else { hdr = 3; plen = (s_ring[1] << 8) | s_ring[2]; }
        int total = hdr + plen + 3;
        if (total > (int)sizeof s_ring) { memmove(s_ring, s_ring + 1, --s_ring_len); continue; }
        if (s_ring_len < total) return;
        const uint8_t *pl = s_ring + hdr;
        uint16_t rc = (uint16_t)((pl[plen] << 8) | pl[plen + 1]);
        if (pl[plen + 2] == 0x03 && (rc == crc16(pl, plen) || (s_torp && rc == crc_torp(pl, plen)))) {
            if (s_torp) {
                if (plen >= 5 && pl[0] == COMM_GET_VALUES_SELECTIVE)
                    torp_values(pl + 5, plen - 5, ((uint32_t)pl[1] << 24) | ((uint32_t)pl[2] << 16) | ((uint32_t)pl[3] << 8) | pl[4]);
                else if (plen >= 2 && pl[0] == COMM_GET_VALUES) torp_values(pl + 1, plen - 1, TORP_MASK_STD);
                else if (plen >= 2 && pl[0] == COMM_BMS_GET_VALUES) torp_bms(pl + 1, plen - 1);
                else if (plen >= 3 && pl[0] == COMM_FW_VERSION) ESP_LOGI(TAG, "TORP fw %u.%u %.*s", pl[1], pl[2], plen - 3, (const char *)pl + 3);
                else if (plen >= 2 && pl[0] == COMM_TORP_PASS) ESP_LOGI(TAG, "TORP password reply %u %u", pl[1], plen > 2 ? pl[2] : 0);
                else if (plen >= 1) torp_cfg_rx(pl, plen);
            } else if (plen >= 1 && pl[0] == COMM_GET_VALUES) on_values(pl, plen);
            else if (plen >= 5 && pl[0] == COMM_GET_VALUES_SETUP_SEL) on_setup(pl, plen);
            else if (plen >= 3 && pl[0] == COMM_FW_VERSION) on_fw(pl, plen);
            else if (plen >= 1 && pl[0] == COMM_PING_CAN) on_ping(pl, plen);
            memmove(s_ring, s_ring + total, s_ring_len - total);
            s_ring_len -= total;
        } else {
            memmove(s_ring, s_ring + 1, --s_ring_len);   /* bad frame: resync */
        }
    }
}

/* ---- TORP config (ride-mode tuning). Command numbers from the TORP app, all
 * verified on Kevin's TC1000 2026-11-16 except where noted. */
#define TCMD_GET_MC 14
#define TCMD_GET_APP 17
#define TCMD_SET_MC 13        /* saved */
#define TCMD_SET_APP 16       /* saved */
#define TCMD_SET_APP_RAM 151  /* RAM only, gone at key-off */
#define TCMD_SET_MC_RAM 164   /* RAM only; NOT visible in a 14 read-back */
#define TCMD_SET_MODE 170     /* AA <mode>: 0 Sport, 1 Eco, 3 Daily; needs mod_button = 2 */
static SemaphoreHandle_t s_tx_mtx;
static int64_t s_conn_us;

/* Read-only allowlists. Anything else is refused here, whatever the caller asks. */
static bool allowed(const uint8_t *pl, int len)
{
    if (len < 1) return false;
    if (s_torp) {
        switch (pl[0]) {
        case COMM_FW_VERSION: case COMM_GET_VALUES: case COMM_GET_VALUES_SELECTIVE: case COMM_BMS_GET_VALUES: return true;
        case TCMD_GET_MC: case TCMD_GET_APP: return len == 1;   /* config READS; writes only go through torp_send_cfg() */
        case COMM_TORP_PASS: return len >= 2 && pl[1] == 0;   /* sub 0 = enter password, nothing else */
        default: return false;
        }
    }
    if (pl[0] == COMM_GET_VALUES || pl[0] == COMM_PING_CAN) return true;
    if (pl[0] == COMM_FW_VERSION) return len == 1;
    if (pl[0] == COMM_GET_VALUES_SETUP_SEL) return len == 5;
    return pl[0] == COMM_FORWARD_CAN && len == 3 && pl[2] == COMM_GET_VALUES;
}

static void send_pkt(const uint8_t *pl, int len)
{
    if (s_state != VESC_CONNECTED || !s_rx || len > 16) return;
    if (!allowed(pl, len)) { ESP_LOGE(TAG, "refused non-read command 0x%02x", pl[0]); return; }
    uint16_t c = s_torp ? crc_torp(pl, len) : crc16(pl, len);
    uint8_t out[24];
    out[0] = 2; out[1] = (uint8_t)len;
    memcpy(out + 2, pl, len);
    out[2 + len] = (uint8_t)(c >> 8); out[3 + len] = (uint8_t)c; out[4 + len] = 0x03;
    int n = 5 + len;
    if (s_tx_mtx && xSemaphoreTake(s_tx_mtx, pdMS_TO_TICKS(20)) != pdTRUE) return;   /* a config write is going out */
    for (int o = 0; o < n; o += 20)   /* TORP wants 20-byte chunks */
        esp_ble_gattc_write_char(s_if, s_conn, s_rx, n - o > 20 ? 20 : n - o, out + o, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
    if (s_tx_mtx) xSemaphoreGive(s_tx_mtx);
}

/* TORP: selective values every 200 ms, BMS block every ~1 s; fall back to the
 * standard mask, then plain GET_VALUES, if the full mask never gets an answer. */
static void torp_poll(void)
{
    static int64_t last;
    int64_t now = esp_timer_get_time();
    if (now - last < 200000) return;
    last = now;
    s_tpoll++;
    if (s_tpoll == 15 && !s_tvals && s_mask == TORP_MASK_FULL) { s_mask = TORP_MASK_STD; ESP_LOGW(TAG, "TORP: no reply to full mask, trying standard"); }
    if (s_tpoll >= 30 && !s_tvals && (s_tpoll % 2) == 0) { uint8_t pl[1] = { COMM_GET_VALUES }; send_pkt(pl, 1); }
    else {
        uint8_t pl[5] = { COMM_GET_VALUES_SELECTIVE, (uint8_t)(s_mask >> 24), (uint8_t)(s_mask >> 16), (uint8_t)(s_mask >> 8), (uint8_t)s_mask };
        send_pkt(pl, 5);
    }
    if ((s_tpoll % 5) == 0) { uint8_t pl[1] = { COMM_BMS_GET_VALUES }; send_pkt(pl, 1); }
}

/* One request at a time: local values, then each CAN node, with a ping now and then. */
static void poll_next(void)
{
    if (s_torp) { torp_poll(); return; }
    int64_t now = esp_timer_get_time();
    if (s_setup >= 0) {   /* stock VESC: setup values every 200 ms; give up after 15 unanswered (old firmware) */
        if (now - s_req_us < 200000) return;
        s_req_us = now;
        if (s_setup == 0 && ++s_setup_tries > 15) { s_setup = -1; ESP_LOGW(TAG, "no setup-values reply: using GET_VALUES"); return; }
        uint8_t pl[5] = { COMM_GET_VALUES_SETUP_SEL, (uint8_t)(SETUP_MASK >> 24), (uint8_t)(SETUP_MASK >> 16), (uint8_t)(SETUP_MASK >> 8), (uint8_t)SETUP_MASK };
        send_pkt(pl, 5);
        return;
    }
    if (s_pending != -9 && now - s_req_us < 300000) return;   /* still waiting for the reply */
    s_req_us = now;
    if (s_since_ping >= 40 || (s_since_ping == 0 && s_rr == 0 && !s_node[0].ok)) {
        s_since_ping = 0;
        s_pending = -2;
        uint8_t pl[1] = { COMM_PING_CAN };
        send_pkt(pl, 1);
        s_since_ping = 1;
        return;
    }
    s_since_ping++;
    int target = s_rr - 1;                   /* -1 local, 0.. CAN node */
    s_rr = (s_rr + 1) % (s_n_ids + 1);
    s_pending = target;
    if (target < 0) { uint8_t pl[1] = { COMM_GET_VALUES }; send_pkt(pl, 1); }
    else { uint8_t pl[3] = { COMM_FORWARD_CAN, s_ids[target], COMM_GET_VALUES }; send_pkt(pl, 3); }
}

/* ---------------------------------------------------------------- TORP ride-mode tuning
 * Method (same as the bench dash, torp-ble-dash/server.py): bike stopped, link up
 * 8 s with fresh data, FRESH config read, check signature + length, patch ONLY the
 * chosen fields' bytes, write, wait for the ack, read back. Only these two layouts
 * (TC1000 fw 1.17) are known; any other signature is refused.
 * Limits: nothing can go above the Sport values the TORP had the first time this
 * HUD read it (kept in NVS as the factory backup, also used by RESTORE). */
#define SIG_APP 3463612455u
#define SIG_MC  3177648543u
#define LEN_APP 415           /* reply incl. command byte */
#define LEN_MC  501
#define OFF_MOD_BUTTON 244    /* app_suron_conf.mod_button: 1 handlebar button, 2 External App */
#define OFF_MC_DUTY 104       /* l_max_duty; the TORP app clamps it to <= 0.98 before motor writes */
/* [mode][field]: field 0 max eRPM, 1 motor A, 2 battery A, 3 throttle ramp s; mode 0 Eco, 1 Daily (app), 2 Sport (mc) */
static const int16_t OFFS[3][4] = { { 261, 249, 253, 290 }, { 308, 296, 300, 333 }, { 39, 9, 17, -1 } };

static uint8_t s_app[LEN_APP], s_mc[LEN_MC], s_fapp[LEN_APP], s_fmc[LEN_MC];
static bool s_have_app, s_have_mc, s_have_fac;
static volatile int s_rx_app, s_rx_mc, s_ack;   /* bumped on each reply */
static volatile bool s_busy;
static char s_msg[96];
static bool s_hud_mode;        /* rider wants the HUD to pick the ride mode */
static int s_want_mode = -1;   /* last mode the rider tapped: 0 Eco 1 Daily 2 Sport */

/* VESC float32_auto (buffer_append_float32_auto) */
static float f32a_dec(const uint8_t *b)
{
    uint32_t u = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
    int e = (u >> 23) & 0xFF;
    uint32_t si = u & 0x7FFFFF;
    float sig = 0;
    if (e || si) { sig = (float)si / (8388608.0f * 2.0f) + 0.5f; e -= 126; }
    if (u & 0x80000000u) sig = -sig;
    return ldexpf(sig, e);
}
static void f32a_enc(uint8_t *b, float x)
{
    if (fabsf(x) < 1.5e-38f) x = 0;
    int e;
    float sig = frexpf(x, &e), sa = fabsf(sig);
    uint32_t si = 0;
    if (sa >= 0.5f) { si = (uint32_t)((sa - 0.5f) * 2.0f * 8388608.0f); e += 126; }
    uint32_t r = ((uint32_t)(e & 0xFF) << 23) | (si & 0x7FFFFF);
    if (sig < 0) r |= 1u << 31;
    b[0] = r >> 24; b[1] = r >> 16; b[2] = r >> 8; b[3] = r;
}
static uint32_t be32(const uint8_t *b) { return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3]; }

static void fac_save(void)
{
    nvs_handle_t h;
    if (nvs_open("torpfac", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "app", s_fapp, LEN_APP);
    nvs_set_blob(h, "mc", s_fmc, LEN_MC);
    nvs_commit(h);
    nvs_close(h);
}
static void fac_load(void)
{
    nvs_handle_t h;
    if (nvs_open("torpfac", NVS_READONLY, &h) != ESP_OK) return;
    size_t a = LEN_APP, m = LEN_MC;
    s_have_fac = nvs_get_blob(h, "app", s_fapp, &a) == ESP_OK && a == LEN_APP &&
                 nvs_get_blob(h, "mc", s_fmc, &m) == ESP_OK && m == LEN_MC &&
                 be32(s_fapp + 1) == SIG_APP && be32(s_fmc + 1) == SIG_MC;
    nvs_close(h);
}
static void prefs_save(void)
{
    nvs_handle_t h;
    if (nvs_open("vesc", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "hudmode", s_hud_mode);
    nvs_set_i8(h, "wmode", (int8_t)s_want_mode);
    nvs_commit(h);
    nvs_close(h);
}

static void torp_cfg_rx(const uint8_t *pl, int plen)
{
    switch (pl[0]) {
    case TCMD_GET_APP:
        if (plen == LEN_APP && be32(pl + 1) == SIG_APP) { memcpy(s_app, pl, LEN_APP); s_have_app = true; }
        else ESP_LOGW(TAG, "TORP app config: unknown layout (len %d sig %lu), tuning disabled", plen, plen >= 5 ? (unsigned long)be32(pl + 1) : 0);
        s_rx_app++;
        break;
    case TCMD_GET_MC:
        if (plen == LEN_MC && be32(pl + 1) == SIG_MC) { memcpy(s_mc, pl, LEN_MC); s_have_mc = true; }
        else ESP_LOGW(TAG, "TORP motor config: unknown layout (len %d), tuning disabled", plen);
        s_rx_mc++;
        break;
    case TCMD_SET_APP: case TCMD_SET_APP_RAM: case TCMD_SET_MC: case TCMD_SET_MC_RAM: case TCMD_SET_MODE:
        s_ack = pl[0];
        break;
    default:
        break;
    }
}

/* Send one whole config frame (or the mode command). Only these commands, only
 * with a known signature and length; polling is held off while the chunks go out. */
static bool torp_send_cfg(const uint8_t *pl, int len)
{
    bool ok = false;
    if (pl[0] == TCMD_SET_MODE) ok = len == 3 && pl[1] == 0xAA && (pl[2] == 0 || pl[2] == 1 || pl[2] == 3);
    else if (pl[0] == TCMD_SET_APP || pl[0] == TCMD_SET_APP_RAM) ok = len == LEN_APP && be32(pl + 1) == SIG_APP;
    else if (pl[0] == TCMD_SET_MC || pl[0] == TCMD_SET_MC_RAM) ok = len == LEN_MC && be32(pl + 1) == SIG_MC && f32a_dec(pl + OFF_MC_DUTY) <= 0.98f;
    if (!ok || !s_torp || s_state != VESC_CONNECTED) { ESP_LOGE(TAG, "TORP write refused (cmd %u len %d)", pl[0], len); return false; }
    static uint8_t out[LEN_MC + 8];
    uint16_t c = crc_torp(pl, len);
    int n;
    if (len <= 255) { out[0] = 2; out[1] = len; memcpy(out + 2, pl, len); n = 2 + len; }
    else { out[0] = 3; out[1] = len >> 8; out[2] = len; memcpy(out + 3, pl, len); n = 3 + len; }
    out[n++] = c >> 8; out[n++] = c; out[n++] = 0x03;
    if (xSemaphoreTake(s_tx_mtx, pdMS_TO_TICKS(500)) != pdTRUE) return false;
    for (int o = 0; o < n && s_state == VESC_CONNECTED; o += 20) {
        int k = n - o > 20 ? 20 : n - o;
        if (esp_ble_gattc_write_char(s_if, s_conn, s_rx, k, out + o, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(30));
            esp_ble_gattc_write_char(s_if, s_conn, s_rx, k, out + o, ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
        }
        vTaskDelay(pdMS_TO_TICKS(12));
    }
    xSemaphoreGive(s_tx_mtx);
    return true;
}

static bool wait_flag(volatile int *f, int was, int ms)
{
    for (int t = 0; t < ms; t += 20) { if (*f != was) return true; if (s_state != VESC_CONNECTED) return false; vTaskDelay(pdMS_TO_TICKS(20)); }
    return false;
}
static bool read_cfg(bool app)
{
    volatile int *f = app ? &s_rx_app : &s_rx_mc;
    int was = *f;
    bool *have = app ? &s_have_app : &s_have_mc;
    *have = false;
    uint8_t c[1] = { app ? TCMD_GET_APP : TCMD_GET_MC };
    for (int tries = 0; tries < 3 && !*have; tries++) {
        send_pkt(c, 1);
        if (wait_flag(f, was, 2500)) was = *f;
    }
    return *have;
}
static bool write_wait(const uint8_t *pl, int len)
{
    s_ack = 0;
    if (!torp_send_cfg(pl, len)) return false;
    for (int t = 0; t < 2500; t += 20) { if (s_ack == pl[0]) return true; if (s_state != VESC_CONNECTED) return false; vTaskDelay(pdMS_TO_TICKS(20)); }
    return false;
}

static const char *safe_to_write(void)
{
    int64_t now = esp_timer_get_time();
    if (!s_torp || s_state != VESC_CONNECTED) return "TORP not connected";
    if (now - s_conn_us < 8000000) return "link just came up: wait a few seconds";
    if (!s_tv.ok || now - s_tv.us > 2000000) return "no fresh data from the TORP";
    if (abs(s_tv.erpm) > 100 || fabsf(s_tv.iq) > 5) return "stop the bike first (wheel turning)";
    return NULL;
}

void torp_mode_get(int mode, const uint8_t *app, const uint8_t *mc, torp_tune_t *o)
{
    const uint8_t *b = mode < 2 ? app : mc;
    o->erpm = f32a_dec(b + OFFS[mode][0]);
    o->motor_a = f32a_dec(b + OFFS[mode][1]);
    o->batt_a = f32a_dec(b + OFFS[mode][2]);
    o->ramp_s = OFFS[mode][3] >= 0 ? f32a_dec(b + OFFS[mode][3]) : NAN;
}

/* Upper limits: the factory Sport values (never above what the TORP shipped with). */
static void limits(torp_tune_t *mx)
{
    torp_mode_get(2, s_fapp, s_fmc, mx);
    mx->ramp_s = 3.0f;
}
static const char *check(const torp_tune_t *t)
{
    torp_tune_t mx;
    limits(&mx);
    if (!(t->erpm >= 5 * s_epm && t->erpm <= mx.erpm + 1)) return "top speed out of range";
    if (!(t->motor_a >= 20 && t->motor_a <= mx.motor_a + 0.01f)) return "motor amps out of range";
    if (!(t->batt_a >= 10 && t->batt_a <= mx.batt_a + 0.01f)) return "battery amps out of range";
    if (!isnan(t->ramp_s) && !(t->ramp_s >= 0.05f && t->ramp_s <= 3.0f)) return "throttle ramp out of range";
    return NULL;
}

typedef enum { JOB_TUNE, JOB_RESTORE, JOB_MODBTN, JOB_MODE, JOB_READ, JOB_AUTO } job_kind_t;
static job_kind_t s_job;
static torp_tune_t s_job_t[3];
static bool s_job_save;
static int s_job_arg;

#define MSG(...) snprintf(s_msg, sizeof s_msg, __VA_ARGS__)

static bool ensure_cfg(void)
{
    if (!read_cfg(true) || !read_cfg(false)) { MSG("could not read the TORP settings"); return false; }
    if (!s_have_fac) {   /* first read ever: this is the factory backup */
        memcpy(s_fapp, s_app, LEN_APP); memcpy(s_fmc, s_mc, LEN_MC);
        s_have_fac = true;
        fac_save();
        ESP_LOGI(TAG, "TORP factory settings backed up to NVS");
    }
    return true;
}

static bool set_modbtn(int v, bool save)
{
    if (s_app[OFF_MOD_BUTTON] == v) return true;
    static uint8_t buf[LEN_APP];
    memcpy(buf, s_app, LEN_APP);
    buf[OFF_MOD_BUTTON] = (uint8_t)v;
    buf[0] = save ? TCMD_SET_APP : TCMD_SET_APP_RAM;
    if (!write_wait(buf, LEN_APP) || !read_cfg(true) || s_app[OFF_MOD_BUTTON] != v) return false;
    return true;
}

static void job_task(void *arg)
{
    const char *why = NULL;
    static uint8_t buf[LEN_MC];
    switch (s_job) {
    case JOB_READ:
        MSG("reading TORP settings...");
        if (ensure_cfg()) MSG("TORP settings read");
        break;
    case JOB_AUTO:   /* once per connect: read settings; re-take mode control if the rider wants it */
        if (!ensure_cfg()) break;
        MSG("TORP settings read");
        if (s_hud_mode && s_app[OFF_MOD_BUTTON] != 2) {
            if ((why = safe_to_write())) { MSG("HUD PICKS MODE: %s", why); break; }
            if (!set_modbtn(2, false)) { MSG("could not take mode control"); break; }
        }
        if (s_hud_mode && s_want_mode >= 0) {
            static const uint8_t code[3] = { 1, 3, 0 };
            uint8_t pl[3] = { TCMD_SET_MODE, 0xAA, code[s_want_mode] };
            MSG(write_wait(pl, 3) ? "HUD picks the mode" : "mode: no answer from the TORP");
        }
        break;
    case JOB_MODE: {
        static const uint8_t code[3] = { 1, 3, 0 };   /* Eco, Daily, Sport */
        if (s_app[OFF_MOD_BUTTON] != 2) { MSG("turn on HUD PICKS MODE first"); break; }
        uint8_t pl[3] = { TCMD_SET_MODE, 0xAA, code[s_job_arg] };
        MSG(write_wait(pl, 3) ? "mode sent" : "mode: no answer from the TORP");
        break;
    }
    case JOB_MODBTN:
    case JOB_TUNE:
    case JOB_RESTORE:
        if ((why = safe_to_write())) { MSG("%s", why); break; }
        MSG("reading TORP settings...");
        if (!ensure_cfg()) break;
        if (s_job == JOB_MODBTN) {
            /* RAM only: a key-off always gives the handlebar switch back. The HUD
             * re-applies it at each connect while HUD PICKS MODE is on. */
            if (set_modbtn(s_job_arg ? 2 : 1, false)) MSG(s_job_arg ? "HUD picks the mode (handlebar switch ignored until key-off)" : "handlebar switch picks the mode again");
            else MSG("could not change the mode control");
            break;
        }
        if (s_job == JOB_RESTORE) {
            if (!s_have_fac) { MSG("no factory backup"); break; }
            memcpy(buf, s_fapp, LEN_APP); buf[0] = TCMD_SET_APP;
            bool a = write_wait(buf, LEN_APP);
            memcpy(buf, s_fmc, LEN_MC); buf[0] = TCMD_SET_MC;
            bool m = a && write_wait(buf, LEN_MC);
            bool vb = m && read_cfg(true) && read_cfg(false) && !memcmp(s_app + 5, s_fapp + 5, LEN_APP - 5) && !memcmp(s_mc + 5, s_fmc + 5, LEN_MC - 5);
            MSG(vb ? "factory settings restored and checked" : m ? "restored, but the read-back did not match" : "restore failed");
            break;
        }
        for (int i = 0; i < 3; i++) if ((why = check(&s_job_t[i]))) { MSG("%s %s", i == 0 ? "ECO" : i == 1 ? "DAILY" : "SPORT", why); break; }
        if (why) break;
        /* app config: Eco + Daily */
        memcpy(buf, s_app, LEN_APP);
        for (int i = 0; i < 2; i++) {
            f32a_enc(buf + OFFS[i][0], s_job_t[i].erpm);
            f32a_enc(buf + OFFS[i][1], s_job_t[i].motor_a);
            f32a_enc(buf + OFFS[i][2], s_job_t[i].batt_a);
            f32a_enc(buf + OFFS[i][3], s_job_t[i].ramp_s);
        }
        bool app_ok = true, mc_ok = true, mc_chk = false;
        if (memcmp(buf + 5, s_app + 5, LEN_APP - 5)) {
            static uint8_t want[LEN_APP];
            memcpy(want, buf, LEN_APP);
            buf[0] = s_job_save ? TCMD_SET_APP : TCMD_SET_APP_RAM;
            app_ok = write_wait(buf, LEN_APP) && read_cfg(true) && !memcmp(s_app + 5, want + 5, LEN_APP - 5);
        }
        /* motor config: Sport */
        memcpy(buf, s_mc, LEN_MC);
        f32a_enc(buf + OFFS[2][0], s_job_t[2].erpm);
        f32a_enc(buf + OFFS[2][1], s_job_t[2].motor_a);
        f32a_enc(buf + OFFS[2][2], s_job_t[2].batt_a);
        if (f32a_dec(buf + OFF_MC_DUTY) > 0.98f) f32a_enc(buf + OFF_MC_DUTY, 0.98f);
        if (app_ok && memcmp(buf + 5, s_mc + 5, LEN_MC - 5)) {
            static uint8_t want[LEN_MC];
            memcpy(want, buf, LEN_MC);
            buf[0] = s_job_save ? TCMD_SET_MC : TCMD_SET_MC_RAM;
            mc_ok = write_wait(buf, LEN_MC);
            if (mc_ok && s_job_save) { mc_chk = true; mc_ok = read_cfg(false) && !memcmp(s_mc + 5, want + 5, LEN_MC - 5); }
            else if (mc_ok) memcpy(s_mc, want, LEN_MC);   /* RAM motor writes don't show in a read-back */
        }
        if (!app_ok) MSG("Eco/Daily write failed, nothing else changed");
        else if (!mc_ok) MSG("Eco/Daily done, Sport write failed");
        else MSG("%s", s_job_save ? "SAVED to the TORP and checked" : "TRYING until key-off (Sport can't be read back)");
        (void)mc_chk;
        break;
    }
    ESP_LOGI(TAG, "TORP job: %s", s_msg);
    s_busy = false;
    vTaskDelete(NULL);
}

static bool start_job(job_kind_t k)
{
    if (s_busy || !s_torp || s_state != VESC_CONNECTED) return false;
    s_busy = true;
    s_job = k;
    MSG("working...");
    if (xTaskCreate(job_task, "torpjob", 6144, NULL, 4, NULL) != pdPASS) { s_busy = false; return false; }
    return true;
}

bool torp_tune_apply(const torp_tune_t t[3], bool save) { memcpy(s_job_t, t, sizeof s_job_t); s_job_save = save; return start_job(JOB_TUNE); }
bool torp_restore_factory(void) { return start_job(JOB_RESTORE); }
bool torp_set_hud_mode(bool on) { s_hud_mode = on; prefs_save(); s_job_arg = on; return start_job(JOB_MODBTN); }
bool torp_select_mode(int m)
{
    if (m < 0 || m > 2) return false;
    s_want_mode = m; prefs_save();
    s_job_arg = m;
    return start_job(JOB_MODE);
}
bool torp_refresh(void) { return start_job(JOB_READ); }
static void torp_auto_tick(void)   /* mgr_task: once per connect, after the link has settled */
{
    static int64_t done_for;
    if (!s_torp || s_state != VESC_CONNECTED || done_for == s_conn_us || s_busy) return;
    if (esp_timer_get_time() - s_conn_us < 9000000) return;
    if (start_job(JOB_AUTO)) done_for = s_conn_us;
}

void torp_cfg_get(torp_cfg_t *o)
{
    memset(o, 0, sizeof *o);
    o->have = s_have_app && s_have_mc;
    if (o->have) for (int i = 0; i < 3; i++) torp_mode_get(i, s_app, s_mc, &o->m[i]);
    o->have_fac = s_have_fac;
    if (s_have_fac) limits(&o->max);
    o->hud_picks = s_have_app && s_app[OFF_MOD_BUTTON] == 2;
    o->hud_mode_wanted = s_hud_mode;
    o->want_mode = s_want_mode;
    int mm = s_tv.mode - 1;   /* mode_button_state: 0 Sport 1 Eco 3 Daily */
    o->cur_mode = mm == 1 ? 0 : mm == 3 ? 1 : mm == 0 ? 2 : -1;
    o->busy = s_busy;
    o->connected = s_torp && s_state == VESC_CONNECTED;
    o->epm = s_epm;
    snprintf(o->msg, sizeof o->msg, "%s", s_msg);
}

/* ---------------------------------------------------------------- GATT */
static bool uuid_is(const esp_bt_uuid_t *u, const uint8_t *le128) { return u->len == ESP_UUID_LEN_128 && !memcmp(u->uuid.uuid128, le128, 16); }

static void gattc_cb(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    switch (ev) {
    case ESP_GATTC_REG_EVT:
        s_if = gif;
        break;
    case ESP_GATTC_OPEN_EVT:
        if (p->open.status != ESP_GATT_OK) { ESP_LOGW(TAG, "connect failed (%d)", p->open.status); s_state = VESC_IDLE; break; }
        s_conn = p->open.conn_id;
        ESP_LOGI(TAG, "link open (conn %d, mtu %d), searching services", p->open.conn_id, p->open.mtu);
        s_svc_start = s_svc_end = s_tx = s_rx = 0;
        s_nus = false;
        s_torp = false;
        s_ring_len = 0;
        esp_ble_gattc_send_mtu_req(gif, s_conn);
        esp_ble_gattc_search_service(gif, s_conn, NULL);
        break;
    case ESP_GATTC_SEARCH_RES_EVT: {
        const esp_bt_uuid_t *u = &p->search_res.srvc_id.uuid;
        if (u->len == ESP_UUID_LEN_16) ESP_LOGI(TAG, "service 0x%04x", u->uuid.uuid16);
        else if (u->len == ESP_UUID_LEN_128) ESP_LOGI(TAG, "service 128-bit ..%02x%02x%02x%02x", u->uuid.uuid128[15], u->uuid.uuid128[14], u->uuid.uuid128[13], u->uuid.uuid128[12]);
        if (uuid_is(u, TORP_SVC)) { s_torp = true; s_nus = false; s_svc_start = p->search_res.start_handle; s_svc_end = p->search_res.end_handle; }
        else if (s_torp) { }
        else if (uuid_is(u, NUS_SVC)) { s_nus = true; s_svc_start = p->search_res.start_handle; s_svc_end = p->search_res.end_handle; }
        else if (!s_nus && u->len == ESP_UUID_LEN_16 && u->uuid.uuid16 == 0xFFE0) { s_svc_start = p->search_res.start_handle; s_svc_end = p->search_res.end_handle; }
        break;
    }
    case ESP_GATTC_SEARCH_CMPL_EVT: {
        ESP_LOGI(TAG, "service search done (status %d)", p->search_cmpl.status);
        if (!s_svc_start) { ESP_LOGW(TAG, "no UART service"); esp_ble_gattc_close(gif, s_conn); break; }
        esp_bt_uuid_t tx, rx;
        if (s_torp) {
            tx.len = rx.len = ESP_UUID_LEN_128;
            memcpy(tx.uuid.uuid128, TORP_SVC, 16); tx.uuid.uuid128[12] = 0x03;   /* notify */
            memcpy(rx.uuid.uuid128, TORP_SVC, 16); rx.uuid.uuid128[12] = 0x02;   /* write */
        } else if (s_nus) {
            tx.len = rx.len = ESP_UUID_LEN_128;
            memcpy(tx.uuid.uuid128, NUS_SVC, 16); tx.uuid.uuid128[12] = 0x03;
            memcpy(rx.uuid.uuid128, NUS_SVC, 16); rx.uuid.uuid128[12] = 0x02;
        } else {
            tx = (esp_bt_uuid_t){ .len = ESP_UUID_LEN_16, .uuid.uuid16 = 0xFFE1 };
            rx = (esp_bt_uuid_t){ .len = ESP_UUID_LEN_16, .uuid.uuid16 = 0xFFE2 };
        }
        esp_gattc_char_elem_t ch;
        uint16_t cnt = 1;
        if (esp_ble_gattc_get_char_by_uuid(gif, s_conn, s_svc_start, s_svc_end, tx, &ch, &cnt) != ESP_GATT_OK || !cnt) {
            ESP_LOGW(TAG, "no notify characteristic"); esp_ble_gattc_close(gif, s_conn); break;
        }
        s_tx = ch.char_handle;
        cnt = 1;
        if (esp_ble_gattc_get_char_by_uuid(gif, s_conn, s_svc_start, s_svc_end, rx, &ch, &cnt) == ESP_GATT_OK && cnt) s_rx = ch.char_handle;
        else s_rx = s_tx;   /* HM-10 with one characteristic */
        esp_ble_gattc_register_for_notify(gif, s_peer, s_tx);
        break;
    }
    case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
        esp_gattc_descr_elem_t de;
        uint16_t cnt = 1;
        esp_bt_uuid_t cccd = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG };
        if (esp_ble_gattc_get_descr_by_char_handle(gif, s_conn, s_tx, cccd, &de, &cnt) == ESP_GATT_OK && cnt) {
            uint8_t on[2] = { 1, 0 };
            esp_ble_gattc_write_char_descr(gif, s_conn, de.handle, 2, on, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
        }
        s_state = VESC_CONNECTED;
        s_last_data_us = esp_timer_get_time();
        s_conn_us = s_last_data_us;
        ESP_LOGI(TAG, "connected to %s (%s)", s_name, s_torp ? "TORP" : s_nus ? "NUS" : "HM-10");
        s_pending = -9; s_rr = 0; s_since_ping = 0; s_n_ids = 0;
        s_setup = 0; s_setup_tries = 0; s_fw[0] = 0;
        if (!s_torp) { uint8_t fw[1] = { COMM_FW_VERSION }; send_pkt(fw, 1); }
        memset(s_node, 0, sizeof s_node);
        if (s_torp) {
            s_tpoll = s_tvals = 0;
            s_mask = TORP_MASK_FULL;
            memset(&s_tv, 0, sizeof s_tv);
            memset(&s_tb, 0, sizeof s_tb);
            if (s_pass) {
                uint8_t pl[6] = { COMM_TORP_PASS, 0, (uint8_t)(s_pass >> 24), (uint8_t)(s_pass >> 16), (uint8_t)(s_pass >> 8), (uint8_t)s_pass };
                send_pkt(pl, 6);
            }
            uint8_t fw[1] = { COMM_FW_VERSION };
            send_pkt(fw, 1);
        }
        break;
    }
    case ESP_GATTC_CFG_MTU_EVT:
        ESP_LOGI(TAG, "MTU %d (status %d)", p->cfg_mtu.mtu, p->cfg_mtu.status);
        break;
    case ESP_GATTC_NOTIFY_EVT:
        feed(p->notify.value, p->notify.value_len);
        break;
    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGI(TAG, "disconnected (0x%x)", p->disconnect.reason);
        s_state = VESC_IDLE;
        break;
    default:
        break;
    }
}

static bool name_matches(const char *n)
{
    return n[0] && (strcasestr(n, "vesc") || strcasestr(n, "unity") || strcasestr(n, "focbox") || strcasestr(n, "flipsky") || strcasestr(n, "torp") ||
                    strcasestr(n, "tronic") || strcasestr(n, "3shul") || strcasestr(n, "spintend") || strcasestr(n, "makerbase"));
}

bool vesc_name_match(const char *n) { return name_matches(n); }

int vesc_motors(void)
{
    if (s_state != VESC_CONNECTED) return 0;
    int64_t now = esp_timer_get_time();
    if (s_torp) return s_tv.ok && now - s_tv.us < 3000000;
    int m = 0;
    for (int i = 0; i <= s_n_ids; i++) if (s_node[i].ok && now - s_node[i].us < 3000000) m++;
    return m;
}

static void mgr_task(void *arg)
{
    static ble_found_t found[BLE_SCAN_MAX_DEVICES];
    bool was_scanning = false;
    int tick = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(100));
        int64_t now = esp_timer_get_time();
        if (!net_up() && now < 25000000) { was_scanning = ble_scan_running(); continue; }
        if (s_state == VESC_CONNECTED) {
            poll_next();
            torp_auto_tick();
            if (now - s_last_data_us > 8000000) { ESP_LOGW(TAG, "no data, reconnecting"); esp_ble_gattc_close(s_if, s_conn); s_last_data_us = now; }
            continue;
        }
        if ((tick++ % 5) != 0) continue;   /* idle: act every 500 ms */
        if (!ble_ready() || s_state != VESC_IDLE || !s_auto) { was_scanning = ble_scan_running(); continue; }
        bool scanning = ble_scan_running();
        if (was_scanning && !scanning) {
            int n = ble_scan_results(found, BLE_SCAN_MAX_DEVICES);
            const ble_found_t *pick = NULL;
            /* A saved device from the other bike mode (a TORP saved, now in VESC mode, or the
             * reverse) is ignored, so switching SETTINGS > BIKE finds the new controller. */
            bool saved_torp = strcasestr(s_saved_name, "torp") != NULL;
            bool saved_ok = s_saved && !(s_vesc_only && saved_torp) && !(s_torp_only && !saved_torp);
            if (s_vesc_only) {   /* VESC mode: show what the scan saw, so a controller that isn't picked can be diagnosed */
                int shown = 0;
                for (int i = 0; i < n && shown < 12; i++) {
                    if (!found[i].nus && !found[i].name[0]) continue;
                    ESP_LOGI(TAG, "scan: %-20s %d dBm nus=%d emg=%d", found[i].name[0] ? found[i].name : "(no name)", found[i].rssi, found[i].nus, found[i].emg);
                    shown++;
                }
            }
            for (int i = 0; i < n && !pick; i++) {
                if (saved_ok) { if (!memcmp(found[i].addr, s_saved_addr, 6)) pick = &found[i]; }
                else if ((s_torp_only ? (found[i].torp || strcasestr(found[i].name, "torp")) : (name_matches(found[i].name) || found[i].torp || (s_vesc_only && found[i].nus && !found[i].emg))) &&
                         found[i].rssi > (found[i].torp ? -97 : -80)) pick = &found[i];   /* TORP's own service UUID is unique, so a weak one is still safe to pick (Kevin's TC1000 heard at -85..-91 dBm) */
            }
            if (pick) vesc_connect(pick);
        } else if (!scanning && now - s_last_scan_us > 14000000) {
            s_last_scan_us = now;
            ble_scan_start(4);
        }
        was_scanning = ble_scan_running();
    }
}

void vesc_start(void)
{
    load();
    fac_load();
    s_tx_mtx = xSemaphoreCreateMutex();
    { nvs_handle_t h; if (nvs_open("vesc", NVS_READONLY, &h) == ESP_OK) { uint8_t v; int8_t m; if (nvs_get_u8(h, "hudmode", &v) == ESP_OK) s_hud_mode = v; if (nvs_get_i8(h, "wmode", &m) == ESP_OK && m >= -1 && m <= 2) s_want_mode = m; nvs_close(h); } }
    if (esp_ble_gattc_app_register(GATT_APP_ID) != ESP_OK) { ESP_LOGE(TAG, "GATT app register failed"); return; }
    xTaskCreate(mgr_task, "vesc", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "auto-connect %s, saved: %s", s_auto ? "ON" : "OFF", s_saved ? s_saved_name : "none");
}

bool vesc_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    if (ev == ESP_GATTC_REG_EVT) {
        if (p->reg.app_id != GATT_APP_ID) return false;
        gattc_cb(ev, gif, p);
        return true;
    }
    if (s_if == ESP_GATT_IF_NONE || gif != s_if) return false;
    if (s_state == VESC_IDLE && ev != ESP_GATTC_OPEN_EVT) return false;   /* nothing of ours is in progress */
    gattc_cb(ev, gif, p);
    return true;
}

void vesc_disconnect(void)
{
    if (s_state != VESC_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}
