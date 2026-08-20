idf_component_register(
    SRCS "main.c" "i2c_bsp.c" "lcd_bl_pwm_bsp.c" "ui_dashboard.c" "settings_ui.c" "ui_manual.c"
    INCLUDE_DIRS "."
    REQUIRES vesc_core
)
