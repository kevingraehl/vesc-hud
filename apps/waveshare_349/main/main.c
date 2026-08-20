/*===========================================================================
  main.c -- Waveshare ESP32-S3-Touch-LCD-3.49 VescHUD (page 1)

  Display bring-up (AXS15231B over QSPI + LVGL) + touch + VESC (FOCBOX
  Unity) BLE telemetry, feeding the page-1 dashboard in ui_dashboard.c.

  Pins/init sequence carried over verbatim from the working Fardriver
  MotoHUD reference project -- known-good on this exact board.
===========================================================================*/

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_timer.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_lcd_panel_ops.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "nvs_flash.h"

#include "lvgl.h"
#include "esp_lcd_axs15231b.h"

#include "user_config.h"
#include "i2c_bsp.h"
#include "lcd_bl_pwm_bsp.h"
#include "settings.h"
#include "ble_vesc.h"
#include "ui_dashboard.h"
#include "settings_ui.h"
#include "ui_manual.h"

static const char *TAG = "vesc_hud";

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

static void lvgl_flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map)
{
    uint32_t index = 0;
    uint16_t *data_ptr = (uint16_t *)color_map;
    for (uint16_t j = 0; j < EXAMPLE_LCD_H_RES; j++) {
        for (uint16_t i = 0; i < EXAMPLE_LCD_V_RES; i++) {
            rotat_ptr[index++] = data_ptr[EXAMPLE_LCD_H_RES * (EXAMPLE_LCD_V_RES - i - 1) + j];
        }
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
        data->point.x = (EXAMPLE_LCD_H_RES - pointX);
        data->point.y = (EXAMPLE_LCD_V_RES - pointY);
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
        xSemaphoreTake(lvgl_mux, portMAX_DELAY);
        ui_dashboard_update(&d);
        ui_manual_update(&d);
        xSemaphoreGive(lvgl_mux);
        vTaskDelay(pdMS_TO_TICKS(150));
    }
}

static void dashboard_ble_toggle_cb(void)
{
    vesc_ble_set_enabled(!vesc_ble_enabled());
}

static void dashboard_mode_cb(int new_mode)
{
    ESP_LOGI(TAG, "Mode chip tapped -> %d", new_mode);
    vesc_apply_profile(new_mode);
}

static void ble_detected_mode_cb(int detected_mode)
{
    // Fires from the BLE task, not the LVGL task -- must hold lvgl_mux
    // before touching any LVGL object, same rule as telemetry_task.
    xSemaphoreTake(lvgl_mux, portMAX_DELAY);
    ui_dashboard_set_mode_display(detected_mode);
    xSemaphoreGive(lvgl_mux);
}

static void ble_appconf_cb(int app_to_use, int controller_id)
{
    xSemaphoreTake(lvgl_mux, portMAX_DELAY);
    ui_manual_set_appconf_detected(app_to_use, controller_id);
    xSemaphoreGive(lvgl_mux);
}

void app_main(void)
{
    esp_err_t nvs_ret = nvs_flash_init();
    if (nvs_ret == ESP_ERR_NVS_NO_FREE_PAGES || nvs_ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    settings_init();

    lcd_bl_pwm_bsp_init(LCD_PWM_MODE_255);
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

    esp_timer_create_args_t tick_timer_args = {
        .callback = &increase_lvgl_tick,
        .name     = "lvgl_tick",
    };
    esp_timer_handle_t tick_timer = NULL;
    ESP_ERROR_CHECK(esp_timer_create(&tick_timer_args, &tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer, LVGL_TICK_PERIOD_MS * 1000));

    vTaskDelay(pdMS_TO_TICKS(300)); /* let panel settle before first frame */

    ui_dashboard_create(lv_scr_act());
    settings_ui_create(lv_scr_act());
    ui_manual_create(lv_scr_act());
    ui_dashboard_set_settings_cb(settings_ui_open);
    ui_dashboard_set_ble_toggle_cb(dashboard_ble_toggle_cb);
    ui_dashboard_set_mode_cb(dashboard_mode_cb);
    settings_ui_set_manual_cb(ui_manual_open);
    vesc_ble_set_detected_mode_cb(ble_detected_mode_cb);
    vesc_ble_set_appconf_cb(ble_appconf_cb);

    vesc_ble_init();

    ESP_LOGI(TAG, "Waveshare 3.49 VescHUD page 1 up");

    xTaskCreatePinnedToCore(lvgl_port_task, "lvgl_port", 6144, NULL, 4, NULL, 1);
    xTaskCreate(telemetry_task, "telemetry", 3072, NULL, 3, NULL);
}
