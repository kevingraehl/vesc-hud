/*
 * BeeLatch over Bluetooth (Bluedroid GATT client over the C6).
 *
 * Contract: Ultra Bee Can Bus/ride-link-mobile/docs/EMG_BLE_SPEC.md
 *   service   6e8c0001-b5a3-4f93-a0eb-5a1b0e2d4c10
 *   telemetry 6e8c0002-...  read + notify  (v1 / v2, v3 extension after the bike flags)
 *
 * Rules (Kevin 2026-11-11):
 *   - CAN first. While CAN data is live, BeeLatch data is not shown.
 *   - Auto-connect (setting, default ON): connect to the saved BeeLatch; if none
 *     is saved, connect to the NEAREST one (strongest signal, > -80 dBm) and
 *     save it, so a group ride never swaps to someone else's bike later.
 *   - Tapping a BeeLatch on the BLUETOOTH page connects to it and saves it.
 *   - FORGET clears the saved one.
 * The HUD only listens: it never writes settings to the BeeLatch.
 */
#include "ble_beelatch.h"

#include <math.h>
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_gattc_api.h"
#include "esp_gap_ble_api.h"
#include "esp_gatt_common_api.h"
#include "nvs.h"
#include "telemetry.h"
#include "net_ota.h"
#include "ble_scan.h"
#include "ble_ant.h"
#include "ble_vesc.h"
#include "ble_fardriver.h"
#include "ble_charger.h"

static const char *TAG = "beelatch";

#define UB_SPEED_KMH_PER_COUNT 1.0f   /* same provisional scale as can_ultrabee.c */
#define KMH_TO_MPH 0.621371f

static const uint8_t SVC_UUID[16] = { 0x10, 0x4c, 0x2d, 0x0e, 0x1b, 0x5a, 0xeb, 0xa0,
                                      0x93, 0x4f, 0xa3, 0xb5, 0x01, 0x00, 0x8c, 0x6e };
static const uint8_t TEL_UUID[16] = { 0x10, 0x4c, 0x2d, 0x0e, 0x1b, 0x5a, 0xeb, 0xa0,
                                      0x93, 0x4f, 0xa3, 0xb5, 0x02, 0x00, 0x8c, 0x6e };

static volatile bl_state_t s_state = BL_IDLE;
static esp_gatt_if_t s_if = ESP_GATT_IF_NONE;
static uint16_t s_conn, s_svc_start, s_svc_end, s_tel;
static esp_bd_addr_t s_peer;
static char s_name[32];
static int64_t s_last_rx_us, s_last_scan_us;
static bool s_published;
static bool s_bike_live;        /* last packet had flags bit0 (the BeeLatch hears the bike) */

/* Auto-pick (Kevin 2026-11-16): a BeeLatch picked automatically is saved only once it hears the bike.
 * No bike data within PENDING_US -> drop it, skip its address until reboot, try the next one.
 * A tapped or already-saved BeeLatch is never skipped. */
#define PENDING_US 15000000
#define SKIP_MAX 4
static bool s_pending;          /* connected by auto-pick, not saved yet */
static int64_t s_pending_since_us;
static uint8_t s_pending_type;
static uint8_t s_skip[SKIP_MAX][6];
static int s_nskip;

/* saved */
static bool s_auto = true, s_saved;
static uint8_t s_saved_addr[6], s_saved_type;
static char s_saved_name[32];

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("bl", NVS_READWRITE, &h) != ESP_OK) return;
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
    if (nvs_open("bl", NVS_READONLY, &h) != ESP_OK) return;
    uint8_t v;
    size_t n = 6;
    if (nvs_get_u8(h, "auto", &v) == ESP_OK) s_auto = v;
    if (nvs_get_u8(h, "saved", &v) == ESP_OK) s_saved = v;
    nvs_get_blob(h, "addr", s_saved_addr, &n);
    nvs_get_u8(h, "type", &s_saved_type);
    n = sizeof s_saved_name;
    nvs_get_str(h, "name", s_saved_name, &n);
    nvs_close(h);
    if (s_saved && strncmp(s_saved_name, "BeeLatch", 8) != 0) {   /* a charger saved by mistake (pre-fix tap) */
        ESP_LOGW(TAG, "saved device \"%s\" is not a BeeLatch, forgetting it", s_saved_name);
        s_saved = false;
        s_saved_name[0] = 0;
        save();
    }
}

