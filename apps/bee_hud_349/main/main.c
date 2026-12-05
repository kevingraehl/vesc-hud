/*===========================================================================
  main.c -- BeeDash HUD 3.49" widescreen (Waveshare ESP32-S3-Touch-LCD-3.49)

  Display bring-up (AXS15231B QSPI + LVGL 8 + touch) carried over from
  vesc-hud/apps/waveshare_349 (known-good on this board). Controllers come
  from the shared protocol layer (components/bee_proto = P4 Bright HUD
  modules): Fardriver, VESC/TORP, BeeLatch (SURRON), ANT BMS. All read-only.
  Dev builds join the bench Wi-Fi and take OTA at http://<ip>/.
===========================================================================*/

#include <string.h>
#include <math.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_app_desc.h"
#include "esp_mac.h"   /* boot board ID */
#include "nvs_flash.h"

#include "lvgl.h"
#include "esp_lcd_axs15231b.h"

#include "user_config.h"
#include "i2c_bsp.h"
#include "lcd_bl_pwm_bsp.h"
#include "stats.h"
#include "remote.h"
#include "settings.h"
#include "telemetry.h"
#include "ble_scan.h"
#include "ble_beelatch.h"
#include "ble_ant.h"
#include "ble_vesc.h"
#include "ble_fardriver.h"
#include "net_ota.h"
#include "ui_ride.h"
#include "ui_setup.h"
#include "ui_ble.h"
#include "ui_pages.h"
#include "ui_common.h"

uint32_t g_ui_guard_until;

static const char *TAG = "hud349";

#define LVGL_TICK_PERIOD_MS      5

static SemaphoreHandle_t lvgl_flush_semap;
static SemaphoreHandle_t lvgl_mux;
static uint16_t         *lvgl_dma_buf = NULL;
static uint16_t         *rotat_ptr    = NULL;

static const axs15231b_lcd_init_cmd_t lcd_init_cmds[] = {
    {0x11, (uint8_t[]){0x00}, 0, 100},
    {0x29, (uint8_t[]){0x00}, 0, 100},
};

static bool notify_lvgl_flush_ready(esp_lcd_panel_io_handle_t panel_io,
                                     esp_lcd_panel_io_event_data_t *edata,
                                     void *user_ctx)
{
    BaseType_t task_woken;
    xSemaphoreGiveFromISR(lvgl_flush_semap, &task_woken);
    return false;
}

