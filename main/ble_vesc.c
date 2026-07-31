/*===========================================================================
  ble_vesc.c
  Bluedroid GATT client for a VESC-based FOCBOX Unity, talking standard VESC
  serial "COMM" packets over a BLE UART transport (Nordic UART Service,
  falling back to the HM-10-style FFE0/FFE1/FFE2 UUID set).

  NOTE: this used to be a NimBLE client. NimBLE reliably killed the link to
  this specific peripheral a few seconds after connecting (HCI supervision
  timeout, zero notify data ever received) regardless of write type
  (with/without response), poll rate, or connection parameters. A baseline
  test using the classic Arduino BLE library (which wraps Bluedroid)
  sustained the identical connection indefinitely and received real
  telemetry immediately -- so this was a NimBLE-vs-this-peripheral issue,
  not a protocol bug. Bluedroid is the reliable path.

  Payload: standard VESC serial COMM packet protocol --
    start(2=8bit-len | 3=16bit-len) len[..] payload[..] crc16_hi crc16_lo stop(0x03)
  CRC16-CCITT (poly 0x1021, init 0) over the payload only.

  BLE ATT MTU is ~20 bytes by default, so a single VESC packet almost always
  spans multiple notifications -- fed into a rolling buffer and parsed
  incrementally.
===========================================================================*/

#include "ble_vesc.h"
#include "settings.h"

#include <math.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gattc_api.h"
#include "esp_gatt_defs.h"
#include "esp_gatt_common_api.h"

static const char *TAG = "VescBLE";

#define NUS_SVC_UUID_STR  "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define NUS_RX_UUID_STR   "6e400002-b5a3-f393-e0a9-e50e24dcca9e"  // write
#define NUS_TX_UUID_STR   "6e400003-b5a3-f393-e0a9-e50e24dcca9e"  // notify

#define HM10_SVC_UUID16   0xFFE0
#define HM10_TX_UUID16    0xFFE1  // notify
#define HM10_RX_UUID16    0xFFE2  // write

#define COMM_FW_VERSION 0
#define COMM_GET_VALUES 4
#define COMM_SET_MCCONF_TEMP 48
#define COMM_GET_MCCONF_TEMP 91

#define GATTC_APP_ID 0

// ---- Live data ----
static vesc_data_t live_data = {
    .ble_status = "Scanning...",
};
static SemaphoreHandle_t data_mutex = NULL;

static volatile bool g_ble_hud_on = true;
static volatile bool g_scan_paused = false;
static void (*detected_mode_cb)(int detected_mode) = NULL;

void vesc_ble_set_detected_mode_cb(void (*cb)(int detected_mode)) { detected_mode_cb = cb; }

