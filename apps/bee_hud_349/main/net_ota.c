#include "esp_sntp.h"
#include <time.h>
#include <stdlib.h>
/*
 * Wi-Fi + OTA over HTTP, 3.49" widescreen (ESP32-S3, native radio).
 * Adapted copy of P4 Bright HUD/main/net_ota.c (P4 commit 93e660e): no chip-rev
 * variants, no Bee Charger link. App-owned glue, not part of the shared protocol layer.
 *
 * Kevin's rule: every dev build joins the bench Wi-Fi and takes updates over
 * the air. Credentials come from Kconfig HUD_WIFI_SSID / HUD_WIFI_PASS
 * (set in sdkconfig.defaults, marked REMOVE BEFORE SHIPPING).
 *
 *   GET  /        status page + upload form
 *   GET  /info    JSON: chip revision, image variant, the image this chip needs
 *   POST /ota     raw firmware .bin body -> next OTA slot -> reboot
 *                 (tools/ota_push.sh <ip> does it from the Mac)
 *
 * A wrong-chip image (rev1 vs rev3) is refused by the image check in
 * esp_ota_end(), so it can't brick the HUD; the running image stays.
 */
#include "net_ota.h"

#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_ota_ops.h"
#include "esp_app_desc.h"
#include "esp_system.h"
#include "sdkconfig.h"
#include "ble_scan.h"
#include "ble_beelatch.h"
#include "ble_ant.h"
#include "ble_vesc.h"
#include "ble_fardriver.h"
#include "ui_ble.h"
#include "ui_pages.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"

static const char *TAG = "net";
static char s_ip[16];
static volatile bool s_up;
static volatile int s_ota_pct = -1;
static volatile bool s_roaming;
static wifi_config_t s_wc;
static volatile int64_t s_assoc_us;     /* associated at, waiting for DHCP; 0 = not waiting */
static esp_netif_t *s_netif;
static bool s_wifi_ok;                  /* driver started */
static volatile bool s_static;          /* using the saved address because DHCP kept failing */
static int s_dhcp_fail;
static volatile bool s_assoc;
/* Last good DHCP lease for the saved network. After 2 DHCP failures in a row the
 * HUD reuses it as a fixed address so OTA keeps working (2026-11-11: the router
 * stopped answering DHCP on every try). */
static esp_netif_ip_info_t s_lease;
static char s_lease_ssid[33];

#define SCAN_MAX 20
static net_ap_t s_aps[SCAN_MAX];
static int s_n_aps;
static volatile bool s_scanning;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

const char *net_ip(void) { return s_up ? s_ip : ""; }
const char *net_ssid(void) { return (const char *)s_wc.sta.ssid; }
bool net_fixed_ip(void) { return s_up && s_static; }
bool net_scanning(void) { return s_scanning; }
int net_rssi(void)
{
    wifi_ap_record_t ap;
    return (s_assoc && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
}
const char *net_status(void)
{
    if (!s_wifi_ok) return "Wi-Fi off";
    if (!s_wc.sta.ssid[0]) return "no network set";
    if (s_up) return s_static ? "connected (saved address)" : "connected";
    if (s_assoc) return "joined, waiting for an address";
    return "searching";
}

static void creds_save(void)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_str(h, "ssid", (const char *)s_wc.sta.ssid);
    nvs_set_str(h, "pass", (const char *)s_wc.sta.password);
    nvs_commit(h);
    nvs_close(h);
}

static bool creds_load(void)
{
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READONLY, &h) != ESP_OK) return false;
    size_t n = sizeof s_wc.sta.ssid, m = sizeof s_wc.sta.password, k = sizeof s_lease;
    bool ok = nvs_get_str(h, "ssid", (char *)s_wc.sta.ssid, &n) == ESP_OK && s_wc.sta.ssid[0];
    if (ok) nvs_get_str(h, "pass", (char *)s_wc.sta.password, &m);
    if (nvs_get_blob(h, "lease", &s_lease, &k) != ESP_OK) memset(&s_lease, 0, sizeof s_lease);
    n = sizeof s_lease_ssid;
    if (nvs_get_str(h, "lease_ssid", s_lease_ssid, &n) != ESP_OK) s_lease_ssid[0] = 0;
    nvs_close(h);
    return ok;
}

