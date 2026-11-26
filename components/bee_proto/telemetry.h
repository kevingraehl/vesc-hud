#pragma once
/*
 * Controller-agnostic telemetry.
 *
 * Every controller backend (VESC, Fardriver, EBMX, Ultra Bee CAN, demo) fills
 * this struct with telemetry_publish(). The UI only reads telemetry_get(), so
 * it never knows which controller is attached.
 *
 * Unknown values are NAN (floats) or 0 / -1 (ints, as noted). The UI shows
 * "--" for anything unknown instead of inventing a number.
 *
 * This is the BIKE's data. The HUD's own internal Li-ion cell is NOT here; it
 * lives in hud_batt.h so the two batteries can never be confused.
 */
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    LINK_DOWN = 0,
    LINK_SCANNING,
    LINK_CONNECTING,
    LINK_UP,
} link_state_t;

#define TELEM_MAX_CELLS 32   /* ANT BMS packs go up to 32S */
#define TELEM_MAX_TEMPS 10  /* Ultra Bee BMS: 4 cell + 5 board/MOSFET */

typedef enum {
    GEAR_UNKNOWN = 0,
    GEAR_ECO,
    GEAR_DAILY,
    GEAR_SPORT,
} gear_t;

typedef struct {
    const char  *source;        /* backend name, e.g. "VESC", "ULTRA BEE", "DEMO" */
    link_state_t link;
    float speed_mph;            /* NAN if unknown */
    float battery_pct;          /* bike pack SOC 0..100, NAN if unknown */
    float pack_volts;           /* NAN if unknown */
    float battery_amps;         /* + = discharge (drawing), - = regen/charge; NAN if unknown */
    float watts;                /* + = discharge; NAN if unknown */
    float motor_temp_c;         /* NAN if unknown */
    float ctrl_temp_c;          /* NAN if unknown */
    float pack_temp_c;          /* hottest pack sensor, NAN if unknown */
    int   cell_high_mv;         /* 0 if unknown */
    int   cell_low_mv;          /* 0 if unknown */
    int   n_cells;              /* series groups reported (0 = none) */
    uint16_t cell_mv[TELEM_MAX_CELLS];   /* per group, 0 = not received */
    int   n_temps;              /* pack temperature channels (0 = none) */
    float temps_c[TELEM_MAX_TEMPS];      /* NAN = not received */
    gear_t gear;
    bool  reverse;
    int   kickstand_down;       /* -1 unknown, 0 up, 1 down */
    int   ready;                /* bike READY/armed: -1 unknown, 0 no, 1 yes */
    int   key_on;               /* -1 unknown, 0 off, 1 on */
    float phase_amps;           /* motor phase current (controllers that report it), NAN if unknown */
    uint32_t fault_bits;        /* controller fault bits (Fardriver: see fardriver_fault_text()), 0 = none/unknown */
    /* Bike status from the BeeLatch v3 extension (stock SURRON controllers). Unknown = -1 / 0 as noted. */
    int   throttle_pct;         /* 0..100, -1 unknown (Light Bee 2 only; not on the Ultra Bee bus) */
    int   traction_on;          /* traction control (ASR): -1 unknown, 0 off, 1 on */
    int   traction_level;       /* 1..3 while known, 0 unknown */
    int   turbo;                /* -1 unknown, 0 off, 1 available/armed, 2 running (Light Bee 2 only) */
    int   check_engine;         /* -1 unknown, 0 off, 1 lit (Ultra Bee, PROVISIONAL decode) */
    int   n_fault_codes;        /* active bike fault/alert numbers below, 0 = none or unknown */
    uint8_t fault_codes[8];     /* Ultra Bee ER-100..147 / AL-148..152 numbers (PROVISIONAL decode) */
    uint32_t updated_ms;        /* esp_log_timestamp() of last publish */
} telemetry_t;

/* Fill every field with "unknown" before a backend sets what it knows. */
void telemetry_blank(telemetry_t *t, const char *source);

void telemetry_init(void);
void telemetry_publish(const telemetry_t *t);
void telemetry_get(telemetry_t *out);

/* Backends */
void demo_backend_start(void);  /* fake data; goes quiet as soon as a real backend publishes */
