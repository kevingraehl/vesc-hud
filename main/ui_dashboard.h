#pragma once
#include "lvgl.h"
#include "ble_vesc.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Builds page 1 on the given parent (usually lv_scr_act()). Call once. */
void ui_dashboard_create(lv_obj_t *parent);

/* Call periodically (from the LVGL task, while holding the LVGL lock)
   with fresh telemetry to refresh all labels/colors. */
void ui_dashboard_update(const vesc_data_t *d);

/* Registers the callback fired when the settings-cog button is tapped. */
void ui_dashboard_set_settings_cb(void (*cb)(void));

/* Registers the callback fired when the connected-status zone is tapped
   (top-left) -- wired to toggle BLE on/off so a phone app can take over
   without unplugging the board. */
void ui_dashboard_set_ble_toggle_cb(void (*cb)(void));

/* Registers the callback fired when the gear/mode chip (top-right) is
   tapped, with the newly-selected mode index (0, 1, 2 -- cycles). The
   dashboard owns display of the number/color; the callback just reacts. */
void ui_dashboard_set_mode_cb(void (*cb)(int new_mode));

/* Sets the mode chip's displayed number/color to reflect the VESC's real,
   currently-active state WITHOUT firing the mode callback (no write-back) --
   pass 0/1/2 for a matched profile, or -1 if the live state matches none of
   them (shown as "?"). Used when the BLE link (re)connects: we read the
   VESC's true state and display it, we never assume or write on connect. */
void ui_dashboard_set_mode_display(int mode_or_unknown);

#ifdef __cplusplus
}
#endif
