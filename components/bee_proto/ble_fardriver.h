#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_gattc_api.h"
#include "ble_scan.h"

typedef enum { FD_IDLE = 0, FD_CONNECTING, FD_CONNECTED } fd_state_t;

void       fardriver_start(void);              /* after beelatch_start() (shares the GATT callback) */
void       fardriver_connect(const ble_found_t *dev);
void       fardriver_forget(void);
void       fardriver_set_auto(bool on);
bool       fardriver_auto(void);
bool       fardriver_saved(void);
/* Speed calibration at runtime (overrides the Kconfig defaults): motor pole pairs and wheel diameter in mm; 0 = speed shows --. */
void  fardriver_set_speed_cal(int pole_pairs, int wheel_mm);
float fardriver_raw_speed(void);   /* raw E2 speed word (NAN until seen), for calibration */
fd_state_t fardriver_state(void);
const char *fardriver_name(void);
bool       fardriver_name_match(const char *name);   /* advertised name looks like a Fardriver BLE dongle */
bool       fardriver_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p);
void       fardriver_disconnect(void);         /* OTA: drop the link, keep the saved device */
/* Names the set bits of telemetry_t.fault_bits ("" if none). */
void       fardriver_fault_text(uint32_t bits, char *out, size_t n);
