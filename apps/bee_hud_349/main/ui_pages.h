#pragma once
#include "lvgl.h"
#include "telemetry.h"

/* Swipe pages: RIDE (passed in) <-> BIG SPEED <-> TEMPS <-> STATS <-> BMS <-> CELLS <-> DATA <-> SETUP */
void ui_pages_create(lv_obj_t *ride_scr);   /* after ui_setup_create() */
void ui_pages_update(const telemetry_t *d);
void ui_pages_remote_go(int pg);   /* Wi-Fi debug: show page pg (0 = RIDE .. 7 = SETUP) on the next refresh */
void ui_pages_open_bms(void);      /* go to the BMS page (connects the ANT BMS, pauses the controller) */
void ui_pages_go_home(void);
void ui_pages_go_setup(void);
void ui_pages_attach(lv_obj_t *scr);     /* swipe navigation on a screen */
void ui_pages_home_btn(lv_obj_t *scr);   /* HOME button (4,3,38,34) */