static void lease_save(const esp_netif_ip_info_t *ip)
{
    if (!memcmp(ip, &s_lease, sizeof s_lease) && !strcmp(s_lease_ssid, (char *)s_wc.sta.ssid)) return;
    s_lease = *ip;
    snprintf(s_lease_ssid, sizeof s_lease_ssid, "%s", (char *)s_wc.sta.ssid);
    nvs_handle_t h;
    if (nvs_open("wifi", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "lease", &s_lease, sizeof s_lease);
    nvs_set_str(h, "lease_ssid", s_lease_ssid);
    nvs_commit(h);
    nvs_close(h);
}

static void use_dhcp(void)
{
    if (!s_static) return;
    s_static = false;
    esp_netif_dhcpc_start(s_netif);
}

static void use_saved_address(void)
{
    if (!s_lease.ip.addr || strcmp(s_lease_ssid, (char *)s_wc.sta.ssid)) return;
    esp_netif_dhcpc_stop(s_netif);
    esp_netif_set_ip_info(s_netif, &s_lease);
    s_static = true;
    snprintf(s_ip, sizeof s_ip, IPSTR, IP2STR(&s_lease.ip));
    s_up = true;
    s_assoc_us = 0;
    ESP_LOGW(TAG, "DHCP failed twice: using the saved address %s (OTA: tools/ota_push.sh %s)", s_ip, s_ip);
}

void net_scan(void)
{
    if (!s_wifi_ok || s_scanning || s_roaming || s_ota_pct >= 0) return;
    wifi_scan_config_t sc = { .show_hidden = false };
    if (esp_wifi_scan_start(&sc, false) == ESP_OK) s_scanning = true;
}

int net_scan_results(net_ap_t *out, int max)
{
    portENTER_CRITICAL(&s_mux);
    int n = s_n_aps < max ? s_n_aps : max;
    memcpy(out, s_aps, n * sizeof *out);
    portEXIT_CRITICAL(&s_mux);
    return n;
}

/* Runs in the small sys_evt task: keep buffers off the stack and out of on_event's frame. */
static __attribute__((noinline)) void scan_done(void)
{
    uint16_t n = 30;
    static wifi_ap_record_t r[30];
    if (esp_wifi_scan_get_ap_records(&n, r) != ESP_OK) n = 0;
    static net_ap_t tmp[SCAN_MAX];
    int k = 0;
    for (int i = 0; i < n; i++) {           /* records come strongest first; keep one row per name */
        if (!r[i].ssid[0]) continue;
        bool dup = false;
        for (int j = 0; j < k && !dup; j++) dup = !strcmp(tmp[j].ssid, (char *)r[i].ssid);
        if (dup || k >= SCAN_MAX) continue;
        snprintf(tmp[k].ssid, sizeof tmp[k].ssid, "%s", (char *)r[i].ssid);
        tmp[k].rssi = r[i].rssi;
        tmp[k].open = r[i].authmode == WIFI_AUTH_OPEN;
        k++;
    }
    portENTER_CRITICAL(&s_mux);
    memcpy(s_aps, tmp, k * sizeof *tmp);
    s_n_aps = k;
    portEXIT_CRITICAL(&s_mux);
    s_scanning = false;
}

void net_join(const char *ssid, const char *pass)
{
    if (!s_wifi_ok || !ssid || !ssid[0]) return;
    memset(s_wc.sta.ssid, 0, sizeof s_wc.sta.ssid);
    memset(s_wc.sta.password, 0, sizeof s_wc.sta.password);
    strncpy((char *)s_wc.sta.ssid, ssid, sizeof s_wc.sta.ssid - 1);
    strncpy((char *)s_wc.sta.password, pass ? pass : "", sizeof s_wc.sta.password - 1);
    creds_save();
    use_dhcp();
    s_dhcp_fail = 0;
    ESP_LOGI(TAG, "joining Wi-Fi \"%s\" (saved)", ssid);
    s_up = false;
    esp_wifi_disconnect();                  /* the DISCONNECTED handler reconnects with the new config */
    esp_wifi_set_config(WIFI_IF_STA, &s_wc);
    esp_wifi_connect();
}
bool net_up(void) { return s_up; }
int net_ota_progress(void) { return s_ota_pct; }

static void on_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_wc.sta.ssid[0]) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        if (s_scanning) scan_done();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        s_assoc = true;
        if (s_static) { s_up = true; s_assoc_us = 0; ESP_LOGI(TAG, "joined, using the saved address %s", s_ip); return; }
        s_assoc_us = esp_timer_get_time();
        ESP_LOGI(TAG, "associated, waiting for an IP address (internal free %u, DMA free %u, largest DMA %u)",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DMA));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_up = false;
        s_assoc = false;
        s_assoc_us = 0;
        ESP_LOGI(TAG, "disconnected (reason %d)", ((wifi_event_sta_disconnected_t *)data)->reason);
        if (s_roaming) return;          /* the roam task reconnects itself */
        if (!s_wc.sta.ssid[0]) return;
        vTaskDelay(pdMS_TO_TICKS(2000));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        snprintf(s_ip, sizeof s_ip, IPSTR, IP2STR(&e->ip_info.ip));
        s_up = true;
        s_dhcp_fail = 0;
        if (!s_static) lease_save(&e->ip_info);
        s_assoc_us = 0;
        wifi_ap_record_t ap;
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
            ESP_LOGI(TAG, "joined \"%s\" AP %02x:%02x:%02x:%02x:%02x:%02x ch %d, %d dBm", (char *)ap.ssid,
                     ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4], ap.bssid[5], ap.primary, ap.rssi);
        ESP_LOGI(TAG, "Wi-Fi up: http://%s/  (OTA: tools/ota_push.sh %s)", s_ip, s_ip);
        {   /* clock for ride-log start times (Pacific time); only a time request to pool.ntp.org */
            static bool sntp_on;
            if (!sntp_on) {
                sntp_on = true;
                setenv("TZ", "PST8PDT,M3.2.0,M11.1.0", 1); tzset();
                esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
                esp_sntp_setservername(0, "pool.ntp.org");
                esp_sntp_init();
            }
        }
    }
}

