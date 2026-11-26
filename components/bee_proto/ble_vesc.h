#pragma once
#include <stdbool.h>
#include "esp_gattc_api.h"
#include "ble_scan.h"

typedef enum { VESC_IDLE = 0, VESC_CONNECTING, VESC_CONNECTED } vesc_state_t;

void         vesc_start(void);              /* after beelatch_start() (shares the GATT callback) */
void         vesc_connect(const ble_found_t *dev);
void         vesc_forget(void);
void         vesc_set_auto(bool on);
bool         vesc_auto(void);
bool         vesc_saved(void);
vesc_state_t vesc_state(void);
int          vesc_motors(void);   /* motors reporting (linked controller + CAN bus), 0 = none */
bool         vesc_name_match(const char *name);   /* advertised name looks like a VESC UART bridge */
const char  *vesc_name(void);
bool         vesc_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p);
void         vesc_disconnect(void);
/* TORP (VESC-based, own service + checksum). Password 0 = none; setting it reconnects. */
bool         vesc_is_torp(void);
void         vesc_set_torp_only(bool on);   /* TORP bike mode: auto-connect only to TORP controllers */
void         vesc_set_vesc_only(bool on);   /* VESC bike mode: also auto-connect to anything advertising the VESC (NUS) service */
const char  *vesc_fw(void);                 /* stock VESC "fw 6.05 <hw name>" once read, else "" */
bool         vesc_has_password(void);
void         vesc_set_password(uint32_t pass);
float        vesc_torp_epm(void);           /* learned eRPM per mph */

/* TORP ride-mode tuning (writes; bike must be stopped). Mode index 0 Eco, 1 Daily, 2 Sport. */
typedef struct { float erpm, motor_a, batt_a, ramp_s; } torp_tune_t;   /* ramp_s NAN for Sport */
typedef struct {
    bool connected, have, have_fac, busy;
    torp_tune_t m[3];        /* current values on the TORP */
    torp_tune_t max;         /* upper limits (factory Sport) */
    bool hud_picks;          /* TORP mod_button = External App right now */
    bool hud_mode_wanted;    /* rider turned HUD PICKS MODE on */
    int  want_mode, cur_mode;/* 0..2, -1 unknown */
    float epm;               /* eRPM per mph, for showing top speed */
    char msg[96];
} torp_cfg_t;
void torp_cfg_get(torp_cfg_t *o);
bool torp_refresh(void);
bool torp_tune_apply(const torp_tune_t t[3], bool save);   /* save=false: RAM only, gone at key-off */
bool torp_restore_factory(void);
bool torp_set_hud_mode(bool on);
bool torp_select_mode(int m);         /* OTA: drop the link, keep the saved device */
