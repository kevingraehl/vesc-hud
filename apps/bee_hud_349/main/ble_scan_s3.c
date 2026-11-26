/*
 * BLE bring-up + scanner for the 3.49" (ESP32-S3 native radio).
 * Copy of P4 Bright HUD/main/ble_scan.c (P4 commit 93e660e) with only ble_init()'s
 * transport changed; implements the shared ble_scan.h. Keep record_device() in step with P4.
 */
#include "ble_scan.h"

#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_bt.h"
#include <inttypes.h>

static const char *TAG = "ble";

static SemaphoreHandle_t s_lock;
static ble_found_t s_found[BLE_SCAN_MAX_DEVICES];
static int  s_count;
static bool s_ready;
static volatile bool s_paused;   /* OTA upload: no scanning, links dropped */
static volatile bool s_scanning;
static uint32_t s_pending_seconds;

static esp_ble_scan_params_t s_scan_params = {
    .scan_type          = BLE_SCAN_TYPE_ACTIVE,   /* active: also get scan-response names */
    .own_addr_type      = BLE_ADDR_TYPE_PUBLIC,
    .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
    .scan_interval      = 0x50,
    .scan_window        = 0x14,   /* 25 % duty: the radio also runs Wi-Fi (60 % starved DHCP on the P4) */
    .scan_duplicate     = BLE_SCAN_DUPLICATE_DISABLE,
};

static void record_device(const esp_ble_gap_cb_param_t *p)
{
    const struct ble_scan_result_evt_param *r = &p->scan_rst;
    uint8_t len = 0;
    uint8_t *n = esp_ble_resolve_adv_data_by_type((uint8_t *)r->ble_adv,
                                                  r->adv_data_len + r->scan_rsp_len,
                                                  ESP_BLE_AD_TYPE_NAME_CMPL, &len);
    if (!n) {
        n = esp_ble_resolve_adv_data_by_type((uint8_t *)r->ble_adv,
                                             r->adv_data_len + r->scan_rsp_len,
                                             ESP_BLE_AD_TYPE_NAME_SHORT, &len);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    int i;
    for (i = 0; i < s_count; i++) {
        if (memcmp(s_found[i].addr, r->bda, 6) == 0) break;
    }
    if (i == s_count) {
        if (s_count == BLE_SCAN_MAX_DEVICES) { xSemaphoreGive(s_lock); return; }
        memset(&s_found[i], 0, sizeof(s_found[i]));
        memcpy(s_found[i].addr, r->bda, 6);
        s_count++;
    }
    s_found[i].rssi = r->rssi;
    s_found[i].addr_type = r->ble_addr_type;
    {   /* EMG service UUID 6e8c0001-b5a3-4f93-a0eb-5a1b0e2d4c10, little-endian in the advert */
        static const uint8_t emg_uuid[16] = { 0x10, 0x4c, 0x2d, 0x0e, 0x1b, 0x5a, 0xeb, 0xa0,
                                              0x93, 0x4f, 0xa3, 0xb5, 0x01, 0x00, 0x8c, 0x6e };
        uint8_t ul = 0;
        uint8_t *u = esp_ble_resolve_adv_data_by_type((uint8_t *)r->ble_adv, r->adv_data_len + r->scan_rsp_len,
                                                      ESP_BLE_AD_TYPE_128SRV_CMPL, &ul);
        if (!u) u = esp_ble_resolve_adv_data_by_type((uint8_t *)r->ble_adv, r->adv_data_len + r->scan_rsp_len,
                                                     ESP_BLE_AD_TYPE_128SRV_PART, &ul);
        for (int k = 0; u && k + 16 <= ul; k += 16)
            if (memcmp(u + k, emg_uuid, 16) == 0) s_found[i].emg = true;
        static const uint8_t torp_uuid[16] = { 0x8c,0x11,0x54,0x2b,0x16,0x24,0xfd,0x9a,0x44,0x49,0x82,0x00,0x01,0x00,0xd4,0xeb };
        for (int k = 0; u && k + 16 <= ul; k += 16)
            if (memcmp(u + k, torp_uuid, 16) == 0) s_found[i].torp = true;
        /* Nordic UART 6e400001-b5a3-f393-e0a9-e50e24dcca9e: stock VESC BLE (VESC Express, NRF modules) */
        static const uint8_t nus_uuid[16] = { 0x9e,0xca,0xdc,0x24,0x0e,0xe5,0xa9,0xe0,0x93,0xf3,0xa3,0xb5,0x01,0x00,0x40,0x6e };
        for (int k = 0; u && k + 16 <= ul; k += 16)
            if (memcmp(u + k, nus_uuid, 16) == 0) s_found[i].nus = true;
    }
    if (n && len) {   /* keep a name once seen; scan responses may omit it */
        size_t c = len < sizeof(s_found[i].name) - 1 ? len : sizeof(s_found[i].name) - 1;
        memcpy(s_found[i].name, n, c);
        s_found[i].name[c] = '\0';
        if (strncmp(s_found[i].name, "BeeLatch", 8) == 0 || strncmp(s_found[i].name, "Bee Charger", 11) == 0 ||
            strncmp(s_found[i].name, "EMG", 3) == 0) s_found[i].emg = true;
    }
    xSemaphoreGive(s_lock);
}

static void gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT:
        esp_ble_gap_start_scanning(s_pending_seconds);
        break;
    case ESP_GAP_BLE_SCAN_START_COMPLETE_EVT:
        if (param->scan_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGE(TAG, "scan start failed: %d", param->scan_start_cmpl.status);
            s_scanning = false;
        } else {
            ESP_LOGI(TAG, "scanning for %" PRIu32 " s", s_pending_seconds);
        }
        break;
    case ESP_GAP_BLE_SCAN_RESULT_EVT:
        if (param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT) {
            record_device(param);
        } else if (param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_CMPL_EVT) {
            ESP_LOGI(TAG, "scan complete, %d devices", s_count);
            s_scanning = false;
        }
        break;
    case ESP_GAP_BLE_SEC_REQ_EVT:                 /* peer (Bee Charger) asks for encryption */
        esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
        break;
    case ESP_GAP_BLE_AUTH_CMPL_EVT:
        ESP_LOGI(TAG, "pairing %s", param->ble_security.auth_cmpl.success ? "OK (bonded)" : "FAILED");
        break;
    case ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT:
        s_scanning = false;
        break;
    default:
        break;
    }
}

