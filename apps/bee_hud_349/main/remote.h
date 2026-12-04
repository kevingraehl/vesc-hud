#pragma once
/* EMG remote support on the 3.49 (Kevin 2026-12-03: "a remote dev login for me to diagnose when the customer
 * has the bike next to them, live or off memory").
 * Wraps the private emg_remote library (EMG Remote Support/components). When that folder is not next to this
 * repo (public clone) the build has HUD_REMOTE=0 and every call here is a harmless stub.
 * The customer starts every session from SETUP > REMOTE. Watch-only: remote TX and commands stay compiled out. */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

typedef enum { HR_OFF = 0, HR_OPENING, HR_WAITING, HR_LIVE, HR_ENDED, HR_ERROR } hud_rs_state_t;  /* = emg_rs_state_t */

bool hud_remote_built(void);
void hud_remote_init(void);                 /* boot; no network, no task until a session starts */
esp_err_t hud_remote_start(void);
void hud_remote_stop(void);
hud_rs_state_t hud_remote_state(void);
const char *hud_remote_code(void);
uint32_t hud_remote_left(void);
const char *hud_remote_end_reason(void);
const char *hud_remote_error(void);

/* BLE taps (fd_tap.c wraps the Bluedroid GATT client at link time and calls these) */
void hud_remote_gattc_evt(int event, int gattc_if, const void *param);
void hud_remote_gattc_write(int gattc_if, uint16_t handle, const uint8_t *data, uint16_t len, bool no_rsp);
