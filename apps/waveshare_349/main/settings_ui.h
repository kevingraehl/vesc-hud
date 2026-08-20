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

/* Registers the callback fired when the "Manual Control" button is tapped
   (experimental direct-throttle screen, see ui_manual.h). Settings closes
   itself before firing this. */
void settings_ui_set_manual_cb(void (*cb)(void));

#ifdef __cplusplus
}
#endif