/* ---------------------------------------------------------------- HTTP */
static esp_err_t h_root(httpd_req_t *r)
{
    const esp_app_desc_t *d = esp_app_get_description();
    char b[1400];
    snprintf(b, sizeof b,
        "<!doctype html><meta name=viewport content='width=device-width'><title>BeeDash HUD Wide</title>"
        "<body style='font-family:sans-serif;background:#05080d;color:#eee;padding:16px'>"
        "<h2 style='color:#ffd400'>BeeDash HUD Wide (3.49\")</h2>"
        "<p>ESP32-S3, Waveshare ESP32-S3-Touch-LCD-3.49<br>Firmware %s (%s %s)</p>"
        "<form method=POST action=/ota enctype=application/octet-stream onsubmit=\"event.preventDefault();"
        "var f=this.querySelector('input').files[0];if(!f)return;var x=new XMLHttpRequest();x.open('POST','/ota');"
        "x.upload.onprogress=function(e){document.getElementById('p').textContent=Math.round(e.loaded*100/e.total)+'%%'};"
        "x.onload=function(){document.getElementById('p').textContent=x.responseText};x.send(f)\">"
        "<input type=file accept=.bin> <button>Update</button> <span id=p></span></form>"
        "<p style='color:#888'>Dev build: bench Wi-Fi + OTA. Remove before shipping.</p>",
        d->version, d->date, d->time);
    httpd_resp_set_type(r, "text/html");
    return httpd_resp_sendstr(r, b);
}

