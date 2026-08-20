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
    char  controller_name[32]; // Advertised name of the connected/connecting controller (e.g. "UNITY BLE 1.1", "TRONIC ...")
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

// ---- Manual/direct current control (moves the motor immediately) ----
// Uses absolute phase-amp current commands (COMM_SET_CURRENT /
// COMM_SET_CURRENT_BRAKE) -- "20 phase amps", not a percentage. The VESC's
// own configured current limits (from the active ride profile) still clamp
// whatever we ask for internally -- this does not bypass those. The real
// firmware calls timeout_reset() on every one of these packets, so if the
// BLE link drops or this stops being called, the VESC's own configured
// command timeout (independent of anything this HUD does) brakes the motor
// to zero on its own.
//
// vesc_manual_set_amps() sets the adjustable current level (clamped to
// [0, 300]), stepped by the UI in MANUAL_AMPS_STEP-sized jumps.
// vesc_manual_go_start() / vesc_manual_brake_start() arm sending on
// press (forward or brake respectively, at the current amps level) --
// call on button-down.
// vesc_manual_stop() must be called on button-release AND when leaving the
// screen -- immediately sends 0 (coast) and disarms the keep-alive resend
// in vesc_poll_task.
// All of the above address BOTH of a dual-motor board's motor stages (see
// ble_vesc.c) automatically -- no separate call needed for single-motor
// controllers, where the second send is simply skipped.
void vesc_manual_set_amps(float amps);
float vesc_manual_get_amps(void);
void vesc_manual_go_start(void);
void vesc_manual_reverse_start(void);
void vesc_manual_brake_start(void);
void vesc_manual_stop(void);

// ---- App control (app_to_use: which input the controller normally obeys) ----
// Unity is a dual-motor board (HW_HAS_DUAL_MOTORS): one board, two motor
// output stages. Whatever app is configured (PPM/ADC/UART receiver) keeps
// driving the motor every control cycle even while we send manual BLE
// commands -- the two fight for control. Switching to "No App" (APP_NONE)
// stops that competition. This is a real-time, RAM-only (_NO_STORE) change,
// same category as ride profiles -- reverts on power cycle, no flash write.
#define VESC_APP_NONE 0
#define VESC_APP_PPM  1
#define VESC_APP_ADC  2

// Reads the controller's full app config (COMM_GET_APPCONF) -- required
// once before vesc_set_app_to_use() can be used (we only ever patch a
// verified real config blob, never send a guessed/fabricated one), and
// before manual control can address the second motor (needs controller_id).
void vesc_request_appconf(void);

// Sets app_to_use (VESC_APP_NONE/PPM/ADC) via COMM_SET_APPCONF_NO_STORE,
// reusing the exact config blob last read by vesc_request_appconf() with
// only that one byte patched. No-ops (logs a warning) if appconf hasn't
// been read yet this session.
void vesc_set_app_to_use(int app_to_use);

// Fired when a COMM_GET_APPCONF reply arrives, with the real current
// app_to_use and controller_id -- read-only, mirrors the ride-profile
// detection pattern (display the truth, never assume).
void vesc_ble_set_appconf_cb(void (*cb)(int app_to_use, int controller_id));

// Count of valid packets received back from the controller (passed CRC +
// framing) since boot. The VESC wire protocol has no built-in sequence/
// frame counter of its own (checked against the real firmware source) --
// this is counted on our end instead, as an honest substitute: if it's
// still climbing, real round-trip traffic is flowing.
uint32_t vesc_get_frame_count(void);

// Approximate packet loss %, measured only against COMM_GET_VALUES (the one
// request/reply pair sent on a known, fixed cadence with a guaranteed
// reply) -- returns -1 until enough samples exist to mean anything.
int vesc_get_packet_loss_pct(void);

// Last RSSI (dBm, negative) read from the active connection via
// esp_ble_gap_read_rssi(), refreshed roughly every 2s. Returns 0 if not
// read yet this connection (a real RSSI reading is always negative).
int8_t vesc_get_rssi(void);

#ifdef __cplusplus
}
#endif
