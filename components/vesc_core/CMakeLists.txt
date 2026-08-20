idf_component_register(
    SRCS "ble_vesc.c" "settings.c"
    INCLUDE_DIRS "."
    REQUIRES bt nvs_flash
)