bl_state_t beelatch_state(void) { return s_state; }
const char *beelatch_name(void) { return s_state == BL_CONNECTED || s_state == BL_CONNECTING ? s_name : s_saved_name; }
bool beelatch_auto(void) { return s_auto; }
bool beelatch_saved(void) { return s_saved; }
bool beelatch_bike_live(void) { return s_state == BL_CONNECTED && s_bike_live; }

static bool skipped(const uint8_t *a)
{
    for (int i = 0; i < s_nskip; i++) if (memcmp(s_skip[i], a, 6) == 0) return true;
    return false;
}

void beelatch_set_auto(bool on) { s_auto = on; save(); }

void beelatch_forget(void)
{
    s_saved = false;
    s_saved_name[0] = 0;
    save();
    if (s_state != BL_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}

static bool can_live(void)
{
    telemetry_t d;
    telemetry_get(&d);
    return d.link == LINK_UP && d.source && strcmp(d.source, "ULTRA BEE") == 0 &&
           esp_log_timestamp() - d.updated_ms < 1500;
}

static void save_current(void)   /* make the connected/connecting device "my" BeeLatch */
{
    memcpy(s_saved_addr, s_peer, 6);
    s_saved_type = s_pending_type;
    snprintf(s_saved_name, sizeof s_saved_name, "%s", s_name);
    s_saved = true;
    s_pending = false;
    save();
}

static void connect_to(const ble_found_t *dev, bool save_now)
{
    if (strncmp(dev->name, "BeeLatch", 8) != 0) return;   /* BeeLatch only; chargers use ble_charger.c */
    if (s_if == ESP_GATT_IF_NONE || s_state == BL_CONNECTING || s_state == BL_CONNECTED) return;
    ble_scan_stop();
    memcpy(s_peer, dev->addr, 6);
    snprintf(s_name, sizeof s_name, "%s", dev->name[0] ? dev->name : "BeeLatch");
    s_pending_type = dev->addr_type;
    s_bike_live = false;
    if (save_now) save_current();   /* tapped or already saved */
    else { s_pending = true; s_pending_since_us = esp_timer_get_time(); }
    ESP_LOGI(TAG, "connecting to %s (%d dBm)%s", s_name, dev->rssi, s_pending ? ", saved once it hears the bike" : "");
    s_state = BL_CONNECTING;
    if (esp_ble_gattc_open(s_if, s_peer, dev->addr_type, true) != ESP_OK) { s_state = BL_IDLE; s_pending = false; }
}

void beelatch_connect(const ble_found_t *dev) { connect_to(dev, true); }   /* tap on the BLUETOOTH page */

/* ---------------------------------------------------------------- packet */
static uint16_t u16(const uint8_t *p) { return p[0] | (p[1] << 8); }
static int16_t i16(const uint8_t *p) { return (int16_t)u16(p); }

static void parse(const uint8_t *d, int len)
{
    if (len < 10 || (d[0] != 1 && d[0] != 2)) return;
    s_last_rx_us = esp_timer_get_time();
    static int pk;
    if (pk++ % 20 == 0) ESP_LOGI(TAG, "packet v%d len %d flags 0x%02x cells %d  %.1f V", d[0], len, d[1], d[2], u16(d + 4) * 0.1);
    s_bike_live = d[1] & 1;
    if (s_bike_live && s_pending) {
        ESP_LOGI(TAG, "%s hears the bike, saving it", s_name);
        save_current();
    }
    if (can_live()) return;   /* CAN first */

    telemetry_t t;
    telemetry_blank(&t, "BEELATCH");
    uint8_t flags = d[1];
    int n = d[2];
    t.link = (flags & 1) ? LINK_UP : LINK_DOWN;   /* bit0: the BeeLatch hears the bike */
    if (flags & 2) {
        t.pack_volts = u16(d + 4) * 0.1f;
        t.battery_amps = -i16(d + 6) * 0.1f;      /* ASSUMED raw bike sign (- = drawing), flipped to HUD + = drawing. Verify on a bike. */
        t.battery_pct = u16(d + 8) * 0.01f;
        t.watts = t.pack_volts * t.battery_amps;
    }
    if (n > TELEM_MAX_CELLS) n = TELEM_MAX_CELLS;
    if (10 + 2 * n > len) n = (len - 10) / 2;
    int lo = 0, hi = 0;
    for (int i = 0; i < n; i++) {
        uint16_t mv = u16(d + 10 + 2 * i);
        t.cell_mv[i] = mv;
        if (!mv) continue;
        if (!lo || mv < lo) lo = mv;
        if (mv > hi) hi = mv;
    }
    t.n_cells = n;
    t.cell_low_mv = lo;
    t.cell_high_mv = hi;

    if (d[0] == 2) {
        int o = 10 + 2 * d[2];
        if (o < len) {
            int nt = d[o];
            t.n_temps = nt < TELEM_MAX_TEMPS ? nt : TELEM_MAX_TEMPS;
            for (int i = 0; i < t.n_temps && o + 3 + 2 * i <= len; i++) {
                int16_t v = i16(d + o + 1 + 2 * i);
                t.temps_c[i] = v == 0x7FFF ? NAN : v * 0.1f;
                if (!isnan(t.temps_c[i]) && (isnan(t.pack_temp_c) || t.temps_c[i] > t.pack_temp_c)) t.pack_temp_c = t.temps_c[i];
            }
            o += 1 + 2 * nt;
            if (o + 2 <= len) {
                uint16_t sp = u16(d + o);
                if (sp != 0xFFFF) t.speed_mph = sp * UB_SPEED_KMH_PER_COUNT * KMH_TO_MPH;   /* provisional scale */
                o += 2;
            }
            if (o < len) {
                uint8_t bf = d[o];
                if (bf & 0x01) t.kickstand_down = (bf & 0x02) ? 1 : 0;
                if (bf & 0x04) t.ready = (bf & 0x08) ? 1 : 0;
                if (bf & 0x10) t.key_on = (bf & 0x20) ? 1 : 0;
                int e = o + 1;
                if (e + 7 <= len && d[e] == 3) {          /* v3 bike-data extension */
                    uint16_t valid = u16(d + e + 2);
                    if (valid & 0x0001) {
                        switch (d[e + 4]) {
                        case 0: t.gear = GEAR_ECO; break;
                        case 1: t.gear = GEAR_SPORT; break;
                        case 3: t.gear = GEAR_DAILY; break;
                        default: break;
                        }
                    }
                    if ((valid & 0x0002) && d[e + 6] != 0xFF) t.reverse = d[e + 6] == 1;
                    /* Only decodes the CAN dictionary backs (CAN_FRAME_DICTIONARY.md, 2026-11-18). */
                    const bool lb2 = flags & 0x08;
                    /* LB2 Turbo phase 0x113 d3: 1 available/armed, 2 running (CONFIRMED). Ultra Bee: UNKNOWN, ignored. */
                    if (lb2 && (valid & 0x0001) && e + 5 < len && d[e + 5] <= 2) t.turbo = d[e + 5];
                    /* Throttle: LB2 0x115 d6 CONFIRMED. Ultra Bee 0x213 d4 is DISPROVEN (constant), ignored. */
                    if (lb2 && (valid & 0x0004) && e + 9 < len && d[e + 9] <= 100) t.throttle_pct = d[e + 9];
                    /* Traction control: Ultra Bee 0x315 d2, LB2 0x317 d1 (both CONFIRMED). */
                    if ((valid & 0x0008) && e + 11 < len) {
                        if (d[e + 10] <= 1) t.traction_on = d[e + 10];
                        if (d[e + 11] >= 1 && d[e + 11] <= 3) t.traction_level = d[e + 11];
                    }
                    /* Ultra Bee 0x012 check-engine and fault/alert bits: PROVISIONAL (external parser, no fault ever captured). */
                    if (!lb2 && (valid & 0x0040) && e + 17 < len && d[e + 17] <= 1) t.check_engine = d[e + 17];
                    if (!lb2 && (valid & 0x0080) && e + 22 < len) {
                        static const uint8_t base[5] = { 100, 108, 128, 140, 148 };
                        static const uint8_t mask[5] = { 0xFF, 0xFF, 0x0F, 0xFF, 0x1F };
                        for (int k = 0; k < 5; k++) {
                            uint8_t b = d[e + 18 + k] & mask[k];
                            for (int bit = 0; bit < 8 && t.n_fault_codes < (int)sizeof t.fault_codes; bit++)
                                if (b & (1 << bit)) t.fault_codes[t.n_fault_codes++] = base[k] + bit;
                        }
                    }
                } else if (e < len && d[e] != 0xFF && d[e] <= 3) {   /* optional drive-mode byte */
                    t.gear = d[e] == 0 ? GEAR_ECO : d[e] == 1 ? GEAR_SPORT : d[e] == 3 ? GEAR_DAILY : GEAR_UNKNOWN;
                }
            }
        }
    }
    telemetry_publish(&t);
    s_published = true;
}

/* ---------------------------------------------------------------- GATT client */
static void gattc_cb(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    if (ant_gattc_event(ev, gif, p)) return;      /* ANT BMS client (app 1) */
    if (charger_gattc_event(ev, gif, p)) return;  /* Bee Charger client (app 2) */
    if (vesc_gattc_event(ev, gif, p)) return;     /* VESC client (app 3) */
    if (fardriver_gattc_event(ev, gif, p)) return; /* Fardriver client (app 4) */
    switch (ev) {
    case ESP_GATTC_REG_EVT:
        if (p->reg.app_id == 0) s_if = gif;
        break;
    case ESP_GATTC_OPEN_EVT:
        if (p->open.status != ESP_GATT_OK) {
            ESP_LOGW(TAG, "connect failed (%d)", p->open.status);
            s_state = BL_IDLE;
            s_pending = false;
            break;
        }
        s_conn = p->open.conn_id;
        ESP_LOGI(TAG, "connected, discovering");
        esp_ble_gattc_send_mtu_req(gif, s_conn);
        s_svc_start = s_svc_end = 0;
        esp_ble_gattc_search_service(gif, s_conn, NULL);   /* all services; match below */
        break;
    case ESP_GATTC_SEARCH_RES_EVT: {
        const esp_bt_uuid_t *u = &p->search_res.srvc_id.uuid;
        if (u->len == ESP_UUID_LEN_128) {
            const uint8_t *b = u->uuid.uuid128;
            ESP_LOGI(TAG, "service %02x%02x%02x%02x-... handles %u-%u", b[15], b[14], b[13], b[12],
                     p->search_res.start_handle, p->search_res.end_handle);
            if (memcmp(b, SVC_UUID, 16) == 0) {
                s_svc_start = p->search_res.start_handle;
                s_svc_end = p->search_res.end_handle;
            }
        } else {
            ESP_LOGI(TAG, "service 0x%04x", u->len == ESP_UUID_LEN_16 ? u->uuid.uuid16 : 0);
        }
        break;
    }
    case ESP_GATTC_SEARCH_CMPL_EVT: {
        if (!s_svc_start) { ESP_LOGW(TAG, "no EMG service on this device"); esp_ble_gattc_close(gif, s_conn); break; }
        esp_gattc_char_elem_t ch;
        uint16_t cnt = 1;
        esp_bt_uuid_t u = { .len = ESP_UUID_LEN_128 };
        memcpy(u.uuid.uuid128, TEL_UUID, 16);
        if (esp_ble_gattc_get_char_by_uuid(gif, s_conn, s_svc_start, s_svc_end, u, &ch, &cnt) != ESP_GATT_OK || !cnt) {
            ESP_LOGW(TAG, "no telemetry characteristic");
            esp_ble_gattc_close(gif, s_conn);
            break;
        }
        s_tel = ch.char_handle;
        esp_ble_gattc_register_for_notify(gif, s_peer, s_tel);
        break;
    }
    case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
        esp_gattc_descr_elem_t de;
        uint16_t cnt = 1;
        esp_bt_uuid_t cccd = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG };
        if (esp_ble_gattc_get_descr_by_char_handle(gif, s_conn, s_tel, cccd, &de, &cnt) == ESP_GATT_OK && cnt) {
            uint8_t on[2] = { 1, 0 };
            esp_ble_gattc_write_char_descr(gif, s_conn, de.handle, 2, on, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
        }
        esp_ble_gattc_read_char(gif, s_conn, s_tel, ESP_GATT_AUTH_REQ_NONE);   /* first packet now */
        s_state = BL_CONNECTED;
        s_last_rx_us = esp_timer_get_time();
        ESP_LOGI(TAG, "subscribed to %s telemetry", s_name);
        break;
    }
    case ESP_GATTC_READ_CHAR_EVT:
        if (p->read.status == ESP_GATT_OK) parse(p->read.value, p->read.value_len);
        break;
    case ESP_GATTC_NOTIFY_EVT:
        parse(p->notify.value, p->notify.value_len);
        break;
    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGI(TAG, "disconnected (reason 0x%x)", p->disconnect.reason);
        s_state = BL_IDLE;
        s_pending = false;   /* never heard the bike: stays unsaved, auto-pick tries again */
        s_bike_live = false;
        break;
    default:
        break;
    }
}