// ---- CRC16-CCITT (poly 0x1021, init 0) ----
static uint16_t vesc_crc16(const uint8_t *buf, unsigned len)
{
    uint16_t crc = 0;
    for (unsigned i = 0; i < len; i++) {
        crc ^= (uint16_t)buf[i] << 8;
        for (int b = 0; b < 8; b++) {
            crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

// ---- Big-endian buffer helpers (VESC wire format) ----
static int16_t bget_i16(const uint8_t *b, int *i) { int16_t v = (int16_t)((b[*i] << 8) | b[*i+1]); *i += 2; return v; }
static int32_t bget_i32(const uint8_t *b, int *i) {
    int32_t v = ((int32_t)b[*i] << 24) | ((int32_t)b[*i+1] << 16) | ((int32_t)b[*i+2] << 8) | (int32_t)b[*i+3];
    *i += 4; return v;
}
static uint8_t bget_u8(const uint8_t *b, int *i) { return b[(*i)++]; }

// VESC's custom "float32_auto" encoding (see buffer_append_float32_auto /
// buffer_get_float32_auto in vedderb/bldc util/buffer.c) -- NOT plain
// IEEE-754. Ported byte-for-byte from the real firmware source rather than
// guessed, since this feeds a command that adjusts live current/speed limits.
static void bput_f32auto(uint8_t *buf, int *i, float number)
{
    if (fabsf(number) < 1.5e-38f) number = 0.0f;
    int e = 0;
    float sig = frexpf(number, &e);
    float sig_abs = fabsf(sig);
    uint32_t sig_i = 0;
    if (sig_abs >= 0.5f) {
        sig_i = (uint32_t)((sig_abs - 0.5f) * 2.0f * 8388608.0f);
        e += 126;
    }
    uint32_t res = (((uint32_t)e & 0xFF) << 23) | (sig_i & 0x7FFFFF);
    if (sig < 0) res |= (1U << 31);
    buf[(*i)++] = (uint8_t)(res >> 24);
    buf[(*i)++] = (uint8_t)(res >> 16);
    buf[(*i)++] = (uint8_t)(res >> 8);
    buf[(*i)++] = (uint8_t)(res);
}

// Inverse of bput_f32auto -- ported from buffer_get_float32_auto.
static float bget_f32auto(const uint8_t *buf, int *i)
{
    uint32_t res = ((uint32_t)buf[*i] << 24) | ((uint32_t)buf[*i+1] << 16) |
                   ((uint32_t)buf[*i+2] << 8) | (uint32_t)buf[*i+3];
    *i += 4;
    int e = (res >> 23) & 0xFF;
    uint32_t sig_i = res & 0x7FFFFF;
    bool neg = res & (1U << 31);
    float sig = 0.0f;
    if (e != 0 || sig_i != 0) {
        sig = (float)sig_i / (8388608.0f * 2.0f) + 0.5f;
        e -= 126;
    }
    if (neg) sig = -sig;
    return ldexpf(sig, e);
}

const char *vesc_fault_name(vesc_fault_code_t code)
{
    switch (code) {
        case VESC_FAULT_NONE:                              return "OK";
        case VESC_FAULT_OVER_VOLTAGE:                       return "OVER VOLT";
        case VESC_FAULT_UNDER_VOLTAGE:                      return "UNDER VOLT";
        case VESC_FAULT_DRV:                                return "DRV FAULT";
        case VESC_FAULT_ABS_OVER_CURRENT:                   return "OVER CURRENT";
        case VESC_FAULT_OVER_TEMP_FET:                      return "FET OVERTEMP";
        case VESC_FAULT_OVER_TEMP_MOTOR:                    return "MOTOR OVERTEMP";
        case VESC_FAULT_GATE_DRIVER_OVER_VOLTAGE:           return "GATE OVERVOLT";
        case VESC_FAULT_GATE_DRIVER_UNDER_VOLTAGE:          return "GATE UNDERVOLT";
        case VESC_FAULT_MCU_UNDER_VOLTAGE:                  return "MCU UNDERVOLT";
        case VESC_FAULT_BOOTING_FROM_WATCHDOG_RESET:        return "WATCHDOG RESET";
        case VESC_FAULT_ENCODER_SPI:                        return "ENCODER SPI";
        case VESC_FAULT_ENCODER_SINCOS_BELOW_MIN_AMPLITUDE: return "ENCODER LOW";
        case VESC_FAULT_ENCODER_SINCOS_ABOVE_MAX_AMPLITUDE: return "ENCODER HIGH";
        case VESC_FAULT_FLASH_CORRUPTION:                   return "FLASH CORRUPT";
        case VESC_FAULT_HIGH_OFFSET_CURRENT_SENSOR_1:       return "CURR SENSE 1";
        case VESC_FAULT_HIGH_OFFSET_CURRENT_SENSOR_2:       return "CURR SENSE 2";
        case VESC_FAULT_HIGH_OFFSET_CURRENT_SENSOR_3:       return "CURR SENSE 3";
        case VESC_FAULT_UNBALANCED_CURRENTS:                return "UNBALANCED I";
        default:                                            return "UNKNOWN FAULT";
    }
}

// ---- Parse a COMM_GET_VALUES response payload (see ble_vesc.h note) ----
static void vesc_process_get_values(const uint8_t *payload, int len)
{
    if (len < 54) return;

    int i = 1; // skip COMM_GET_VALUES id byte

    // Modern VESC GET_VALUES layout (confirmed against real captured bytes --
    // v_in at this offset decoded to 44.2V, matching the pack's real voltage
    // read from VESC Tool). Includes id/iq current fields that an older
    // format guess here was missing, which had shifted every field after
    // duty_now by 8 bytes and produced garbage ERPM/speed.
    int fet_temp_x10   = bget_i16(payload, &i);
    int motor_temp_x10 = bget_i16(payload, &i);
    int32_t current_motor_x100 = bget_i32(payload, &i); // phase current
    int32_t current_in_x100 = bget_i32(payload, &i);    // battery current
    i += 4; // id (int32 /100)
    i += 4; // iq (int32 /100)
    i += 2; // duty_now (int16 /1000)
    int32_t erpm_raw   = bget_i32(payload, &i);
    int v_in_x10       = bget_i16(payload, &i);
    int32_t ah_x10000  = bget_i32(payload, &i);
    i += 4; // amp_hours_charged
    i += 4; // watt_hours
    i += 4; // watt_hours_charged
    i += 4; // tachometer
    int32_t tach_abs   = bget_i32(payload, &i);
    uint8_t fault      = bget_u8(payload, &i);

    if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(10)) != pdTRUE) return;

    live_data.fet_temp       = fet_temp_x10 / 10;
    live_data.motor_temp     = motor_temp_x10 / 10;
    live_data.battery_current = current_in_x100 / 100.0f;
    live_data.phase_current   = current_motor_x100 / 100.0f;
    live_data.erpm           = (float)erpm_raw;
    live_data.voltage        = v_in_x10 / 10.0f;
    live_data.amp_hours      = ah_x10000 / 10000.0f;
    live_data.tachometer     = tach_abs;
    live_data.fault_code     = (vesc_fault_code_t)fault;
    live_data.power_watts    = live_data.voltage * live_data.battery_current;

    float pole_pairs   = VESC_POLE_PAIRS;
    float wheel_dia_mm = (float)settings_get_wheel_diameter_mm();
    float mech_rpm      = fabsf(live_data.erpm) / pole_pairs / VESC_GEAR_RATIO;
    float wheel_circ_m  = (float)M_PI * (wheel_dia_mm / 1000.0f);
    float speed_kmh      = mech_rpm * wheel_circ_m * 60.0f / 1000.0f;
    live_data.speed_mph  = speed_kmh * 0.621371f;

    // Odometer -- ported directly from mc_interface_get_distance_abs() in
    // the real firmware source (motor/mc_interface.c):
    //   distance_m = tachometer_abs * (wheel_diameter * PI) / (3 * motor_poles * gear_ratio)
    // si_motor_poles there is POLE COUNT, not pole PAIRS, hence *2 below.
    float motor_pole_count = VESC_POLE_PAIRS * 2.0f;
    float odo_scale_m = wheel_circ_m / (3.0f * motor_pole_count * VESC_GEAR_RATIO);
    live_data.odometer_miles = (fabsf((float)tach_abs) * odo_scale_m) / 1609.34f;

    xSemaphoreGive(data_mutex);
}

// ---- Incremental packet framing ----
static uint8_t rx_ring[512];
static int     rx_ring_len = 0;

static void vesc_process_fw_version(const uint8_t *payload, int len);
static void vesc_process_mcconf_temp(const uint8_t *payload, int len);

static void vesc_feed_bytes(const uint8_t *data, int len)
{
    if (len <= 0) return;
    if (rx_ring_len + len > (int)sizeof(rx_ring)) {
        rx_ring_len = 0; // overflowed without a valid frame -- reset and resync
    }
    memcpy(rx_ring + rx_ring_len, data, len);
    rx_ring_len += len;

    for (;;) {
        if (rx_ring_len < 1) return;
        uint8_t start = rx_ring[0];
        if (start != 2 && start != 3) {
            memmove(rx_ring, rx_ring + 1, --rx_ring_len);
            continue;
        }

        int hdr_len, payload_len;
        if (start == 2) {
            if (rx_ring_len < 2) return;
            hdr_len = 2;
            payload_len = rx_ring[1];
        } else {
            if (rx_ring_len < 3) return;
            hdr_len = 3;
            payload_len = (rx_ring[1] << 8) | rx_ring[2];
        }

        int total_len = hdr_len + payload_len + 2 /*crc*/ + 1 /*stop*/;
        if (total_len > (int)sizeof(rx_ring)) {
            memmove(rx_ring, rx_ring + 1, --rx_ring_len);
            continue;
        }
        if (rx_ring_len < total_len) return; // wait for more bytes

        const uint8_t *payload = rx_ring + hdr_len;
        uint16_t crc_calc = vesc_crc16(payload, payload_len);
        uint16_t crc_recv = ((uint16_t)payload[payload_len] << 8) | payload[payload_len + 1];
        uint8_t stop = payload[payload_len + 2];

        if (stop == 0x03 && crc_calc == crc_recv) {
            if (payload_len >= 1 && payload[0] == COMM_GET_VALUES) {
                vesc_process_get_values(payload, payload_len);
            } else if (payload_len >= 1 && payload[0] == COMM_FW_VERSION) {
                vesc_process_fw_version(payload, payload_len);
            } else if (payload_len >= 1 && payload[0] == COMM_SET_MCCONF_TEMP) {
                ESP_LOGI(TAG, "Profile applied (ACK)");
            } else if (payload_len >= 1 && payload[0] == COMM_GET_MCCONF_TEMP) {
                vesc_process_mcconf_temp(payload, payload_len);
            }
            memmove(rx_ring, rx_ring + total_len, rx_ring_len - total_len);
            rx_ring_len -= total_len;
        } else {
            memmove(rx_ring, rx_ring + 1, --rx_ring_len);
        }
    }
}

// ---- Bluedroid GATT client state ----
static esp_gatt_if_t   g_gattc_if      = ESP_GATT_IF_NONE;
static uint16_t        g_conn_id       = 0xFFFF;
static esp_bd_addr_t   g_remote_bda    = {0};
static bool             g_connected     = false;
static uint16_t        rx_write_handle = 0;
static uint16_t        tx_notify_handle = 0;
static uint16_t        svc_start_handle = 0, svc_end_handle = 0;
static bool             uart_ready       = false;

static esp_bt_uuid_t str_to_uuid128(const char *s)
{
    // Parses "xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx" into ESP's little-endian uuid128 array.
    esp_bt_uuid_t u;
    u.len = ESP_UUID_LEN_128;
    uint8_t bytes[16];
    int bi = 0;
    unsigned v;
    const char *p = s;
    while (*p && bi < 16) {
        if (*p == '-') { p++; continue; }
        sscanf(p, "%2x", &v);
        bytes[bi++] = (uint8_t)v;
        p += 2;
    }
    // Input is big-endian textual UUID; esp_bt_uuid_t.uuid128 wants little-endian.
    for (int i = 0; i < 16; i++) u.uuid.uuid128[i] = bytes[15 - i];
    return u;
}

static bool uuid_eq(const esp_bt_uuid_t *a, const esp_bt_uuid_t *b)
{
    if (a->len != b->len) return false;
    if (a->len == ESP_UUID_LEN_16) return a->uuid.uuid16 == b->uuid.uuid16;
    if (a->len == ESP_UUID_LEN_32) return a->uuid.uuid32 == b->uuid.uuid32;
    return memcmp(a->uuid.uuid128, b->uuid.uuid128, 16) == 0;
}

static bool name_contains_ci(const char *hay, const char *needle)
{
    size_t hn = strlen(hay), nn = strlen(needle);
    if (nn == 0 || nn > hn) return false;
    for (size_t i = 0; i + nn <= hn; i++) {
        size_t j = 0;
        for (; j < nn; j++) {
            char a = hay[i + j], b = needle[j];
            if (a >= 'A' && a <= 'Z') a += 32;
            if (b >= 'A' && b <= 'Z') b += 32;
            if (a != b) break;
        }
        if (j == nn) return true;
    }
    return false;
}

static void vesc_send_packet(const uint8_t *payload, uint8_t len)
{
    if (!uart_ready || !g_connected || g_gattc_if == ESP_GATT_IF_NONE) return;
    uint16_t crc = vesc_crc16(payload, len);
    uint8_t pkt[261]; // 2 hdr + up to 255 payload + 2 crc + 1 stop
    pkt[0] = 2; // 8-bit length framing
    pkt[1] = len;
    memcpy(pkt + 2, payload, len);
    pkt[2 + len]     = (uint8_t)(crc >> 8);
    pkt[2 + len + 1] = (uint8_t)(crc & 0xFF);
    pkt[2 + len + 2] = 0x03;
    esp_ble_gattc_write_char(g_gattc_if, g_conn_id, rx_write_handle, 2 + len + 3, pkt,
                              ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
}

static void vesc_send_get_values(void)
{
    uint8_t payload[1] = { COMM_GET_VALUES };
    vesc_send_packet(payload, sizeof(payload));
}

// Safe, read-only -- first step before ever writing config (COMM_SET_APPCONF/
// MCCONF): confirms exactly which firmware build this controller runs so any
// future config write matches its real struct layout instead of guessing.
void vesc_request_fw_version(void)
{
    uint8_t payload[1] = { COMM_FW_VERSION };
    vesc_send_packet(payload, sizeof(payload));
}

static void vesc_process_fw_version(const uint8_t *payload, int len)
{
    if (len < 4) return;
    int major = payload[1];
    int minor = payload[2];
    char hw_name[32] = {0};
    int n = 0;
    while (n < len - 3 && n < 31 && payload[3 + n] != 0) { hw_name[n] = (char)payload[3 + n]; n++; }
    ESP_LOGI(TAG, "FW VERSION: %d.%d  HW: %s", major, minor, hw_name);
}

static float vesc_mph_to_erpm(float mph)
{
    float wheel_dia_mm = (float)settings_get_wheel_diameter_mm();
    float wheel_circ_m = (float)M_PI * (wheel_dia_mm / 1000.0f);
    float speed_kmh = mph / 0.621371f;
    float mech_rpm = (speed_kmh * 1000.0f) / (wheel_circ_m * 60.0f);
    return mech_rpm * VESC_POLE_PAIRS * VESC_GEAR_RATIO;
}

// Ride profiles: forward/reverse speed caps (mph) + current scale (0..1,
// applied to both drive and brake/regen current ceilings). Sent via
// COMM_SET_MCCONF_TEMP -- RAM-only (no flash write), forwarded over CAN to
// any linked controllers, reverts on power cycle.
typedef struct { float fwd_mph, rev_mph, power_pct, brake_pct; } vesc_profile_t;
static const vesc_profile_t k_profiles[3] = {
    { 5.0f,  3.0f,  0.30f, 0.30f },
    { 10.0f, 4.0f,  0.65f, 0.65f },
    { 99.0f, 99.0f, 1.00f, 1.00f },
};

void vesc_apply_profile(int profile_index)
{
    if (profile_index < 0 || profile_index > 2) return;
    if (!uart_ready || !g_connected) {
        ESP_LOGW(TAG, "Can't apply profile -- not connected");
        return;
    }
    const vesc_profile_t *p = &k_profiles[profile_index];

    uint8_t data[64];
    int i = 0;
    data[i++] = COMM_SET_MCCONF_TEMP;
    data[i++] = 0; // store: RAM only, no flash write
    data[i++] = 1; // forward_can: propagate to CAN-linked controllers
    data[i++] = 1; // ack: confirm it was applied
    data[i++] = 0; // divide_by_controllers: off

    bput_f32auto(data, &i, p->brake_pct);              // l_current_min_scale (negative/brake ceiling)
    bput_f32auto(data, &i, p->power_pct);               // l_current_max_scale (drive ceiling)
    bput_f32auto(data, &i, -vesc_mph_to_erpm(p->rev_mph)); // l_min_erpm (reverse cap)
    bput_f32auto(data, &i, vesc_mph_to_erpm(p->fwd_mph));  // l_max_erpm (forward cap)
    bput_f32auto(data, &i, -1.0f);       // l_min_duty -- left permissive, not part of this profile spec
    bput_f32auto(data, &i, 1.0f);        // l_max_duty
    bput_f32auto(data, &i, -100000.0f);  // l_watt_min -- effectively unlimited; current/erpm caps above bind first
    bput_f32auto(data, &i, 100000.0f);   // l_watt_max

    ESP_LOGI(TAG, "Applying profile %d: %.0fmph fwd / %.0fmph rev, %.0f%% power/brake",
             profile_index + 1, p->fwd_mph, p->rev_mph, p->power_pct * 100.0f);
    vesc_send_packet(data, (uint8_t)i);
}

// Read-only: asks the VESC what its CURRENTLY ACTIVE limits actually are,
// rather than ever assuming/overwriting on connect. This is the fix for a
// real danger -- writing a "safe default" on every reconnect meant a
// mid-ride BLE hiccup, or even just the HUD itself rebooting (brownout,
// crash) while the VESC keeps running and the rider keeps moving, could
// slam an active rider down to profile 0 with no warning. We now only ever
// write when the mode chip is explicitly tapped; on connect we just read
// and display the truth.
void vesc_request_mcconf_temp(void)
{
    uint8_t payload[1] = { COMM_GET_MCCONF_TEMP };
    vesc_send_packet(payload, sizeof(payload));
}

static void vesc_process_mcconf_temp(const uint8_t *payload, int len)
{
    if (len < 33) return; // cmd byte + 8 floats minimum
    int i = 1;
    float current_min_scale = bget_f32auto(payload, &i); // brake %
    float current_max_scale = bget_f32auto(payload, &i); // power %
    float min_erpm = bget_f32auto(payload, &i);
    float max_erpm = bget_f32auto(payload, &i);

    // Match against our 3 known profiles (generous tolerance -- ERPM in
    // particular is derived from mph via wheel/pole settings that could
    // drift slightly). No match => genuinely custom/unknown state, which we
    // show honestly rather than guessing.
    int detected = -1;
    for (int p = 0; p < 3; p++) {
        float want_max_erpm = vesc_mph_to_erpm(k_profiles[p].fwd_mph);
        float want_min_erpm = -vesc_mph_to_erpm(k_profiles[p].rev_mph);
        bool power_ok = fabsf(current_max_scale - k_profiles[p].power_pct) < 0.08f;
        bool brake_ok = fabsf(current_min_scale - k_profiles[p].brake_pct) < 0.08f;
        bool erpm_max_ok = fabsf(max_erpm - want_max_erpm) < (want_max_erpm * 0.1f + 50.0f);
        bool erpm_min_ok = fabsf(min_erpm - want_min_erpm) < (fabsf(want_min_erpm) * 0.1f + 50.0f);
        if (power_ok && brake_ok && erpm_max_ok && erpm_min_ok) { detected = p; break; }
    }

    ESP_LOGI(TAG, "Live VESC limits: power=%.0f%% brake=%.0f%% erpm=[%.0f,%.0f] -> detected mode %d",
             current_max_scale * 100.0f, current_min_scale * 100.0f, min_erpm, max_erpm, detected + 1);

    if (detected_mode_cb) detected_mode_cb(detected);
}

static void vesc_poll_task(void *arg)
{
    int tick = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(200));
        vesc_send_get_values();

        // Continuously re-confirm the live mode against reality, not just
        // once on connect. Closes the gap where the mode chip was tapped
        // while disconnected (VESC off, link dropped) -- that tap can never
        // change the display on its own now (see mode_chip_cb), so without
        // this poll the screen would just freeze on stale info instead of
        // self-correcting once the real state is readable again.
        if (++tick >= 10) { // ~2s at 200ms/tick
            tick = 0;
            vesc_request_mcconf_temp();
        }
    }
}

