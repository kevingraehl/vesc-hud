#pragma once
#include "lvgl.h"
#include "telemetry.h"

void ui_ride_create(lv_obj_t *scr);
/* ip: "" when Wi-Fi is down. ble_note: short Bluetooth state (e.g. connected device name). */
void ui_ride_update(const telemetry_t *d, const char *ip, const char *ble_note);
void ui_ride_set_setup_cb(void (*cb)(void));
lv_obj_t *ui_ride_screen(void);
