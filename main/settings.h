#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*===========================================================================
  settings.h -- persistent user settings (NVS-backed)

  Fixed (not user-adjustable) constants live here too:
    VESC_POLE_PAIRS : motor pole pairs, used to convert ERPM -> mechanical RPM
    VESC_GEAR_RATIO  : motor:wheel ratio (1.0 = direct drive)
===========================================================================*/

#define VESC_POLE_PAIRS   24.0f
#define VESC_GEAR_RATIO   1.0f

// Wheel diameter is entered directly in millimeters, 1-5000, same convention
// as the number set in the VESC Tool "Wheel diameter" field.
#define WHEEL_DIAMETER_MM_MIN  1
#define WHEEL_DIAMETER_MM_MAX  5000
#define WHEEL_DIAMETER_MM_DEFAULT 200

// Placeholder pack-voltage range used only to scale the battery bar 0-100%.
// No cell count / chemistry was specified -- adjust in the settings page.
#define BATT_EMPTY_V_DEFAULT  30.0f
#define BATT_FULL_V_DEFAULT   54.6f

void settings_init(void);

uint16_t settings_get_wheel_diameter_mm(void);
void     settings_set_wheel_diameter_mm(uint16_t mm);

float settings_get_batt_empty_v(void);
float settings_get_batt_full_v(void);
void  settings_set_batt_range_v(float empty_v, float full_v);

bool settings_get_ble_enabled(void);
void settings_set_ble_enabled(bool enabled);

#ifdef __cplusplus
}
#endif
