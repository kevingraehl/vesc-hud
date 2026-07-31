#pragma once
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Builds the settings overlay (hidden) on the given parent. Call once,
   after ui_dashboard_create(). Wire it to the dashboard's cog button with
   ui_dashboard_set_settings_cb(settings_ui_open). */
void settings_ui_create(lv_obj_t *parent);
void settings_ui_open(void);
void settings_ui_close(void);

#ifdef __cplusplus
}
#endif
