idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES vesc_core esp_lcd_st7796 esp_lcd_touch_ft6336 driver esp_lcd esp_timer nvs_flash
)