/* Dev: GET /ble = scan list + client states; GET /ble?c=<exact name> = connect it (like a tap). */
int fd_tap_dump(char *b, int n);
/* /rides: the ride log as a table (or ?csv=1 to download). Kevin 2026-11-25. */
#undef stats_init   /* lwIP defines a stats_init() macro */
#include "stats.h"
static esp_err_t h_rides(httpd_req_t *r)
{
    static hud_ride_t rd[32];
    int n = stats_rides(rd, 32);
    char q[32] = "", v[4] = "";
    bool csv = httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "csv", v, sizeof v) == ESP_OK;
    char line[256];
    if (csv) {
        httpd_resp_set_type(r, "text/csv");
        httpd_resp_set_hdr(r, "Content-Disposition", "attachment; filename=\"beedash_rides.csv\"");
        httpd_resp_sendstr_chunk(r, "start,moving_min,miles,top_mph,avg_mph,wh,wh_per_mile,peak_kw,peak_motor_c,peak_esc_c,min_volts\n");
    } else {
        httpd_resp_set_type(r, "text/html");
        httpd_resp_sendstr_chunk(r, "<!doctype html><meta name=viewport content='width=device-width'><title>BeeDash rides</title>"
            "<style>body{font-family:sans-serif;background:#050708;color:#f7f9fa;margin:16px}table{border-collapse:collapse;width:100%}"
            "td,th{padding:6px 8px;border-bottom:1px solid #263943;text-align:right}th{color:#9baab5;font-weight:500}td:first-child,th:first-child{text-align:left}"
            "a{color:#28a8ff}</style><h2>BeeDash HUD Wide: rides</h2><p><a href='/rides?csv=1'>Download CSV</a></p>"
            "<table><tr><th>Start</th><th>Moving</th><th>Miles</th><th>Top mph</th><th>Avg mph</th><th>Wh</th><th>Wh/mi</th><th>Peak kW</th><th>Motor &deg;C</th><th>ESC &deg;C</th><th>Min V</th></tr>");
    }
    for (int i = 0; i < n; i++) {
        hud_ride_t *x = &rd[i];
        char when[24] = "?";
        if (x->epoch) { time_t t = x->epoch; struct tm tm; localtime_r(&t, &tm); strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm); }
        else snprintf(when, sizeof when, i == 0 && stats_ride_active() ? "riding now" : "clock unknown");
        if (csv) snprintf(line, sizeof line, "%s,%.1f,%.2f,%.0f,%.1f,%.0f,%.0f,%.1f,%.0f,%.0f,%.1f\n", when, x->seconds / 60.0f, x->miles, x->top_mph, x->avg_mph,
                          x->wh, x->whpm, x->peak_kw, x->peak_mot_c, x->peak_esc_c, x->min_v);
        else snprintf(line, sizeof line, "<tr><td>%s</td><td>%lu:%02lu</td><td>%.2f</td><td>%.0f</td><td>%.1f</td><td>%.0f</td><td>%.0f</td><td>%.1f</td><td>%.0f</td><td>%.0f</td><td>%.1f</td></tr>",
                      when, (unsigned long)(x->seconds / 60), (unsigned long)(x->seconds % 60), x->miles, x->top_mph, x->avg_mph, x->wh, x->whpm, x->peak_kw, x->peak_mot_c, x->peak_esc_c, x->min_v);
        httpd_resp_sendstr_chunk(r, line);
    }
    if (!csv) httpd_resp_sendstr_chunk(r, n ? "</table>" : "</table><p>No rides yet. A ride is saved after you stop for 2 minutes.</p>");
    return httpd_resp_sendstr_chunk(r, NULL);
}
int log_ring_dump(char *out, int n);
/* /scr: screenshot of what the panel shows (last LVGL frame) as a 24-bit BMP */
extern const uint16_t *g_last_frame;
static esp_err_t h_scr(httpd_req_t *r)
{
    const int W = 640, H = 172, row = W * 3;
    extern volatile bool g_snap_req, g_snap_done;
    g_snap_done = false; g_snap_req = true;
    for (int i = 0; i < 50 && !g_snap_done; i++) vTaskDelay(pdMS_TO_TICKS(20));
    if (!g_last_frame) return httpd_resp_sendstr(r, "no frame yet");
    uint8_t hdr[54] = { 'B', 'M' };
    uint32_t sz = 54 + row * H;
    #define P32(o, v) do { hdr[o] = (v) & 0xff; hdr[o + 1] = ((v) >> 8) & 0xff; hdr[o + 2] = ((v) >> 16) & 0xff; hdr[o + 3] = ((v) >> 24) & 0xff; } while (0)
    P32(2, sz); P32(10, 54); P32(14, 40); P32(18, W); P32(22, (uint32_t)(-H)); hdr[26] = 1; hdr[28] = 24;
    #undef P32
    httpd_resp_set_type(r, "image/bmp");
    httpd_resp_send_chunk(r, (const char *)hdr, sizeof hdr);
    uint8_t *line = heap_caps_malloc(row, MALLOC_CAP_SPIRAM);
    if (!line) return httpd_resp_send_chunk(r, NULL, 0);
    for (int y = 0; y < H; y++) {
        const uint16_t *s = g_last_frame + y * W;
        for (int x = 0; x < W; x++) {
            uint16_t v = s[x]; v = (uint16_t)((v >> 8) | (v << 8));   /* LV_COLOR_16_SWAP */
            line[x * 3 + 2] = ((v >> 11) & 0x1f) << 3;
            line[x * 3 + 1] = ((v >> 5) & 0x3f) << 2;
            line[x * 3 + 0] = (v & 0x1f) << 3;
        }
        httpd_resp_send_chunk(r, (const char *)line, row);
    }
    free(line);
    return httpd_resp_send_chunk(r, NULL, 0);
}
static esp_err_t h_log(httpd_req_t *r)
{
    char *b = heap_caps_malloc(8300, MALLOC_CAP_SPIRAM);
    if (!b) return httpd_resp_sendstr(r, "no memory");
    log_ring_dump(b, 8300);
    httpd_resp_set_type(r, "text/plain");
    esp_err_t e = httpd_resp_sendstr(r, b);
    free(b);
    return e;
}
static esp_err_t h_fd(httpd_req_t *r)
{
    static char b[3000];
    fd_tap_dump(b, sizeof b);
    httpd_resp_set_type(r, "text/plain");
    return httpd_resp_sendstr(r, b);
}
static esp_err_t h_ble(httpd_req_t *r)
{
    static char b[2600];
    char q[80] = "", name[48] = "";
    int w = 0;
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "c", name, sizeof name) == ESP_OK) {
        for (char *p = name; *p; p++) if (*p == '+') *p = ' ';
        w = snprintf(b, sizeof b, "connect %s: %s\n\n", name, ui_ble_remote_connect(name));
    }
    char lv[4];   /* remote test: ?layout=0..3, ?day=0/1 (same as tapping SETUP) */
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "layout", lv, sizeof lv) == ESP_OK) {
        settings()->layout = (uint8_t)((lv[0] - '0') & 3); settings_save();
        w += snprintf(b + w, sizeof b - w, "layout %c\n\n", 'A' + settings()->layout);
    }
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "day", lv, sizeof lv) == ESP_OK) {
        settings()->day = lv[0] == '1'; settings_save();
        w += snprintf(b + w, sizeof b - w, "day %d\n\n", settings()->day);
    }
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "bright", lv, sizeof lv) == ESP_OK) {
        int v = atoi(lv); settings()->bright = (uint8_t)(v < HUD_BRIGHT_MIN ? HUD_BRIGHT_MIN : v > 100 ? 100 : v); settings_save(); hud_apply_bright();
    }
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "flip", lv, sizeof lv) == ESP_OK) {
        settings()->flip = lv[0] == '1'; settings_save();
    }
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "page", lv, sizeof lv) == ESP_OK)
        ui_pages_remote_go(atoi(lv));   /* remote audit: show page N (0 = RIDE) */
    w += snprintf(b + w, sizeof b - w, "bright %d%%  layout %c  day %d  flip %d\n", settings()->bright, 'A' + (settings()->layout & 3), settings()->day, settings()->flip);
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "kmh", lv, sizeof lv) == ESP_OK) {
        settings()->kmh = lv[0] == '1'; settings_save();
    }
    char av[4];
    if (httpd_req_get_url_query_str(r, q, sizeof q) == ESP_OK && httpd_query_key_value(q, "auto", av, sizeof av) == ESP_OK) {
        settings()->auto_on = av[0] == '1'; settings_save(); hud_apply_modes(false);
        w += snprintf(b + w, sizeof b - w, "auto-connect %s\n\n", settings()->auto_on ? "ON" : "OFF");
    }
    ui_ble_remote_list(b + w, sizeof b - w);
    httpd_resp_set_type(r, "text/plain");
    return httpd_resp_sendstr(r, b);
}

