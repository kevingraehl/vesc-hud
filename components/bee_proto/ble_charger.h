#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_gattc_api.h"
#include "ble_scan.h"

/* Bee Charger Touch over Bluetooth (read-only for now). Only active while the
 * CHARGER page is switched on in Settings. */
#define CHG_NO_TEMP (-1000)
enum { CHG_SRC_NONE = 0, CHG_SRC_BT, CHG_SRC_WIFI, CHG_SRC_DEMO };
enum { CHG_LINK_AUTO = 0, CHG_LINK_BT, CHG_LINK_WIFI };
typedef struct {
    bool valid; int age_ms;
    bool pack_valid;
    float volts, amps, soc;              /* amps sign NOT verified for the charger */
    int n_cells; uint16_t cell_mv[32]; int cell_lo, cell_hi;
    bool has_block, stopped, sleeping, storage, press_start;
    char type[16];                       /* pack type name (Wi-Fi only), "" = unknown */
    int sess_soc0;                       /* SOC % at session start, -1 = n/a */
    uint8_t src;                         /* CHG_SRC_* */
    int state, reason;                   /* 0 idle,1 waking,2 detecting,3 ready,4 charging,5 done,6 holding,7 paused,8 stopping,9 stopped,10 fault,11 refused,12 no comm,13 mains loss,14 resting; -1 n/a. reason 14 unplugged, 15 user stop */
    int stop_at, hold, sleep_countdown;  /* %, %, 15..1 / 255 asleep */
    int bat_temp[4];                     /* C, CHG_NO_TEMP = n/a */
    float chg_temp;                      /* charger chip temp C (runs warm), NAN = n/a */
    int minutes_to_target;               /* -1 = unknown */
    float session_wh; int session_min;   /* session energy (-1 = n/a), minutes; NOT verified */
} charger_data_t;

typedef enum { CHG_IDLE = 0, CHG_CONNECTING, CHG_CONNECTED } chg_state_t;

void        charger_start(void);
void        charger_connect(const ble_found_t *dev);
void        charger_forget(void);
void        charger_set_auto(bool on);
bool        charger_auto(void);
bool        charger_saved(void);
chg_state_t charger_state(void);
const char *charger_name(void);
bool        charger_get(charger_data_t *out);
bool        charger_name_match(const char *nm);
bool        charger_can_control(void);
bool        charger_command(int cmd, int arg);   /* 1 stop,2 start,3/4 storage on/off,5 hold%,6 stop-at%,7 wake */
bool        charger_need_pin(void);               /* the charger asked for its PIN (ATT 0x08) */
bool        charger_send_pin(int pin);            /* 0..9999; retries the held command when accepted */
int         charger_pin_trigger(void);            /* GATT status that opened the keypad */
int         charger_pin_result(void);             /* 0 none, 1 wrong PIN, 2 locked out, 3 accepted */
void        charger_pin_cancel(void);
int         charger_last_cmd_status(void);        /* -1 pending/none, 0 OK, else GATT error */
bool        charger_gattc_event(esp_gattc_cb_event_t ev, esp_gatt_if_t gif, esp_ble_gattc_cb_param_t *p);
void charger_disconnect(void);

/* Link choice + Wi-Fi backup (chg_wifi.c feeds data and runs commands over HTTP) */
int  charger_link(void);                       /* CHG_SRC_* of the data now shown */
int  charger_link_pref(void);                  /* CHG_LINK_* */
void charger_set_link_pref(int pref);
bool charger_bt_fresh(void);                   /* Bluetooth data newer than 4 s */
void charger_publish(const charger_data_t *c); /* c->src says where it came from */
int  charger_saved_pin(void);                  /* last accepted PIN, -1 = none */
void charger_wifi_pin_event(int ev);           /* 0 needs PIN, 1 accepted, 2 wrong, 3 locked */
