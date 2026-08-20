#pragma once

/*===========================================================================
  user_config.h -- Waveshare ESP32-S3-Touch-LCD-3.5 pin/panel definitions.

  Verified against Waveshare's own ESP-IDF reference example for this exact
  board (waveshareteam/ESP32-S3-Touch-LCD-3.5, ESP-IDF/02_lvgl_example,
  components/esp_port/esp_3inch5_lcd_port.cpp) -- not guessed. Panel:
  ST7796 over SPI. Touch: FT6336 over I2C.
===========================================================================*/

#define EXAMPLE_LCD_H_RES 320
#define EXAMPLE_LCD_V_RES 480

#define LCD_SPI_HOST      SPI2_HOST
#define LCD_PIXEL_CLOCK_HZ (80 * 1000 * 1000)

#define PIN_LCD_MOSI  GPIO_NUM_1
#define PIN_LCD_MISO  GPIO_NUM_NC
#define PIN_LCD_SCLK  GPIO_NUM_5
#define PIN_LCD_CS    GPIO_NUM_NC   /* not wired -- panel is the sole SPI device on this bus */
#define PIN_LCD_DC    GPIO_NUM_3
#define PIN_LCD_RST   GPIO_NUM_NC   /* no hardware reset line -- panel driver soft-resets */
#define PIN_LCD_BL    GPIO_NUM_6

#define PIN_I2C_SDA   GPIO_NUM_8
#define PIN_I2C_SCL   GPIO_NUM_7

#define PIN_TOUCH_INT GPIO_NUM_NC   /* not wired on this variant -- polled, not interrupt-driven */
#define PIN_TOUCH_RST GPIO_NUM_NC

#define LCD_BL_LEDC_TIMER   LEDC_TIMER_1
#define LCD_BL_LEDC_MODE    LEDC_LOW_SPEED_MODE
#define LCD_BL_LEDC_CHANNEL LEDC_CHANNEL_0
#define LCD_BL_LEDC_DUTY_RES LEDC_TIMER_10_BIT
#define LCD_BL_LEDC_FREQUENCY 5000