static esp_err_t h_info(httpd_req_t *r)
{
    const esp_app_desc_t *d = esp_app_get_description();
    char b[256];
    snprintf(b, sizeof b, "{\"board\":\"waveshare-s3-349\",\"version\":\"%s\",\"built\":\"%s %s\"}",
             d->version, d->date, d->time);
    httpd_resp_set_type(r, "application/json");
    return httpd_resp_sendstr(r, b);
}

/* DHCP watchdog: on some boots the HUD associated but never got an IP
 * (2026-11-11). If 15 s pass with no address, drop the link and rejoin. */
static void dhcp_watch_task(void *arg)
{
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(2000));
        int64_t a = s_assoc_us;
        if (a && !s_up && esp_timer_get_time() - a > 15000000) {
            s_assoc_us = 0;
            if (++s_dhcp_fail >= 2 && s_lease.ip.addr && !strcmp(s_lease_ssid, (char *)s_wc.sta.ssid)) {
                use_saved_address();
                continue;
            }
            ESP_LOGW(TAG, "no IP 15 s after joining: reconnecting (%d)", s_dhcp_fail);
            esp_wifi_disconnect();      /* the DISCONNECTED handler reconnects */
        }
    }
}

/* Roam (Kevin 2026-11-11, recipe from the BeeLatch v1 chat): stay on the
 * strongest node of our SSID, e.g. after the bike is moved. Every 30 s: if the
 * link is weak (< -67 dBm, at most every 2 min) or 10 min have passed under
 * -55 dBm, scan our SSID; move only to a BSSID at least 8 dB stronger. The pin
 * is cleared afterwards so a later reconnect again picks the best by signal. */