/* ---------------------------------------------------------------- manager */
static void mgr_task(void *arg)
{
    static ble_found_t found[BLE_SCAN_MAX_DEVICES];
    bool was_scanning = false;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(500));
        int64_t now = esp_timer_get_time();
        /* Let Wi-Fi finish joining first (BLE + Wi-Fi share the C6 radio). */
        if (!net_up() && now < 25000000) { was_scanning = ble_scan_running(); continue; }

        /* stale data: tell the UI after 3 s without a packet */
        if (s_published && now - s_last_rx_us > 3000000) {
            telemetry_t t;
            telemetry_blank(&t, "BEELATCH");
            telemetry_publish(&t);
            s_published = false;
        }
        /* auto-picked BeeLatch that never heard the bike (bench unit, tracker, someone else's parked bike) */
        if (s_pending && s_state == BL_CONNECTED && now - s_pending_since_us > PENDING_US) {
            ESP_LOGW(TAG, "%s sent no bike data in %d s, skipping it until restart", s_name, PENDING_US / 1000000);
            if (s_nskip < SKIP_MAX) memcpy(s_skip[s_nskip++], s_peer, 6);
            s_pending = false;
            esp_ble_gattc_close(s_if, s_conn);
        }
        if (!ble_ready() || s_state != BL_IDLE || !s_auto || can_live()) { was_scanning = ble_scan_running(); continue; }

        bool scanning = ble_scan_running();
        if (was_scanning && !scanning) {      /* a scan just finished: pick a target */
            int n = ble_scan_results(found, BLE_SCAN_MAX_DEVICES);   /* strongest first */
            const ble_found_t *pick = NULL;
            for (int i = 0; i < n && !pick; i++) {
                bool is_bl = found[i].emg && strncmp(found[i].name, "BeeLatch", 8) == 0;
                if (s_saved) { if (memcmp(found[i].addr, s_saved_addr, 6) == 0) pick = &found[i]; }
                else if (is_bl && found[i].rssi > -80 && !skipped(found[i].addr)) pick = &found[i];
            }
            if (pick) connect_to(pick, s_saved);   /* saved one: keep; new one: save once it hears the bike */
        } else if (!scanning && now - s_last_scan_us > 10000000) {
            s_last_scan_us = now;
            ble_scan_start(4);
        }
        was_scanning = ble_scan_running();
    }
}

