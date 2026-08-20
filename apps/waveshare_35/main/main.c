/*===========================================================================
  main.c -- Waveshare ESP32-S3-Touch-LCD-3.5 VescHUD bring-up (SCAFFOLD)

  Display/touch bring-up for a DIFFERENT panel than the 3.49" strip display:
  ST7796 over SPI (not QSPI) + FT6336 over I2C (not the AXS15231B's built-in
  touch), 320x480 portrait (not 640x172 landscape strip). Pin numbers and
  panel/touch driver calls are ported from Waveshare's own verified ESP-IDF
  reference for this exact board -- see user_config.h.

  VESC/BLE connection logic is fully shared with the 3.49" app via the
  vesc_core component (ble_vesc.c/settings.c) -- nothing display-specific
  lives there, so this app just calls vesc_ble_init()/settings_init() the
  same way.

  STATUS: this only brings up the panel, touch, and LVGL with a placeholder
  screen -- it does NOT yet have a real dashboard UI. The 3.49" dashboard
  (ui_dashboard.c) was laid out for a 640x172 landscape strip and can't be
  reused as-is for a 320x480 portrait panel; that's a real design task, not
  a port, and hasn't been done yet. Flash this first to confirm the panel
  and touch actually work on real hardware before designing the dashboard.
===========================================================================*/

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/ledc.h"
#include "driver/i2c_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "lvgl.h"

#include "esp_lcd_st7796.h"
#include "esp_lcd_touch_ft6336.h"

#include "user_config.h"
#include "settings.h"
#include "ble_vesc.h"

static const char *TAG = "vesc_hud_35";

#define LVGL_TICK_PERIOD_MS 5

static SemaphoreHandle_t lvgl_mux;
static esp_lcd_touch_handle_t touch_handle = NULL;

static void increase_lvgl_tick(void *arg)
{
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map)
{
    esp_lcd_panel_handle_t panel = (esp_lcd_panel_handle_t)drv->user_data;
    esp_lcd_panel_draw_bitmap(panel, area->x1, area->y1, area->x2 + 1, area->y2 + 1, color_map);
    lv_disp_flush_ready(drv);
}

static void lvgl_touch_cb(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    uint16_t x[1], y[1];
    uint8_t cnt = 0;
    esp_lcd_touch_read_data(touch_handle);
    bool pressed = esp_lcd_touch_get_coordinates(touch_handle, x, y, NULL, &cnt, 1);
    if (pressed && cnt > 0) {
        data->state = LV_INDEV_STATE_PR;
        data->point.x = x[0];
        data->point.y = y[0];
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

static void telemetry_task(void *arg)
{
    vesc_data_t d;
    for (;;) {
        vesc_get_data(&d);
        // Placeholder screen only -- once a real portrait dashboard exists,
        // update it here the same way apps/waveshare_349/main/main.c does
        // with ui_dashboard_update(&d), under the lvgl_mux lock.
        vTaskDelay(pdMS_TO_TICKS(150));
    }
}

static esp_lcd_panel_handle_t panel_init(void)
{
    ESP_LOGI(TAG, "SPI bus init");
    spi_bus_config_t buscfg = {
        .sclk_io_num = PIN_LCD_SCLK,
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = PIN_LCD_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = EXAMPLE_LCD_H_RES * 80 * sizeof(uint16_t),
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_handle_t io_handle = NULL;
    esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = PIN_LCD_CS,
        .dc_gpio_num = PIN_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PIXEL_CLOCK_HZ,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_SPI_HOST, &io_config, &io_handle));

    esp_lcd_panel_handle_t panel = NULL;
    esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7796(io_handle, &panel_config, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));

    return panel;
}

static void backlight_init(void)
{
    ledc_timer_config_t timer_conf = {
        .speed_mode = LCD_BL_LEDC_MODE,
        .timer_num = LCD_BL_LEDC_TIMER,
        .duty_resolution = LCD_BL_LEDC_DUTY_RES,
        .freq_hz = LCD_BL_LEDC_FREQUENCY,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer_conf));

    ledc_channel_config_t ch_conf = {
        .gpio_num = PIN_LCD_BL,
        .speed_mode = LCD_BL_LEDC_MODE,
        .channel = LCD_BL_LEDC_CHANNEL,
        .timer_sel = LCD_BL_LEDC_TIMER,
        .duty = (1 << LCD_BL_LEDC_DUTY_RES) - 1, // full brightness
        .hpoint = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ch_conf));
}

