#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*===========================================================================
  ble_vesc.h
  NimBLE client for a VESC-based FOCBOX Unity, talking standard VESC serial
  "COMM" packets over a BLE UART transport (Nordic UART Service, falling
  back to the HM-10-style FFE0/FFE1/FFE2 UUID set).
===========================================================================*/

// VESC fault codes (mc_fault_code enum, subset -- matches datatypes.h)
typedef enum {
    VESC_FAULT_NONE = 0,
    VESC_FAULT_OVER_VOLTAGE,
    VESC_FAULT_UNDER_VOLTAGE,
    VESC_FAULT_DRV,
    VESC_FAULT_ABS_OVER_CURRENT,
    VESC_FAULT_OVER_TEMP_FET,
    VESC_FAULT_OVER_TEMP_MOTOR,
    VESC_FAULT_GATE_DRIVER_OVER_VOLTAGE,
    VESC_FAULT_GATE_DRIVER_UNDER_VOLTAGE,
    VESC_FAULT_MCU_UNDER_VOLTAGE,
    VESC_FAULT_BOOTING_FROM_WATCHDOG_RESET,
    VESC_FAULT_ENCODER_SPI,
    VESC_FAULT_ENCODER_SINCOS_BELOW_MIN_AMPLITUDE,
    VESC_FAULT_ENCODER_SINCOS_ABOVE_MAX_AMPLITUDE,
    VESC_FAULT_FLASH_CORRUPTION,
    VESC_FAULT_HIGH_OFFSET_CURRENT_SENSOR_1,
    VESC_FAULT_HIGH_OFFSET_CURRENT_SENSOR_2,
    VESC_FAULT_HIGH_OFFSET_CURRENT_SENSOR_3,
    VESC_FAULT_UNBALANCED_CURRENTS,
} vesc_fault_code_t;

// Live telemetry data -- protected internally, safe to copy via vesc_get_data()
typedef struct {
    float voltage;         // Pack voltage in volts (v_in)
    float battery_current; // Battery-side current in amps (current_in)
    float phase_current;   // Motor phase current in amps (current_motor)
    float power_watts;     // Computed: voltage * battery_current
    float erpm;             // Raw electrical RPM from controller
    float speed_mph;        // Computed real-world speed, using settings wheel dia / pole pairs
    int   fet_temp;         // MOSFET temp, degrees C
    int   motor_temp;       // Motor temp, degrees C
    float amp_hours;        // Amp-hours consumed
    int32_t tachometer;     // Raw tachometer counts (absolute -- doesn't go negative on reverse)
    float odometer_miles;    // Lifetime distance, computed from tachometer (see ble_vesc.c)
    vesc_fault_code_t fault_code;
    bool  ble_connected;
    char  ble_status[32];   // Human-readable BLE state
} vesc_data_t;

// Initialize NimBLE and start scanning for a VESC/FOCBOX UART peripheral.
// Must call after nvs_flash_init().
void vesc_ble_init(void);

// Copy current live data (thread-safe)
void vesc_get_data(vesc_data_t *out);

const char *vesc_fault_name(vesc_fault_code_t code);

// BLE on/off control (lets a phone app / VESC Tool connect instead)
bool vesc_ble_enabled(void);
void vesc_ble_set_enabled(bool enabled);

// Read-only firmware/hardware query -- logs "FW VERSION: major.minor  HW: name".
// Step one before ever writing config (COMM_SET_APPCONF/MCCONF): confirms the
// exact struct layout to use so a profile-switching feature doesn't guess.
void vesc_request_fw_version(void);

// Applies ride profile 0/1/2 (ECO/NORM/BOOST) via COMM_SET_MCCONF_TEMP --
// RAM-only (no flash write), forwarded over CAN to linked controllers,
// reverts on power cycle. See k_profiles in ble_vesc.c for the actual
// forward/reverse mph caps and current % for each.
void vesc_apply_profile(int profile_index);

// Read-only: asks what the VESC's currently active limits actually are.
// Sent automatically on every connect/reconnect (see ble_vesc.c) -- we
// deliberately never WRITE a profile on connect, only read and display the
// truth, so a mid-ride BLE hiccup or HUD reboot can never silently change
// what the vehicle is doing.
void vesc_request_mcconf_temp(void);

// Fired once the read-only query above resolves, with which of the 3
// profiles (0/1/2) the live VESC state matches, or -1 if it matches none
// (a custom/unknown state) -- lets the UI layer display the real mode
// without ever having written anything itself.
void vesc_ble_set_detected_mode_cb(void (*cb)(int detected_mode));

#ifdef __cplusplus
}
#endif
