#pragma once
#include "lvgl.h"
#include "ble_vesc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Manual/direct-current control screen: large GREEN "FORWARD" and RED
   "BRAKE" buttons (hold to apply, release to coast), +/- steppers to adjust
   the current level in 20-phase-amp jumps, and a button that cycles the
   controller's app_to_use (No App / PPM / ADC) so the normal control input
   isn't fighting these commands. Always addresses both motor stages of a
   dual-motor controller (see ble_vesc.h).

   EXPERIMENTAL / moves the motor directly -- test with the vehicle secured
   and wheels off the ground before ever using this while riding. */
void ui_manual_create(lv_obj_t *parent);
void ui_manual_open(void);
void ui_manual_close(void);

/* Updates the displayed current app_to_use/controller_id -- called from the
   BLE layer's read-only appconf callback. Must be called while holding the
   LVGL lock (fires from the BLE task). Pass app_to_use = -1 if unknown. */
void ui_manual_set_appconf_detected(int app_to_use, int controller_id);

/* Call periodically (from the LVGL task, while holding the LVGL lock) with
   fresh telemetry -- shows a live heartbeat (a dot that flips state on every
   call, so it visibly stops if the link dies) plus voltage/ERPM, proving
   packets are actually flowing to/from the VESC rather than trusting
   silence. */
void ui_manual_update(const vesc_data_t *d);

#ifdef __cplusplus
}
#endif
