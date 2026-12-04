# Shared protocol layer is compiled straight from ../../../components/bee_proto
# (copies of the P4 Bright HUD modules; do not edit them here, see SOURCE.md).
set(PROTO "${CMAKE_CURRENT_SOURCE_DIR}/../../../components/bee_proto")
idf_component_register(
    SRCS "main.c" "i2c_bsp.c" "lcd_bl_pwm_bsp.c" "net_ota.c" "ble_scan_s3.c" "glue.c" "ui_ride.c" "ui_setup.c" "ui_ble.c" "ui_pages.c" "fd_tap.c" "log_ring.c" "stats.c" "theme.c" "ui_alerts.c" "remote.c" "ui_remote.c" "fonts/num_120.c" "fonts/num_96.c" "fonts/num_64.c"
         "${PROTO}/telemetry.c" "${PROTO}/ble_beelatch.c" "${PROTO}/ble_ant.c"
         "${PROTO}/ble_vesc.c" "${PROTO}/ble_fardriver.c"
    INCLUDE_DIRS "." "${PROTO}"
)

# Fardriver raw-frame tap (fd_tap.c): wraps the GATT-client callback registration
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=esp_ble_gattc_register_callback" "-Wl,--wrap=esp_ble_gattc_write_char" "-Wl,--wrap=telemetry_publish")

# EMG remote support (private library, sibling folder). Public clones build without it (HUD_REMOTE=0).
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../EMG Remote Support/components/emg_remote/include/emg_remote.h")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE HUD_REMOTE=1)
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE HUD_REMOTE=0)
endif()

# Rider-editable speed/battery constants: the shared decoders read the P4 Kconfig names,
# mapped here onto the SETUP page values (settings.h is force-included everywhere).
target_compile_options(${COMPONENT_LIB} PRIVATE -Wno-format-truncation -include "${CMAKE_CURRENT_SOURCE_DIR}/settings.h")
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    "CONFIG_HUD_FARDRIVER_WHEEL_MM=270"   # boot default; SETUP value set at runtime (fardriver_set_speed_cal)
    "CONFIG_HUD_FARDRIVER_POLE_PAIRS=20"
    "CONFIG_HUD_VESC_WHEEL_MM=(settings()->wheel_mm[BIKE_VESC])"
    "CONFIG_HUD_VESC_POLE_PAIRS=(settings()->poles[BIKE_VESC])"
    "CONFIG_HUD_VESC_EMPTY_DECIV=(settings()->vesc_empty_dv)"
    "CONFIG_HUD_VESC_FULL_DECIV=(settings()->vesc_full_dv)")
