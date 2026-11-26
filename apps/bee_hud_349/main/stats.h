#pragma once
#include "telemetry.h"
/* Ride stats: since boot and all-time (all-time kept in NVS). Kevin 2026-11-25. */
typedef struct {
    float top_mph, peak_kw, peak_amps, peak_mot_c, peak_esc_c, peak_pack_c, min_volts, trip_mi;
    uint32_t ride_s;
} hud_stats_t;
void stats_init(void);
void stats_feed(const telemetry_t *d);        /* call ~10x a second */
const hud_stats_t *stats_boot(void);
const hud_stats_t *stats_all(void);
void stats_clear(bool all_time);

/* Energy and range (Kevin 2026-11-25: "fun stats page with Wh a mile, est range remaining").
 * Only real data: power = pack volts x battery amps from the controller; distance from speed.
 * Remaining energy: the ANT BMS's remaining Ah when it is talking, else the learned pack size
 * (from the last ANT reading) x the controller's battery %. Unknown -> NAN ("--"). */
typedef struct {
    float wh_used, wh_regen, miles;        /* since boot */
    float whpm_trip, whpm_mile;            /* Wh per mile: whole trip / last ~mile (NAN until enough distance) */
    float whpm_now;                        /* instant, NAN below 3 mph */
    float wh_left, range_mi;               /* remaining energy and estimated range (NAN if unknown) */
    float pack_wh;                         /* learned pack size, NAN until an ANT BMS was seen */
    float best_0_30_boot, best_0_30_all;   /* seconds, NAN until done */
    float avg_mph;                         /* moving average speed since boot */
} hud_energy_t;
const hud_energy_t *stats_energy(void);
void stats_energy_clear(void);

/* Launch timer (Kevin 2026-11-25): from a stop, times to 30 / 50 / 60 mph and 1/8 mile. */
enum { LN_30 = 0, LN_50, LN_60, LN_8TH, LN_N };
typedef enum { LN_WAIT_STOP = 0, LN_READY, LN_RUN, LN_DONE } launch_state_t;
typedef struct {
    launch_state_t state;
    float elapsed;              /* s since leaving the stop (live while running) */
    float last[LN_N], best[LN_N];
    float trap_mph;             /* speed at 1/8 mile */
    float peak_kw;              /* during the run */
} hud_launch_t;
const hud_launch_t *stats_launch(void);
void stats_launch_clear_best(void);

/* Ride log: one entry per ride (moving > 3 mph until stopped 2 min / link lost), last 30 kept in NVS. */
typedef struct {
    uint32_t epoch;             /* start time (0 = clock unknown) */
    uint32_t seconds;           /* moving time */
    float miles, top_mph, avg_mph, wh, whpm, peak_kw, peak_mot_c, peak_esc_c, min_v;
} hud_ride_t;
int  stats_rides(hud_ride_t *out, int max);   /* newest first, returns count */
void stats_rides_clear(void);
void stats_ride_end(void);              /* close the ride in progress (also called after 2 min stopped) */
bool stats_ride_active(void);