static void roam_task(void *arg)
{
    int64_t last_scan = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        if (!s_up || s_ota_pct >= 0 || s_scanning) continue;
        wifi_ap_record_t cur;
        if (esp_wifi_sta_get_ap_info(&cur) != ESP_OK) continue;
        int64_t now = esp_timer_get_time() / 1000000;
        bool weak = cur.rssi < -67 && now - last_scan >= 120;
        bool periodic = cur.rssi < -55 && now - last_scan >= 600;
        if (!weak && !periodic) continue;
        last_scan = now;
        wifi_scan_config_t sc = { .ssid = s_wc.sta.ssid, .show_hidden = false };
        if (esp_wifi_scan_start(&sc, true) != ESP_OK) continue;
        uint16_t n = 12;
        wifi_ap_record_t aps[12];
        if (esp_wifi_scan_get_ap_records(&n, aps) != ESP_OK) continue;
        int best = -1;
        for (int i = 0; i < n; i++)
            if (memcmp(aps[i].bssid, cur.bssid, 6) != 0 && aps[i].rssi >= cur.rssi + 8 && (best < 0 || aps[i].rssi > aps[best].rssi)) best = i;
        if (best < 0) continue;
        ESP_LOGI(TAG, "roam: %d dBm -> %d dBm (ch %d)", cur.rssi, aps[best].rssi, aps[best].primary);
        s_roaming = true;
        wifi_config_t pin = s_wc;
        pin.sta.bssid_set = true;
        memcpy(pin.sta.bssid, aps[best].bssid, 6);
        pin.sta.channel = aps[best].primary;
        esp_wifi_disconnect();
        esp_wifi_set_config(WIFI_IF_STA, &pin);
        esp_wifi_connect();
        for (int w = 0; w < 40 && !s_up; w++) vTaskDelay(pdMS_TO_TICKS(500));
        esp_wifi_set_config(WIFI_IF_STA, &s_wc);   /* clear the pin */
        s_roaming = false;
        if (!s_up) { ESP_LOGW(TAG, "roam failed, reconnecting normally"); esp_wifi_connect(); }
    }
}

static void reboot_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
}

static esp_err_t h_ota(httpd_req_t *r)
{
    const esp_partition_t *dst = esp_ota_get_next_update_partition(NULL);
    if (!dst) return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "no OTA slot");
    esp_ota_handle_t h;
    if (esp_ota_begin(dst, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK)
        return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "ota begin failed");
    ESP_LOGI(TAG, "OTA: receiving %d bytes into %s (internal free %u, DMA free %u)", r->content_len, dst->label,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_free_size(MALLOC_CAP_DMA));
    esp_wifi_set_ps(WIFI_PS_NONE);       /* power save adds ~100 ms per TCP window */
    /* Bluetooth shares the radio with Wi-Fi: stop it for the upload (uploads died with
     * BeeLatch + ANT links up). Restored by the reboot, or below on failure. */
    ble_pause(true);
    beelatch_disconnect();
    ant_disconnect();
    vesc_disconnect();
    fardriver_disconnect();
    vTaskDelay(pdMS_TO_TICKS(300));
    static char buf[8192];
    int left = r->content_len, got = 0;
    s_ota_pct = 0;
    while (left > 0) {
        int n = httpd_req_recv(r, buf, left < (int)sizeof buf ? left : (int)sizeof buf);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) continue;
        if (n <= 0) { esp_ota_abort(h); s_ota_pct = -1; ble_pause(false); return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "receive failed"); }
        if (esp_ota_write(h, buf, n) != ESP_OK) { esp_ota_abort(h); s_ota_pct = -1; ble_pause(false); return httpd_resp_send_err(r, HTTPD_500_INTERNAL_SERVER_ERROR, "write failed"); }
        left -= n;
        got += n;
        s_ota_pct = (int)((int64_t)got * 100 / r->content_len);
    }
    esp_err_t e = esp_ota_end(h);
    esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    if (e != ESP_OK) {
        s_ota_pct = -1;
        ble_pause(false);
        ESP_LOGW(TAG, "OTA: image rejected: %s", esp_err_to_name(e));
        return httpd_resp_send_err(r, HTTPD_400_BAD_REQUEST, "image rejected (corrupt or not an ESP32-S3 image)");
    }
    esp_ota_set_boot_partition(dst);
    ESP_LOGI(TAG, "OTA: done, rebooting into %s", dst->label);
    httpd_resp_sendstr(r, "OK - rebooting into the new firmware");
    xTaskCreate(reboot_task, "rb", 4096, NULL, 5, NULL);   /* 2 KB overflowed in esp_restart */
    return ESP_OK;
}