static void start_scan(void)
{
    if (g_scan_paused || !g_ble_hud_on) return;
    esp_ble_gap_start_scanning(0); // 0 = scan forever until stopped
}

static void reset_conn_state(void)
{
    g_connected = false;
    uart_ready = false;
    rx_write_handle = 0;
    tx_notify_handle = 0;
    svc_start_handle = 0;
    svc_end_handle = 0;
    rx_ring_len = 0;
    g_conn_id = 0xFFFF;
}

static void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT:
        start_scan();
        break;

    case ESP_GAP_BLE_SCAN_RESULT_EVT: {
        esp_ble_gap_cb_param_t *p = param;
        if (p->scan_rst.search_evt != ESP_GAP_SEARCH_INQ_RES_EVT) break;

        uint8_t name_len = 0;
        uint8_t *name = esp_ble_resolve_adv_data(p->scan_rst.ble_adv, ESP_BLE_AD_TYPE_NAME_CMPL, &name_len);
        if (!name || name_len == 0) {
            name = esp_ble_resolve_adv_data(p->scan_rst.ble_adv, ESP_BLE_AD_TYPE_NAME_SHORT, &name_len);
        }
        if (!name || name_len == 0) break;

        char namebuf[32] = {0};
        int n = name_len < 31 ? name_len : 31;
        memcpy(namebuf, name, n);
        ESP_LOGI(TAG, "Scan: [%s]", namebuf);

        if (!(name_contains_ci(namebuf, "vesc") || name_contains_ci(namebuf, "focbox") || name_contains_ci(namebuf, "unity"))) {
            break;
        }

        esp_ble_gap_stop_scanning();
        memcpy(g_remote_bda, p->scan_rst.bda, sizeof(esp_bd_addr_t));
        if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            snprintf(live_data.ble_status, sizeof(live_data.ble_status), "Connecting...");
            xSemaphoreGive(data_mutex);
        }
        esp_ble_gattc_open(g_gattc_if, p->scan_rst.bda, p->scan_rst.ble_addr_type, true);
        break;
    }

    case ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT:
        break;

    default:
        break;
    }
}

