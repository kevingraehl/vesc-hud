/* Fardriver raw-frame tap (debug, 3.49 app only; the shared ble_fardriver.c is untouched).
 * The GATT-client callback is wrapped at link time (-Wl,--wrap=esp_ble_gattc_register_callback),
 * so every notification still goes to the shared hub unchanged; we only copy Fardriver frames
 * (16 bytes, first byte 0xAA) and keep the last frame per address plus E2 history.
 * Read it over Wi-Fi: http://<ip>/fd  (Kevin 2026-11-25: Fardriver speed reads 0). */
#include <stdio.h>
#include <string.h>
#include "esp_gattc_api.h"
#include "esp_timer.h"
#include "remote.h"

static const uint8_t ADDR[55] = {
    0xE2,0xE8,0xEE,0xE4,0x06,0x0C,0x12,0xE2,0xE8,0xEE,0x18,0x1E,0x24,0x2A,
    0xE2,0xE8,0xEE,0x30,0x5D,0x63,0x69,0xE2,0xE8,0xEE,0x7C,0x82,0x88,0x8E,
    0xE2,0xE8,0xEE,0x94,0x9A,0xA0,0xA6,0xE2,0xE8,0xEE,0xAC,0xB2,0xB8,0xBE,
    0xE2,0xE8,0xEE,0xC4,0xCA,0xD0,0xE2,0xE8,0xEE,0xD6,0xDC,0xF4,0xFA
};
static uint8_t  s_last[256][12];
static uint32_t s_cnt[256];
static uint8_t  s_e2[16][13];      /* last 16 E2 frames: id + 12 data bytes */
static int      s_e2_i;
static uint32_t s_frames, s_other;
static int64_t  s_t0;

static esp_gattc_cb_t s_real;
static void tap(const uint8_t *v, int n)
{
    for (int o = 0; o + 16 <= n; o += 16) {
        const uint8_t *k = v + o;
        if (k[0] != 0xAA) { s_other++; continue; }
        int id = k[1] & 0x3F;
        if (id >= 55) { s_other++; continue; }
        uint8_t a = ADDR[id];
        memcpy(s_last[a], k + 2, 12);
        s_cnt[a]++;
        s_frames++;
        if (a == 0xE2) { s_e2[s_e2_i][0] = (uint8_t)id; memcpy(&s_e2[s_e2_i][1], k + 2, 12); s_e2_i = (s_e2_i + 1) & 15; }
    }
    if (n % 16) s_other++;
}
static void my_cb(esp_gattc_cb_event_t e, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p)
{
    if (e == ESP_GATTC_NOTIFY_EVT) tap(p->notify.value, p->notify.value_len);
    hud_remote_gattc_evt(e, gif, p);   /* remote support: BLE feed (history ring + live session) */
    if (s_real) s_real(e, gif, p);
}
esp_err_t __real_esp_ble_gattc_register_callback(esp_gattc_cb_t cb);
esp_err_t __wrap_esp_ble_gattc_register_callback(esp_gattc_cb_t cb)
{
    s_real = cb;
    s_t0 = esp_timer_get_time();
    return __real_esp_ble_gattc_register_callback(my_cb);
}

/* every GATT write the HUD sends (all clients), also wrapped at link time: copy it to remote support */
esp_err_t __real_esp_ble_gattc_write_char(esp_gatt_if_t, uint16_t, uint16_t, uint16_t, uint8_t *, esp_gatt_write_type_t, esp_gatt_auth_req_t);
esp_err_t __wrap_esp_ble_gattc_write_char(esp_gatt_if_t gif, uint16_t conn, uint16_t h, uint16_t n, uint8_t *v,
                                          esp_gatt_write_type_t wt, esp_gatt_auth_req_t auth)
{
    hud_remote_gattc_write(gif, h, v, n, wt == ESP_GATT_WRITE_TYPE_NO_RSP);
    return __real_esp_ble_gattc_write_char(gif, conn, h, n, v, wt, auth);
}

int fd_tap_dump(char *b, int n)
{
    float secs = (esp_timer_get_time() - s_t0) / 1e6f;
    int w = snprintf(b, n, "frames %lu (bad %lu) in %.0f s; E2 %lu = %.1f/s\n\nlast per address (data bytes p0..p11):\n",
                     (unsigned long)s_frames, (unsigned long)s_other, secs, (unsigned long)s_cnt[0xE2],
                     secs > 0 ? s_cnt[0xE2] / secs : 0);
    for (int a = 0; a < 256 && w < n - 80; a++) {
        if (!s_cnt[a]) continue;
        w += snprintf(b + w, n - w, "%02X x%-6lu", a, (unsigned long)s_cnt[a]);
        for (int i = 0; i < 12; i++) w += snprintf(b + w, n - w, " %02X", s_last[a][i]);
        w += snprintf(b + w, n - w, "\n");
    }
    w += snprintf(b + w, n - w, "\nlast E2 frames (id: p0..p11), newest last:\n");
    for (int j = 0; j < 16 && w < n - 60; j++) {
        const uint8_t *f = s_e2[(s_e2_i + j) & 15];
        w += snprintf(b + w, n - w, "id%-2u", f[0]);
        for (int i = 0; i < 12; i++) w += snprintf(b + w, n - w, " %02X", f[1 + i]);
        w += snprintf(b + w, n - w, "\n");
    }
    return w;
}
