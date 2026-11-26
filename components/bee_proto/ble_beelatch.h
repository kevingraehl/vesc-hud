#pragma once
#include <stdbool.h>
#include "ble_scan.h"

typedef enum { BL_IDLE = 0, BL_CONNECTING, BL_CONNECTED } bl_state_t;

void        ble_gattc_hub_start(void);            /* after ble_init(), every bike mode: shared GATT client callback */
void        beelatch_start(void);                 /* after ble_init() */
void        beelatch_connect(const ble_found_t *dev);   /* connect + remember */
void        beelatch_forget(void);
void        beelatch_set_auto(bool on);
bool        beelatch_auto(void);
bool        beelatch_saved(void);
bl_state_t  beelatch_state(void);
bool        beelatch_bike_live(void);             /* connected AND last packet said the BeeLatch hears the bike */
const char *beelatch_name(void);                  /* connected or saved name, "" if none */
void beelatch_disconnect(void);