static void increase_lvgl_tick(void *arg)
{
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

const uint16_t *g_last_frame;   /* snapshot for /scr */
volatile bool g_snap_req, g_snap_done;
static uint16_t *s_snap;
static uint16_t *g_day_lut;   /* RGB565 (byte-swapped) -> same hue, lightness inverted */
static void day_lut_init(void)
{
    g_day_lut = heap_caps_malloc(65536 * 2, MALLOC_CAP_SPIRAM);
    if (!g_day_lut) return;
    for (uint32_t i = 0; i < 65536; i++) {
        uint16_t v = (uint16_t)((i >> 8) | (i << 8));
        float r = ((v >> 11) & 31) / 31.0f, g = ((v >> 5) & 63) / 63.0f, b = (v & 31) / 31.0f;
        float mx = fmaxf(r, fmaxf(g, b)), mn = fminf(r, fminf(g, b)), l = (mx + mn) / 2, d = mx - mn;
        float nl = 1.0f - l, s = 0, h = 0;
        if (d > 1e-4f) {
            s = d / (1.0f - fabsf(2 * l - 1));
            if (mx == r) h = fmodf((g - b) / d, 6.0f); else if (mx == g) h = (b - r) / d + 2; else h = (r - g) / d + 4;
            h *= 60; if (h < 0) h += 360;
        }
        float c = (1.0f - fabsf(2 * nl - 1)) * s, x = c * (1 - fabsf(fmodf(h / 60.0f, 2) - 1)), m = nl - c / 2;
        float rr, gg, bb;
        if (h < 60) { rr = c; gg = x; bb = 0; } else if (h < 120) { rr = x; gg = c; bb = 0; } else if (h < 180) { rr = 0; gg = c; bb = x; }
        else if (h < 240) { rr = 0; gg = x; bb = c; } else if (h < 300) { rr = x; gg = 0; bb = c; } else { rr = c; gg = 0; bb = x; }
        uint16_t o = (uint16_t)(((int)lroundf((rr + m) * 31) << 11) | ((int)lroundf((gg + m) * 63) << 5) | (int)lroundf((bb + m) * 31));
        g_day_lut[i] = (uint16_t)((o >> 8) | (o << 8));
    }
}   /* last full frame (640x172 RGB565, byte-swapped), for /scr */
static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map)
{
    uint32_t index = 0;
    uint16_t *data_ptr = (uint16_t *)color_map;
    /* DAY on pages other than RIDE (which has its own tuned day colours): flip lightness,
     * keep the hue, through a 64K lookup table, so red stays red and black becomes white. */
    const uint16_t *lut = (settings()->day && lv_scr_act() == ui_ble_screen()) ? g_day_lut : NULL;   /* DEVICES only; other pages have real day colours */
    if (lut) {
        uint16_t *px = (uint16_t *)color_map;
        for (int k = 0; k < EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES; k++) px[k] = lut[px[k]];
    }
    if (g_snap_req) {   /* /scr: copy this finished frame (reading the live buffers tore) */
        if (!s_snap) s_snap = heap_caps_malloc(EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES * 2, MALLOC_CAP_SPIRAM);
        if (s_snap) { memcpy(s_snap, color_map, EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES * 2); g_last_frame = s_snap; }
        g_snap_req = false; g_snap_done = true;
    }
    if (settings()->flip) {   /* SETUP "SCREEN 180": same rotation, turned upside down */
        for (uint16_t j = 0; j < EXAMPLE_LCD_H_RES; j++)
            for (uint16_t i = 0; i < EXAMPLE_LCD_V_RES; i++)
                rotat_ptr[index++] = data_ptr[EXAMPLE_LCD_H_RES * i + (EXAMPLE_LCD_H_RES - 1 - j)];
    } else {
        for (uint16_t j = 0; j < EXAMPLE_LCD_H_RES; j++)
            for (uint16_t i = 0; i < EXAMPLE_LCD_V_RES; i++)
                rotat_ptr[index++] = data_ptr[EXAMPLE_LCD_H_RES * (EXAMPLE_LCD_V_RES - i - 1) + j];
    }

    esp_lcd_panel_handle_t panel_handle = (esp_lcd_panel_handle_t)drv->user_data;
    const int flush_count = (LVGL_SPIRAM_BUFF_LEN / LVGL_DMA_BUFF_LEN);
    const int offgap      = (LCD_NOROT_VRES / flush_count);
    const int dmalen      = (LVGL_DMA_BUFF_LEN / 2);
    int offsetx1 = 0, offsety1 = 0;
    int offsetx2 = LCD_NOROT_HRES, offsety2 = offgap;

    uint16_t *map = rotat_ptr;

    xSemaphoreGive(lvgl_flush_semap);
    for (int i = 0; i < flush_count; i++) {
        xSemaphoreTake(lvgl_flush_semap, portMAX_DELAY);
        memcpy(lvgl_dma_buf, map, LVGL_DMA_BUFF_LEN);
        esp_lcd_panel_draw_bitmap(panel_handle, offsetx1, offsety1, offsetx2, offsety2, lvgl_dma_buf);
        offsety1 += offgap;
        offsety2 += offgap;
        map += dmalen;
    }
    xSemaphoreTake(lvgl_flush_semap, portMAX_DELAY);
    lv_disp_flush_ready(drv);
}

