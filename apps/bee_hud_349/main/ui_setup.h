#pragma once
#include "lvgl.h"

void ui_setup_create(void);          /* builds the SETUP screen (page 8/8, not shown) */
lv_obj_t *ui_setup_screen(void);
lv_obj_t *ui_setup_rebuild(void);    /* new screen in the current theme (caller deletes the old one) */
void ui_setup_refresh(void);         /* update the values shown */
void ui_setup_open(void);            /* show it (gear on RIDE) */
