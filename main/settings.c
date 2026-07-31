#include "settings.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_log.h"
#include <string.h>

static const char *TAG = "settings";
#define NVS_NS "vesc_hud"

static uint16_t s_wheel_diameter_mm = WHEEL_DIAMETER_MM_DEFAULT;
static float    s_batt_empty_v      = BATT_EMPTY_V_DEFAULT;
static float    s_batt_full_v       = BATT_FULL_V_DEFAULT;
static bool     s_ble_enabled       = true;

void settings_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "No saved settings, using defaults");
        return;
    }

    uint16_t wheel_mm;
    if (nvs_get_u16(h, "wheel_mm", &wheel_mm) == ESP_OK) {
        s_wheel_diameter_mm = wheel_mm;
    }

    uint32_t raw;
    if (nvs_get_u32(h, "batt_empty_v", &raw) == ESP_OK) {
        memcpy(&s_batt_empty_v, &raw, sizeof(raw));
    }
    if (nvs_get_u32(h, "batt_full_v", &raw) == ESP_OK) {
        memcpy(&s_batt_full_v, &raw, sizeof(raw));
    }

    uint8_t ble_on;
    if (nvs_get_u8(h, "ble_on", &ble_on) == ESP_OK) {
        s_ble_enabled = ble_on != 0;
    }

    // Guard against a corrupted/inverted range surviving from a slider that
    // was too imprecise to drag accurately (empty >= full is nonsensical --
    // fall back to defaults rather than serving a broken battery %).
    if (s_batt_full_v <= s_batt_empty_v) {
        ESP_LOGW(TAG, "Bad battery range (%.1f-%.1fV), resetting to defaults", s_batt_empty_v, s_batt_full_v);
        s_batt_empty_v = BATT_EMPTY_V_DEFAULT;
        s_batt_full_v  = BATT_FULL_V_DEFAULT;
    }

    nvs_close(h);
    ESP_LOGI(TAG, "Loaded: wheel=%umm batt=%.1f-%.1fV ble=%d",
             s_wheel_diameter_mm, s_batt_empty_v, s_batt_full_v, s_ble_enabled);
}

uint16_t settings_get_wheel_diameter_mm(void) { return s_wheel_diameter_mm; }

void settings_set_wheel_diameter_mm(uint16_t mm)
{
    if (mm < WHEEL_DIAMETER_MM_MIN) mm = WHEEL_DIAMETER_MM_MIN;
    if (mm > WHEEL_DIAMETER_MM_MAX) mm = WHEEL_DIAMETER_MM_MAX;
    s_wheel_diameter_mm = mm;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u16(h, "wheel_mm", mm);
        nvs_commit(h);
        nvs_close(h);
    }
}

float settings_get_batt_empty_v(void) { return s_batt_empty_v; }
float settings_get_batt_full_v(void)  { return s_batt_full_v; }

void settings_set_batt_range_v(float empty_v, float full_v)
{
    s_batt_empty_v = empty_v;
    s_batt_full_v  = full_v;

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        uint32_t raw;
        memcpy(&raw, &empty_v, sizeof(raw));
        nvs_set_u32(h, "batt_empty_v", raw);
        memcpy(&raw, &full_v, sizeof(raw));
        nvs_set_u32(h, "batt_full_v", raw);
        nvs_commit(h);
        nvs_close(h);
    }
}

bool settings_get_ble_enabled(void) { return s_ble_enabled; }

void settings_set_ble_enabled(bool enabled)
{
    s_ble_enabled = enabled;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "ble_on", enabled ? 1 : 0);
        nvs_commit(h);
        nvs_close(h);
    }
}