static void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if, esp_ble_gattc_cb_param_t *param)
{
    switch (event) {
    case ESP_GATTC_REG_EVT:
        g_gattc_if = gattc_if;
        esp_ble_gap_set_scan_params(&(esp_ble_scan_params_t){
            .scan_type          = BLE_SCAN_TYPE_ACTIVE,
            .own_addr_type      = BLE_ADDR_TYPE_PUBLIC,
            .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
            .scan_interval      = 0x50,
            .scan_window        = 0x30,
            .scan_duplicate     = BLE_SCAN_DUPLICATE_ENABLE,
        });
        break;

    case ESP_GATTC_CONNECT_EVT:
        g_conn_id = param->connect.conn_id;
        break;

    case ESP_GATTC_OPEN_EVT:
        if (param->open.status != ESP_GATT_OK) {
            ESP_LOGW(TAG, "Open failed, status=%d", param->open.status);
            reset_conn_state();
            start_scan();
            break;
        }
        g_connected = true;
        if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            live_data.ble_connected = true;
            snprintf(live_data.ble_status, sizeof(live_data.ble_status), "Connected");
            xSemaphoreGive(data_mutex);
        }
        esp_ble_gattc_search_service(gattc_if, param->open.conn_id, NULL);
        break;

    case ESP_GATTC_SEARCH_RES_EVT: {
        esp_bt_uuid_t nus = str_to_uuid128(NUS_SVC_UUID_STR);
        esp_bt_uuid_t hm10 = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = HM10_SVC_UUID16 };
        if (uuid_eq(&param->search_res.srvc_id.uuid, &nus) || uuid_eq(&param->search_res.srvc_id.uuid, &hm10)) {
            svc_start_handle = param->search_res.start_handle;
            svc_end_handle   = param->search_res.end_handle;
            ESP_LOGI(TAG, "Found %s service (handles %d-%d)",
                     uuid_eq(&param->search_res.srvc_id.uuid, &nus) ? "NUS" : "HM-10",
                     svc_start_handle, svc_end_handle);
        }
        break;
    }

    case ESP_GATTC_SEARCH_CMPL_EVT: {
        if (svc_start_handle == 0) {
            ESP_LOGW(TAG, "UART service not found");
            break;
        }
        uint16_t count = 0;
        esp_ble_gattc_get_attr_count(gattc_if, param->search_cmpl.conn_id, ESP_GATT_DB_CHARACTERISTIC,
                                      svc_start_handle, svc_end_handle, 0, &count);
        if (count == 0) break;

        esp_gattc_char_elem_t *chars = malloc(sizeof(esp_gattc_char_elem_t) * count);
        if (!chars) break;
        uint16_t got = count;
        if (esp_ble_gattc_get_all_char(gattc_if, param->search_cmpl.conn_id, svc_start_handle, svc_end_handle,
                                        chars, &got, 0) == ESP_GATT_OK) {
            esp_bt_uuid_t rx_uuid = str_to_uuid128(NUS_RX_UUID_STR);
            esp_bt_uuid_t tx_uuid = str_to_uuid128(NUS_TX_UUID_STR);
            esp_bt_uuid_t rx16 = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = HM10_RX_UUID16 };
            esp_bt_uuid_t tx16 = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = HM10_TX_UUID16 };
            for (int i = 0; i < got; i++) {
                if (uuid_eq(&chars[i].uuid, &rx_uuid) || uuid_eq(&chars[i].uuid, &rx16)) {
                    rx_write_handle = chars[i].char_handle;
                } else if (uuid_eq(&chars[i].uuid, &tx_uuid) || uuid_eq(&chars[i].uuid, &tx16)) {
                    tx_notify_handle = chars[i].char_handle;
                }
            }
        }
        free(chars);

        if (tx_notify_handle) {
            esp_ble_gattc_register_for_notify(gattc_if, g_remote_bda, tx_notify_handle);
        }
        break;
    }

    case ESP_GATTC_REG_FOR_NOTIFY_EVT: {
        if (param->reg_for_notify.status != ESP_GATT_OK) break;
        uint16_t count = 0;
        esp_ble_gattc_get_attr_count(gattc_if, g_conn_id, ESP_GATT_DB_DESCRIPTOR,
                                      tx_notify_handle, tx_notify_handle + 1, tx_notify_handle, &count);
        if (count == 0) break;
        esp_gattc_descr_elem_t descr;
        uint16_t got = 1;
        if (esp_ble_gattc_get_descr_by_char_handle(gattc_if, g_conn_id, tx_notify_handle,
                (esp_bt_uuid_t){ .len = ESP_UUID_LEN_16, .uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG },
                &descr, &got) == ESP_GATT_OK && got == 1) {
            uint8_t notify_en[2] = {0x01, 0x00};
            esp_ble_gattc_write_char_descr(gattc_if, g_conn_id, descr.handle, sizeof(notify_en), notify_en,
                                            ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
        }
        break;
    }

    case ESP_GATTC_WRITE_DESCR_EVT:
        if (param->write.status == ESP_GATT_OK && rx_write_handle && !uart_ready) {
            uart_ready = true;
            ESP_LOGI(TAG, "UART ready (rx=%d tx=%d)", rx_write_handle, tx_notify_handle);
            // NEVER write a profile on connect -- only ever read what's
            // actually active and display the truth. Writing a "safe
            // default" here used to mean any reconnect (BLE hiccup, or the
            // HUD itself rebooting from a brownout/crash while the VESC
            // keeps running and the rider keeps moving) could silently slam
            // an active rider down to a lower profile with no warning. The
            // VESC never changes its own limits just because the link
            // dropped -- it keeps running whatever it last received
            // indefinitely -- so there's no need to (and real danger in)
            // touching it here. We only ever write when the mode chip is
            // explicitly tapped.
            vesc_request_mcconf_temp();
        }
        break;

    case ESP_GATTC_NOTIFY_EVT:
        if (param->notify.handle == tx_notify_handle) {
            vesc_feed_bytes(param->notify.value, param->notify.value_len);
        }
        break;

    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGW(TAG, "Disconnected, reason=0x%02x", param->disconnect.reason);
        reset_conn_state();
        if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            live_data.ble_connected = false;
            snprintf(live_data.ble_status, sizeof(live_data.ble_status), "Scanning...");
            xSemaphoreGive(data_mutex);
        }
        start_scan();
        break;

    default:
        break;
    }
}