void net_start(void)
{
    esp_netif_init();
    esp_event_loop_create_default();
    s_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) { ESP_LOGE(TAG, "Wi-Fi init failed"); return; }
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_event, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_event, NULL);
    memset(&s_wc, 0, sizeof s_wc);
    if (!creds_load()) {                                 /* nothing saved: bench Kconfig network */
        memset(&s_wc, 0, sizeof s_wc);
        strncpy((char *)s_wc.sta.ssid, CONFIG_HUD_WIFI_SSID, sizeof s_wc.sta.ssid - 1);
        strncpy((char *)s_wc.sta.password, CONFIG_HUD_WIFI_PASS, sizeof s_wc.sta.password - 1);
    }
    /* Bench seed: no lease saved yet -> fixed fallback address on the bench network (/24, gateway .1). */
    if (!s_lease.ip.addr && CONFIG_HUD_WIFI_FALLBACK_IP[0] && CONFIG_HUD_WIFI_SSID[0]) {
        s_lease.ip.addr = esp_ip4addr_aton(CONFIG_HUD_WIFI_FALLBACK_IP);
        s_lease.netmask.addr = esp_ip4addr_aton("255.255.255.0");
        s_lease.gw.addr = (s_lease.ip.addr & 0x00FFFFFF) | 0x01000000;
        snprintf(s_lease_ssid, sizeof s_lease_ssid, "%s", CONFIG_HUD_WIFI_SSID);
    }
    s_wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;      /* join the STRONGEST node, not the first */
    s_wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &s_wc);
    esp_wifi_start();
    s_wifi_ok = true;
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);  /* more reliable on weak links */
    xTaskCreate(roam_task, "roam", 4096, NULL, 2, NULL);
    xTaskCreate(dhcp_watch_task, "dhcpw", 3072, NULL, 2, NULL);
    if (s_wc.sta.ssid[0]) ESP_LOGI(TAG, "joining Wi-Fi \"%s\"", (char *)s_wc.sta.ssid);
    else ESP_LOGI(TAG, "no Wi-Fi network set: use CONNECTIONS > WI-FI SETUP");

    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.max_uri_handlers = 12;
    hc.stack_size = 8192;
    hc.max_open_sockets = 4;
    hc.recv_wait_timeout = 15;
    httpd_handle_t srv;
    if (httpd_start(&srv, &hc) == ESP_OK) {
        httpd_uri_t u1 = { .uri = "/", .method = HTTP_GET, .handler = h_root };
        httpd_uri_t u2 = { .uri = "/info", .method = HTTP_GET, .handler = h_info };
        httpd_uri_t u3 = { .uri = "/ota", .method = HTTP_POST, .handler = h_ota };
        httpd_register_uri_handler(srv, &u1);
        httpd_register_uri_handler(srv, &u2);
        httpd_register_uri_handler(srv, &u3);
        httpd_uri_t u4 = { .uri = "/ble", .method = HTTP_GET, .handler = h_ble };
        httpd_register_uri_handler(srv, &u4);
        httpd_uri_t u5 = { .uri = "/fd", .method = HTTP_GET, .handler = h_fd };
        httpd_register_uri_handler(srv, &u5);
        httpd_uri_t u6 = { .uri = "/log", .method = HTTP_GET, .handler = h_log };
        httpd_register_uri_handler(srv, &u6);
        httpd_uri_t u7 = { .uri = "/scr", .method = HTTP_GET, .handler = h_scr };
        httpd_register_uri_handler(srv, &u7);
        httpd_uri_t u8 = { .uri = "/rides", .method = HTTP_GET, .handler = h_rides };
        httpd_register_uri_handler(srv, &u8);
    }
}