static i2c_master_bus_handle_t i2c_init(void)
{
    i2c_master_bus_handle_t bus = NULL;
    i2c_master_bus_config_t bus_config = {
        .i2c_port = -1,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &bus));
    return bus;
}

static esp_lcd_touch_handle_t touch_init(i2c_master_bus_handle_t i2c_bus)
{
    esp_lcd_panel_io_handle_t touch_io_handle = NULL;
    esp_lcd_panel_io_i2c_config_t touch_io_config = ESP_LCD_TOUCH_IO_I2C_FT6336_CONFIG();
    touch_io_config.scl_speed_hz = 400 * 1000;
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(i2c_bus, &touch_io_config, &touch_io_handle));

    esp_lcd_touch_config_t tp_cfg = {
        .x_max = EXAMPLE_LCD_H_RES,
        .y_max = EXAMPLE_LCD_V_RES,
        .rst_gpio_num = PIN_TOUCH_RST,
        .int_gpio_num = PIN_TOUCH_INT,
        .flags = { .swap_xy = 0, .mirror_x = 0, .mirror_y = 0 },
    };
    esp_lcd_touch_handle_t handle = NULL;
    ESP_ERROR_CHECK(esp_lcd_touch_new_i2c_ft6336(touch_io_handle, &tp_cfg, &handle));
    return handle;
}

void app_main(void)
{
    esp_err_t nvs_ret = nvs_flash_init();
    if (nvs_ret == ESP_ERR_NVS_NO_FREE_PAGES || nvs_ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    settings_init();

    backlight_init();
    esp_lcd_panel_handle_t panel = panel_init();
    i2c_master_bus_handle_t i2c_bus = i2c_init();
    touch_handle = touch_init(i2c_bus);

    lvgl_mux = xSemaphoreCreateMutex();
    lv_init();

    static lv_disp_draw_buf_t disp_buf;
    lv_color_t *buf1 = heap_caps_malloc(EXAMPLE_LCD_H_RES * 40 * sizeof(lv_color_t), MALLOC_CAP_DMA);
    lv_color_t *buf2 = heap_caps_malloc(EXAMPLE_LCD_H_RES * 40 * sizeof(lv_color_t), MALLOC_CAP_DMA);
    assert(buf1 && buf2);
    lv_disp_draw_buf_init(&disp_buf, buf1, buf2, EXAMPLE_LCD_H_RES * 40);

    static lv_disp_drv_t disp_drv;
    lv_disp_drv_init(&disp_drv);
    disp_drv.hor_res = EXAMPLE_LCD_H_RES;
    disp_drv.ver_res = EXAMPLE_LCD_V_RES;
    disp_drv.flush_cb = lvgl_flush_cb;
    disp_drv.draw_buf = &disp_buf;
    disp_drv.user_data = panel;
    lv_disp_drv_register(&disp_drv);

    static lv_indev_drv_t indev_drv;
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = lvgl_touch_cb;
    lv_indev_drv_register(&indev_drv);

    esp_timer_create_args_t tick_timer_args = { .callback = &increase_lvgl_tick, .name = "lvgl_tick" };
    esp_timer_handle_t tick_timer = NULL;
    ESP_ERROR_CHECK(esp_timer_create(&tick_timer_args, &tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer, LVGL_TICK_PERIOD_MS * 1000));

    // Placeholder screen -- confirms panel + touch bring-up before any real
    // dashboard UI is designed for this portrait layout.
    lv_obj_t *label = lv_label_create(lv_scr_act());
    lv_label_set_text(label, "VescHUD\n3.5in bring-up\n(placeholder)");
    lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(label);

    vesc_ble_init();

    ESP_LOGI(TAG, "Waveshare 3.5 bring-up scaffold up");

    xTaskCreatePinnedToCore(lvgl_port_task, "lvgl_port", 6144, NULL, 4, NULL, 1);
    xTaskCreate(telemetry_task, "telemetry", 3072, NULL, 3, NULL);
}
