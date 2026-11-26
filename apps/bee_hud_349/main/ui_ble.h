#pragma once
#include "lvgl.h"

void ui_ble_create(void);   /* builds the BLUETOOTH device page (not shown) */
void ui_ble_open(void);
lv_obj_t *ui_ble_screen(void);
void ui_ble_start_reconnect(void);   /* LVGL timer: re-find the last controller by name */     /* show it; BACK returns to the screen that was showing */
/* Wi-Fi debug (net_ota.c /ble): text list of the last scan; connect by exact name like a tap. */
int ui_ble_remote_list(char *out, int n);
const char *ui_ble_remote_connect(const char *name);