void vesc_ble_init(void)
{
    data_mutex = xSemaphoreCreateMutex();
    if (!data_mutex) { ESP_LOGE(TAG, "Failed to create data_mutex"); return; }

    g_ble_hud_on = settings_get_ble_enabled();

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    esp_ble_gap_register_callback(gap_event_handler);
    esp_ble_gattc_register_callback(gattc_event_handler);
    esp_ble_gattc_app_register(GATTC_APP_ID);
    esp_ble_gatt_set_local_mtu(256);

    xTaskCreate(vesc_poll_task, "VESC_POLL", 4096, NULL, 3, NULL);
}

void vesc_get_data(vesc_data_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (data_mutex == NULL) return;
    if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(5)) == pdTRUE) {
        *out = live_data;
        xSemaphoreGive(data_mutex);
    }
}

bool vesc_ble_enabled(void) { return g_ble_hud_on; }

void vesc_ble_set_enabled(bool enabled)
{
    if (enabled == g_ble_hud_on) return;
    g_ble_hud_on = enabled;
    settings_set_ble_enabled(enabled);

    if (!enabled) {
        g_scan_paused = true;
        if (g_connected) {
            esp_ble_gattc_close(g_gattc_if, g_conn_id);
        }
        esp_ble_gap_stop_scanning();
        if (xSemaphoreTake(data_mutex, pdMS_TO_TICKS(20)) == pdTRUE) {
            live_data.ble_connected = false;
            snprintf(live_data.ble_status, sizeof(live_data.ble_status), "BLE OFF");
            xSemaphoreGive(data_mutex);
        }
        ESP_LOGI(TAG, "BLE disabled by user -- phone app can connect");
    } else {
        g_scan_paused = false;
        start_scan();
        ESP_LOGI(TAG, "BLE re-enabled");
    }
}
