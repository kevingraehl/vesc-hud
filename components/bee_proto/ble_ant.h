#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_gattc_api.h"
#include "ble_scan.h"

#define ANT_NO_TEMP (-1000)
typedef struct {
    bool valid; int age_ms;
    float volts, amps, power_w, soc;      /* amps: + discharge, - charge */
    int n_cells; float cell_v[32]; float cmin, cmax, cdelta; int cmin_i, cmax_i;
    float cap_set_ah, cap_rem_ah, cycle_ah; uint32_t runtime_s;
    int temp[6];                          /* MOS, balance, T1..T4 in C; ANT_NO_TEMP = no sensor */
    uint8_t chg, dsg, bal;
} ant_data_t;

typedef enum { ANT_IDLE = 0, ANT_CONNECTING, ANT_CONNECTED } ant_state_t;

void        ant_start(void);              /* after beelatch_start() (shares the GATT callback) */
void        ant_connect(const ble_found_t *dev);
void        ant_forget(void);
void        ant_set_auto(bool on);
bool        ant_auto(void);
bool        ant_saved(void);
ant_state_t ant_state(void);
const char *ant_name(void);
bool        ant_get(ant_data_t *out);     /* false until a valid, fresh frame */
const char *ant_chg_str(int v);
const char *ant_dsg_str(int v);
const char *ant_bal_str(int v);
bool        ant_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p);
void ant_disconnect(void);

typedef enum { ANT_CMD_RESTART = 0, ANT_CMD_CHG_ON, ANT_CMD_CHG_OFF, ANT_CMD_DSG_ON, ANT_CMD_DSG_OFF,
               ANT_CMD_BAL_ON, ANT_CMD_BAL_OFF, ANT_CMD_COUNT } ant_cmd_t;
const char *ant_cmd_blocked(void);          /* NULL = allowed, else the reason (not connected / READY / moving) */
bool        ant_command(ant_cmd_t c);       /* sends auth + write frames; false if blocked */