/* The one GATT client callback for every Bluetooth client (BeeLatch, ANT, charger, VESC/TORP,
 * Fardriver). Must run in EVERY bike mode, before any *_start() registers its app id: when it
 * lived only in beelatch_start(), TORP/VESC/FARDRIVER modes could scan but never connect. */
void ble_gattc_hub_start(void)
{
    static bool done;
    if (done) return;
    if (esp_ble_gattc_register_callback(gattc_cb) != ESP_OK) { ESP_LOGE(TAG, "GATT callback register failed"); return; }
    esp_ble_gatt_set_local_mtu(185);
    done = true;
}

void beelatch_start(void)
{
    load();
    ble_gattc_hub_start();
    if (esp_ble_gattc_app_register(0) != ESP_OK) {
        ESP_LOGE(TAG, "GATT client register failed");
        return;
    }
    xTaskCreate(mgr_task, "beelatch", 4096, NULL, 4, NULL);
    ESP_LOGI(TAG, "auto-connect %s, saved: %s", s_auto ? "ON" : "OFF", s_saved ? s_saved_name : "none");
}

void beelatch_disconnect(void)   /* OTA: drop the link without forgetting the device */
{
    if (s_state != BL_IDLE && s_if != ESP_GATT_IF_NONE) esp_ble_gattc_close(s_if, s_conn);
}