static esp_lcd_panel_handle_t panel_init(void)
{
    gpio_config_t gpio_conf = {
        .intr_type    = GPIO_INTR_DISABLE,
        .mode         = GPIO_MODE_OUTPUT,
        .pin_bit_mask = ((uint64_t)0x01 << EXAMPLE_PIN_NUM_LCD_RST),
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en   = GPIO_PULLUP_ENABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&gpio_conf));

    spi_bus_config_t buscfg = {
        .data0_io_num    = EXAMPLE_PIN_NUM_LCD_DATA0,
        .data1_io_num    = EXAMPLE_PIN_NUM_LCD_DATA1,
        .sclk_io_num     = EXAMPLE_PIN_NUM_LCD_PCLK,
        .data2_io_num    = EXAMPLE_PIN_NUM_LCD_DATA2,
        .data3_io_num    = EXAMPLE_PIN_NUM_LCD_DATA3,
        .max_transfer_sz = LVGL_DMA_BUFF_LEN,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t panel_io = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num         = EXAMPLE_PIN_NUM_LCD_CS,
        .dc_gpio_num         = -1,
        .spi_mode            = 3,
        .pclk_hz             = 40 * 1000 * 1000,
        .trans_queue_depth   = 10,
        .on_color_trans_done = notify_lvgl_flush_ready,
        .lcd_cmd_bits        = 32,
        .lcd_param_bits      = 8,
        .flags.quad_mode     = true,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_config, &panel_io));

    axs15231b_vendor_config_t vendor_config = {
        .init_cmds      = lcd_init_cmds,
        .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
        .flags = { .use_qspi_interface = 1 },
    };
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = -1,
        .rgb_ele_order  = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config  = &vendor_config,
    };

    esp_lcd_panel_handle_t panel = NULL;
    ESP_ERROR_CHECK(esp_lcd_new_panel_axs15231b(panel_io, &panel_config, &panel));

    ESP_ERROR_CHECK(gpio_set_level(EXAMPLE_PIN_NUM_LCD_RST, 1));
    vTaskDelay(pdMS_TO_TICKS(30));
    ESP_ERROR_CHECK(gpio_set_level(EXAMPLE_PIN_NUM_LCD_RST, 0));
    vTaskDelay(pdMS_TO_TICKS(250));
    ESP_ERROR_CHECK(gpio_set_level(EXAMPLE_PIN_NUM_LCD_RST, 1));
    vTaskDelay(pdMS_TO_TICKS(30));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));

    return panel;
}

/* AXS15231B capacitive touch, read over I2C1 (GPIO17/18) */
static void lvgl_touch_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    uint8_t read_touchpad_cmd[11] = {0xb5, 0xab, 0xa5, 0x5a, 0x0, 0x0, 0x0, 0x0e, 0x0, 0x0, 0x0};
    uint8_t buff[32] = {0};
    i2c_master_touch_write_read(disp_touch_dev_handle, read_touchpad_cmd, 11, buff, 32);

    uint16_t pointX = (((uint16_t)buff[2] & 0x0f) << 8) | (uint16_t)buff[3];
    uint16_t pointY = (((uint16_t)buff[4] & 0x0f) << 8) | (uint16_t)buff[5];

    if (buff[1] > 0 && buff[1] < 5) {
        data->state = LV_INDEV_STATE_PR;
        if (pointX > EXAMPLE_LCD_H_RES) pointX = EXAMPLE_LCD_H_RES;
        if (pointY > EXAMPLE_LCD_V_RES) pointY = EXAMPLE_LCD_V_RES;
        if (settings()->flip) {   /* screen turned 180: touch turns with it */
            data->point.x = pointX < EXAMPLE_LCD_H_RES ? pointX : EXAMPLE_LCD_H_RES - 1;
            data->point.y = pointY < EXAMPLE_LCD_V_RES ? pointY : EXAMPLE_LCD_V_RES - 1;
        } else {
            data->point.x = (EXAMPLE_LCD_H_RES - pointX);
            data->point.y = (EXAMPLE_LCD_V_RES - pointY);
        }
    } else {
        data->state = LV_INDEV_STATE_REL;
    }
}

