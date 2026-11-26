#pragma once
#include "telemetry.h"
/* Five fixed alert chips on lv_layer_top() at y 148..171, shown over every page
 * (ChatGPT UI spec section 5). Each alert has its own box: none hides or moves another. */
void ui_alerts_create(void);   /* (re)build with the current theme */
void ui_alerts_update(const telemetry_t *d);
/* battery % and pack volts as the RIDE page shows them (controller, or ANT BMS if chosen) */
void hud_batt(const telemetry_t *d, float *soc, float *volts);
