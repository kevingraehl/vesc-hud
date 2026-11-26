#pragma once
/* 3.49" rider settings (NVS "hud349"). Edited on the SETUP page.
 *
 * This header is force-included into every source of the app, including the shared
 * protocol files, because CMakeLists maps the P4 Kconfig speed/battery constants
 * (CONFIG_HUD_FARDRIVER_WHEEL_MM etc.) onto these runtime values. That way the
 * shared decoders stay byte-for-byte copies and the rider can still change wheel size. */
#include <stdbool.h>
#include <stdint.h>

/* Same numbering as the 4.3" (P4 settings.h). SURRON = via BeeLatch on this board. */
enum { BIKE_ANY = 0, BIKE_SURRON, BIKE_TORP, BIKE_FARDRIVER, BIKE_VESC, BIKE_N };

#define HUD_BRIGHT_MIN 40   /* floor: below this the strip looks dead in daylight (Kevin 2026-11-25) */
#define HUD_SET_VERSION 6   /* 5: + flip; 6: + layout, day, volts_bms, temp_f */

typedef struct {
    uint8_t  version;          /* HUD_SET_VERSION; anything else loads defaults */
    uint8_t  bike;             /* BIKE_*: which controller client runs (applied at boot) */
    bool     bt_on;            /* Bluetooth on. Off frees the controller for its phone app (applied at boot) */
    bool     ant_on;           /* also read an ANT BMS */
    bool     auto_on;          /* auto-connect to the chosen controller / BMS (off = only tapped devices) */
    bool     kmh;              /* false = MPH */
    bool     demo;             /* fake ride data for showing customers (real data always wins) */
    uint8_t  bright;           /* backlight 10..100 % */
    uint16_t wheel_mm[BIKE_N]; /* wheel diameter per controller type, for speed */
    uint8_t  poles[BIKE_N];    /* motor pole pairs per controller type, for speed */
    uint16_t vesc_empty_dv;    /* VESC pack empty volts x10 (battery % from voltage) */
    uint16_t vesc_full_dv;     /* VESC pack full volts x10 */
    char     ctrl_name[32];    /* last controller that connected, re-found by NAME (some dongles change address) */
    bool     flip;             /* screen turned 180 degrees (Kevin 2026-11-25: mount either way up) */
    uint8_t  layout;           /* RIDE layout 0..3 = A hero, B race, C power strip, D gauges */
    bool     day;              /* day theme: white background, dark text (RIDE page) */
    bool     volts_bms;        /* RIDE volts + % from the ANT BMS (ANT stays connected next to the controller) */
    bool     temp_f;           /* temperatures in F (else C) */
} hud_settings_t;

void settings_load(void);
void settings_save(void);
hud_settings_t *settings(void);
const char *settings_bike_name(int bike);
/* Set which Bluetooth clients auto-connect from settings(); drop_others also disconnects the rest. */
void hud_apply_modes(bool drop_others);
/* BMS pages open: only the ANT BMS connects, the controller link is dropped (one link at a time). */
void hud_set_bms_mode(bool on);
bool hud_bms_mode(void);
void hud_apply_bright(void);   /* backlight from settings()->bright */