static void lvgl_port_task(void *arg)
{
    for (;;) {
        xSemaphoreTake(lvgl_mux, portMAX_DELAY);
        uint32_t delay_ms = lv_timer_handler();
        xSemaphoreGive(lvgl_mux);
        if (delay_ms > 500) delay_ms = 500;
        if (delay_ms < 5)   delay_ms = 5;
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

/* Every connected Bluetooth device, labelled by kind, so the status line never
 * names one device while the numbers come from another. */
static const char *ble_note(void)
{
    static char b[96];
    b[0] = 0;
    if (!settings()->bt_on) return "Bluetooth OFF (SETUP)";
    #define ADD(kind, name) do { size_t l = strlen(b); \
        snprintf(b + l, sizeof b - l, "%s%s %s", l ? "  " : "", kind, name); } while (0)
    if (fardriver_state() == FD_CONNECTED) ADD("CTRL", fardriver_name());
    if (vesc_state() == VESC_CONNECTED)    ADD("CTRL", vesc_name());
    if (beelatch_state() == BL_CONNECTED)  ADD(beelatch_bike_live() ? "BEELATCH" : "BEELATCH (NO BIKE DATA)", beelatch_name());
    if (ant_state() == ANT_CONNECTED)      ADD("BMS", ant_name());
    #undef ADD
    if (b[0]) return b;
    if (fardriver_state() == FD_CONNECTING || vesc_state() == VESC_CONNECTING ||
        beelatch_state() == BL_CONNECTING || ant_state() == ANT_CONNECTING) return "connecting";
    if (!settings()->auto_on && !hud_bms_mode()) return "AUTO-CONNECT OFF (SETUP)";   /* say why nothing connects */
    return ble_scan_running() ? "searching" : "";
}

/* Screen refresh runs as an LVGL timer inside the lvgl_port task (which already holds
 * lvgl_mux), not as its own FreeRTOS task: on 2026-11-16 the separate "ui" task silently
 * failed to be created once every Bluetooth client started (internal RAM), so the screen
 * never updated while Bluetooth worked. A timer needs no extra stack. */
/* Hold the last real value of each reading for 3 s: decoders like the Fardriver publish one
 * packet type at a time, so motor/controller temps flickered to "--" between packets. */
static void hold_last(telemetry_t *d)
{
    static float last[8];
    static uint32_t at[8];
    float *f[8] = { &d->speed_mph, &d->battery_pct, &d->pack_volts, &d->battery_amps, &d->watts,
                    &d->motor_temp_c, &d->ctrl_temp_c, &d->pack_temp_c };
    uint32_t now = lv_tick_get();
    for (int i = 0; i < 8; i++) {
        if (!isnan(*f[i])) { last[i] = *f[i]; at[i] = now; }
        else if (at[i] && now - at[i] < 3000 && d->link == LINK_UP) *f[i] = last[i];
    }
}

static void ui_refresh(lv_timer_t *tm)
{
    static uint32_t n;
    telemetry_t d;
    char ip[20];
    telemetry_get(&d);
    hold_last(&d);
    snprintf(ip, sizeof ip, "%s", net_ip());
    const char *note = ble_note();
    stats_feed(&d);
    ui_ride_update(&d, ip, note);
    ui_pages_update(&d);
    /* Fardriver speed calibration follows SETUP (wheel mm / pole pairs) live */
    fardriver_set_speed_cal(settings()->poles[BIKE_FARDRIVER], settings()->wheel_mm[BIKE_FARDRIVER]);
    if ((n++ % 50) == 0)   /* every ~5 s: one line of truth for the serial log */
        ESP_LOGI(TAG, "src=%s link=%d mph=%.1f V=%.1f A=%.1f motor=%.0fC ctrl=%.0fC soc=%.0f ip=%s ble=%s heap int=%u",
                 d.source ? d.source : "-", d.link, d.speed_mph, d.pack_volts, d.battery_amps,
                 d.motor_temp_c, d.ctrl_temp_c, d.battery_pct, ip, note,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
}

/* Board ID for Kevin's stickers (Kevin 2026-12-04, same as the 4.3" 2d64c35): "ID D6D8   20:6E:F1:9B:D6:D8"
 * bottom right on the system layer (above every page) for the first 10 s after power-up, then deleted.
 * The 3.49 has no boot screen, so "boot" = the first 10 s. Every build, shipped units too. */
static lv_obj_t *s_boot_mac;
static void boot_mac_end(lv_timer_t *t)
{
    if (s_boot_mac) { lv_obj_del(s_boot_mac); s_boot_mac = NULL; }
}
static void boot_mac_show(void)   /* LVGL context or before the LVGL task starts */
{
    uint8_t m[6] = { 0 };
    esp_efuse_mac_get_default(m);
    s_boot_mac = lv_label_create(lv_layer_sys());
    lv_obj_set_style_text_font(s_boot_mac, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(s_boot_mac, lv_color_hex(0xAAB6C0), 0);
    lv_obj_set_style_bg_color(s_boot_mac, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(s_boot_mac, LV_OPA_60, 0);
    lv_obj_set_style_pad_hor(s_boot_mac, 6, 0);
    lv_obj_set_style_pad_ver(s_boot_mac, 2, 0);
    lv_label_set_text_fmt(s_boot_mac, "ID %02X%02X   %02X:%02X:%02X:%02X:%02X:%02X",
                          m[4], m[5], m[0], m[1], m[2], m[3], m[4], m[5]);
    lv_obj_align(s_boot_mac, LV_ALIGN_BOTTOM_RIGHT, -8, -6);
    lv_timer_t *t = lv_timer_create(boot_mac_end, 10000, NULL);
    lv_timer_set_repeat_count(t, 1);
}

void app_main(void)
{
    void log_ring_start(void); log_ring_start();   /* /log over Wi-Fi */
    esp_err_t nvs_ret = nvs_flash_init();
    if (nvs_ret == ESP_ERR_NVS_NO_FREE_PAGES || nvs_ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    settings_load();
    /* Rescue: hold the BOOT button while powering up -> screen settings back to factory
     * (full brightness, night theme, layout A, not flipped). For a customer whose screen
     * looks dark, upside down or odd after playing with SETUP. Controller / wheel stay. */
    {
        gpio_config_t io = { .pin_bit_mask = 1ULL << 0, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
        gpio_config(&io);
        vTaskDelay(pdMS_TO_TICKS(30));
        if (gpio_get_level(GPIO_NUM_0) == 0) {
            hud_settings_t *st = settings();
            st->bright = 100; st->day = false; st->layout = 0; st->flip = false; st->auto_on = true; st->bt_on = true;
            settings_save();
            ESP_LOGW(TAG, "BOOT held at power-up: screen settings reset (bright 100, night, layout A, not flipped, BT + auto on)");
        }
    }
    telemetry_init();
    stats_init();
    hud_remote_init();   /* EMG remote support: BLE history ring; no network until the customer presses START */
    const esp_app_desc_t *ad = esp_app_get_description();
    ESP_LOGI(TAG, "BeeDash HUD Wide (3.49) fw %s (%s %s)", ad->version, ad->date, ad->time);

    lcd_bl_pwm_bsp_init(LCD_PWM_MODE_255);
    hud_apply_bright();
    day_lut_init();
    i2c_master_Init();

    rotat_ptr = (uint16_t *)heap_caps_malloc(EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES * sizeof(uint16_t), MALLOC_CAP_SPIRAM);
    assert(rotat_ptr);

    lvgl_flush_semap = xSemaphoreCreateBinary();
    lvgl_mux = xSemaphoreCreateMutex();
    esp_lcd_panel_handle_t panel = panel_init();

    lv_init();
    lvgl_dma_buf = (uint16_t *)heap_caps_malloc(LVGL_DMA_BUFF_LEN, MALLOC_CAP_DMA);
    assert(lvgl_dma_buf);
    lv_color_t *buffer_1 = (lv_color_t *)heap_caps_malloc(LVGL_SPIRAM_BUFF_LEN, MALLOC_CAP_SPIRAM);
    lv_color_t *buffer_2 = (lv_color_t *)heap_caps_malloc(LVGL_SPIRAM_BUFF_LEN, MALLOC_CAP_SPIRAM);
    assert(buffer_1 && buffer_2);

    static lv_disp_draw_buf_t disp_buf;
    lv_disp_draw_buf_init(&disp_buf, buffer_1, buffer_2, EXAMPLE_LCD_H_RES * EXAMPLE_LCD_V_RES);

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res      = EXAMPLE_LCD_H_RES;
    disp_drv.ver_res      = EXAMPLE_LCD_V_RES;
    disp_drv.flush_cb     = lvgl_flush_cb;
    disp_drv.draw_buf     = &disp_buf;
    disp_drv.full_refresh = 1;
    disp_drv.user_data    = panel;
    lv_disp_drv_register(&disp_drv);

    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type    = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = lvgl_touch_cb;
    lv_indev_drv_register(&indev_drv);

    esp_timer_create_args_t tick_timer_args = { .callback = &increase_lvgl_tick, .name = "lvgl_tick" };
    esp_timer_handle_t tick_timer = NULL;
    ESP_ERROR_CHECK(esp_timer_create(&tick_timer_args, &tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer, LVGL_TICK_PERIOD_MS * 1000));

    vTaskDelay(pdMS_TO_TICKS(300)); /* let panel settle before first frame */
    ui_ride_create(lv_scr_act());
    ui_setup_create();
    ui_ble_create();
    ui_pages_create(lv_scr_act());
    ui_ride_set_setup_cb(ui_setup_open);
    boot_mac_show();
    if (xTaskCreatePinnedToCore(lvgl_port_task, "lvgl_port", 8192, NULL, 4, NULL, 1) != pdPASS)
        ESP_LOGE(TAG, "lvgl_port task NOT created");

    /* Wi-Fi first: the controller managers hold off scanning until Wi-Fi is up
     * (or 25 s pass), same as the 4.3". */
    net_start();

    /* Bluetooth clients by the rider's SETUP choice (applied at boot, like the 4.3"):
     * only the chosen controller's client runs, plus the ANT BMS if turned on.
     * Bluetooth OFF leaves the radio off so the controller's own phone app can connect. */
    hud_settings_t *st = settings();
    ESP_LOGI(TAG, "controller %s (only it connects; ANT BMS only on the BMS page), Bluetooth %s",
             settings_bike_name(st->bike), st->bt_on ? "on" : "off");
    if (!st->bt_on) {
        ESP_LOGI(TAG, "Bluetooth off (SETUP)");
    } else if (ble_init() != ESP_OK) {
        ESP_LOGE(TAG, "Bluetooth failed to start");
    } else {
        ble_gattc_hub_start();   /* shared GATT callback, before any client registers */
        /* every client runs; the SETUP choice picks which ones auto-connect (live, no restart) */
        beelatch_start();        /* SURRON via BeeLatch */
        vesc_start();            /* VESC / TORP */
        fardriver_start();       /* Fardriver (YuanQu) */
        ant_start();             /* ANT BMS packs; lowest priority */
        hud_apply_modes(true);
    }

    xSemaphoreTake(lvgl_mux, portMAX_DELAY);
    lv_timer_create(ui_refresh, 100, NULL);
    ui_ble_start_reconnect();
    xSemaphoreGive(lvgl_mux);
    ESP_LOGI(TAG, "up");
}