esp_err_t ble_init(void)
{
    s_lock = xSemaphoreCreateMutex();

    /* S3: native BLE controller (the P4 version opens esp_hosted HCI to the C6 here). */
    esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t cerr = esp_bt_controller_init(&bt_cfg);
    if (cerr != ESP_OK) { ESP_LOGE(TAG, "controller init: %s", esp_err_to_name(cerr)); return cerr; }
    cerr = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (cerr != ESP_OK) { ESP_LOGE(TAG, "controller enable: %s", esp_err_to_name(cerr)); return cerr; }

    esp_err_t err = esp_bluedroid_init();
    if (err != ESP_OK) { ESP_LOGE(TAG, "bluedroid init: %s", esp_err_to_name(err)); return err; }
    err = esp_bluedroid_enable();
    if (err != ESP_OK) { ESP_LOGE(TAG, "bluedroid enable: %s", esp_err_to_name(err)); return err; }
    /* Keep every link on 1M PHY (from the 1.47 micro chat, 2026-11-16): the S3 controller's
     * LL PHY update right after connecting asserted ("BLE assert llc_llcp.c 489") with the
     * 3Shul VESC's BLE module on IDF v5.5. Bluedroid's 4.2 API has no set-default-PHY call,
     * so send HCI LE Set Default PHY (0x2031) raw: all_phys 0, tx 1M, rx 1M. */
    {
        static const uint8_t cmd[] = { 0x01, 0x31, 0x20, 0x03, 0x00, 0x01, 0x01 };
        for (int i = 0; i < 50 && !esp_vhci_host_check_send_available(); i++) vTaskDelay(pdMS_TO_TICKS(10));
        esp_vhci_host_send_packet((uint8_t *)cmd, sizeof cmd);
        vTaskDelay(pdMS_TO_TICKS(50));
        ESP_LOGI(TAG, "default PHY set to 1M only");
    }
    err = esp_ble_gap_register_callback(gap_cb);
    if (err != ESP_OK) { ESP_LOGE(TAG, "gap register: %s", esp_err_to_name(err)); return err; }

    /* Just Works bonding (no PIN): the Bee Charger's control characteristic
     * needs an encrypted link. */
    esp_ble_auth_req_t auth = ESP_LE_AUTH_BOND;
    esp_ble_io_cap_t io = ESP_IO_CAP_NONE;
    uint8_t ksz = 16, ikey = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK, rkey = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth, 1);
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io, 1);
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &ksz, 1);
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &ikey, 1);
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &rkey, 1);

    s_ready = true;
    ESP_LOGI(TAG, "Bluedroid up (S3 native radio)");
    return ESP_OK;
}

bool ble_ready(void) { return s_ready && !s_paused; }
void ble_pause(bool p) { s_paused = p; if (p) ble_scan_stop(); }
bool ble_scan_running(void) { return s_scanning; }

esp_err_t ble_scan_start(uint32_t seconds)
{
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (s_scanning) return ESP_OK;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_count = 0;
    xSemaphoreGive(s_lock);
    s_pending_seconds = seconds;
    s_scanning = true;
    esp_err_t err = esp_ble_gap_set_scan_params(&s_scan_params);
    if (err != ESP_OK) s_scanning = false;
    return err;
}

static int by_rssi(const void *a, const void *b)
{
    return ((const ble_found_t *)b)->rssi - ((const ble_found_t *)a)->rssi;
}

void ble_scan_stop(void)
{
    if (s_scanning) esp_ble_gap_stop_scanning();
}

int ble_scan_results(ble_found_t *out, int max)
{
    if (!s_lock) return 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int n = s_count < max ? s_count : max;
    memcpy(out, s_found, n * sizeof(ble_found_t));
    xSemaphoreGive(s_lock);
    qsort(out, n, sizeof(ble_found_t), by_rssi);
    return n;
}
