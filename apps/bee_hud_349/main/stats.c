/* Ride stats (Kevin 2026-11-25: "a stats page with peak temps, kW etc, all time and since
 * last reboot, let me clear either"). Only live controller data counts (no demo, no link = no stats).
 * All-time is saved to NVS at most once a minute, and only when something changed. */
#include "stats.h"
#include <math.h>
#include <string.h>
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "nvs.h"
#include "ble_ant.h"
#include "settings.h"
#include <time.h>

static hud_stats_t s_boot, s_all;
static bool s_dirty;
static int64_t s_last_us, s_saved_us;

static void blank(hud_stats_t *s) { memset(s, 0, sizeof *s); s->min_volts = NAN; s->peak_mot_c = s->peak_esc_c = s->peak_pack_c = NAN; s->top_mph = s->peak_kw = s->peak_amps = 0; }

static hud_energy_t E;
/* ---- launch timer ---- */
static hud_launch_t LN;
static int64_t s_ln_t0, s_ln_stop_since;
static float s_ln_dist;
static const float k_ln_mph[3] = { 30, 50, 60 };
typedef struct { float best[LN_N]; } launch_nvs_t;
/* ---- ride log ---- */
#define RIDES_MAX 30
typedef struct { uint32_t n, head; hud_ride_t r[RIDES_MAX]; } rides_nvs_t;
static rides_nvs_t *s_rides;
static hud_ride_t s_cur;
static bool s_ride_on;
static float s_ride_wh0, s_ride_mi0, s_ride_moving;
static int64_t s_ride_idle_since;
typedef struct { float pack_wh, best_0_30; } energy_nvs_t;
static energy_nvs_t s_en;
static float s_ring_mi[24], s_ring_wh[24];
static int s_ring_i, s_ring_n;
static float s_last_ring_mi;
static int64_t s_030_start;
static float s_moving_s;

static void energy_save(void)
{
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "energy", &s_en, sizeof s_en);
    nvs_commit(h);
    nvs_close(h);
}

void stats_init(void)
{
    s_en.pack_wh = NAN; s_en.best_0_30 = NAN;
    {
        nvs_handle_t h;
        if (nvs_open("hud349", NVS_READONLY, &h) == ESP_OK) {
            size_t n = sizeof s_en; energy_nvs_t t;
            if (nvs_get_blob(h, "energy", &t, &n) == ESP_OK && n == sizeof t) s_en = t;
            nvs_close(h);
        }
    }
    stats_energy_clear();
    for (int i = 0; i < LN_N; i++) { LN.last[i] = NAN; LN.best[i] = NAN; }
    LN.trap_mph = NAN; LN.peak_kw = NAN;
    {
        nvs_handle_t h;
        if (nvs_open("hud349", NVS_READONLY, &h) == ESP_OK) {
            launch_nvs_t t; size_t n = sizeof t;
            if (nvs_get_blob(h, "launch", &t, &n) == ESP_OK && n == sizeof t) memcpy(LN.best, t.best, sizeof t.best);
            s_rides = heap_caps_calloc(1, sizeof(rides_nvs_t), MALLOC_CAP_SPIRAM);
            n = sizeof(rides_nvs_t);
            if (s_rides && (nvs_get_blob(h, "rides", s_rides, &n) != ESP_OK || n != sizeof(rides_nvs_t))) memset(s_rides, 0, sizeof *s_rides);
            nvs_close(h);
        }
        if (!s_rides) s_rides = heap_caps_calloc(1, sizeof(rides_nvs_t), MALLOC_CAP_SPIRAM);
    }
    blank(&s_boot);
    blank(&s_all);
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READONLY, &h) == ESP_OK) {
        size_t n = sizeof s_all;
        hud_stats_t t;
        if (nvs_get_blob(h, "stats", &t, &n) == ESP_OK && n == sizeof t) s_all = t;
        nvs_close(h);
    }
}

static void save(void)
{
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, "stats", &s_all, sizeof s_all);
    nvs_commit(h);
    nvs_close(h);
    s_dirty = false;
}

static bool up_max(float *m, float v) { if (isnan(v)) return false; if (isnan(*m) || v > *m + 0.05f) { *m = v; return true; } return false; }
static bool up_min(float *m, float v) { if (isnan(v) || v <= 1.0f) return false; if (isnan(*m) || v < *m - 0.05f) { *m = v; return true; } return false; }

static void feed1(hud_stats_t *s, const telemetry_t *d, float kw, float dt, bool *chg)
{
    bool c = false;
    c |= up_max(&s->top_mph, d->speed_mph);
    c |= up_max(&s->peak_kw, kw);
    c |= up_max(&s->peak_amps, d->battery_amps);
    c |= up_max(&s->peak_mot_c, d->motor_temp_c);
    c |= up_max(&s->peak_esc_c, d->ctrl_temp_c);
    c |= up_max(&s->peak_pack_c, d->pack_temp_c);
    c |= up_min(&s->min_volts, d->pack_volts);
    if (!isnan(d->speed_mph) && d->speed_mph > 1.0f && dt > 0 && dt < 2) {
        s->trip_mi += d->speed_mph * dt / 3600.0f;
        static float acc;
        acc += dt;
        if (acc >= 1.0f) { s->ride_s += (uint32_t)acc; acc -= (int)acc; }
        c = true;
    }
    if (chg) *chg |= c;
}

void stats_feed(const telemetry_t *d)
{
    int64_t now = esp_timer_get_time();
    float dt = s_last_us ? (now - s_last_us) / 1e6f : 0;
    s_last_us = now;
    if (d->link != LINK_UP || (d->source && !strcmp(d->source, "DEMO"))) {
        if (s_ride_on) {   /* link lost: the ride ends after 2 min without data */
            if (!s_ride_idle_since) s_ride_idle_since = now;
            else if (now - s_ride_idle_since > 120000000) stats_ride_end();
        }
        return;
    }
    float kw = NAN;
    if (!isnan(d->watts)) kw = d->watts / 1000.0f;
    else if (!isnan(d->pack_volts) && !isnan(d->battery_amps)) kw = d->pack_volts * d->battery_amps / 1000.0f;
    /* ---- energy ---- */
    float mph = d->speed_mph;
    if (!isnan(kw) && dt > 0 && dt < 2) {
        if (kw > 0) E.wh_used += kw * 1000.0f * dt / 3600.0f;
        else E.wh_regen += -kw * 1000.0f * dt / 3600.0f;
    }
    if (!isnan(mph) && mph > 1.0f && dt > 0 && dt < 2) { E.miles += mph * dt / 3600.0f; s_moving_s += dt; }
    E.avg_mph = s_moving_s > 5 ? E.miles / (s_moving_s / 3600.0f) : NAN;
    float net = E.wh_used - E.wh_regen;
    E.whpm_trip = E.miles >= 0.3f ? net / E.miles : NAN;
    E.whpm_now = (!isnan(mph) && mph >= 3.0f && !isnan(kw)) ? kw * 1000.0f / mph : NAN;
    if (E.miles - s_last_ring_mi >= 0.05f) {   /* sample every 0.05 mi, keep ~1.2 mi */
        s_last_ring_mi = E.miles;
        s_ring_mi[s_ring_i] = E.miles; s_ring_wh[s_ring_i] = net;
        s_ring_i = (s_ring_i + 1) % 24; if (s_ring_n < 24) s_ring_n++;
    }
    if (s_ring_n >= 5) {
        int o = (s_ring_i - s_ring_n + 24) % 24;
        float dm = E.miles - s_ring_mi[o];
        E.whpm_mile = dm > 0.2f ? (net - s_ring_wh[o]) / dm : NAN;
    } else E.whpm_mile = NAN;
    /* remaining energy: ANT remaining Ah x volts, else learned pack size x controller % */
    ant_data_t a;
    bool ant = ant_get(&a) && a.valid;
    if (ant && a.cap_set_ah > 1 && a.n_cells > 0) {
        float pw = a.cap_set_ah * a.n_cells * 3.6f;   /* nominal 3.6 V a cell */
        if (isnan(s_en.pack_wh) || fabsf(pw - s_en.pack_wh) > 5) { s_en.pack_wh = pw; energy_save(); }
    }
    E.pack_wh = s_en.pack_wh;
    if (ant && a.cap_rem_ah > 0) E.wh_left = a.cap_rem_ah * a.volts;
    else if (!isnan(s_en.pack_wh) && !isnan(d->battery_pct)) E.wh_left = s_en.pack_wh * d->battery_pct / 100.0f;
    else E.wh_left = NAN;
    float use = !isnan(E.whpm_mile) ? E.whpm_mile : E.whpm_trip;
    E.range_mi = (!isnan(E.wh_left) && !isnan(use) && use > 5) ? E.wh_left / use : NAN;
    /* 0-30 mph: from a stop (<1 mph) to 30 mph */
    if (!isnan(mph)) {
        if (mph < 1.0f) s_030_start = now;
        else if (s_030_start && mph >= 30.0f) {
            float t = (now - s_030_start) / 1e6f;
            if (t > 0.8f && t < 30) {
                if (isnan(E.best_0_30_boot) || t < E.best_0_30_boot) E.best_0_30_boot = t;
                if (isnan(s_en.best_0_30) || t < s_en.best_0_30) { s_en.best_0_30 = t; energy_save(); }
            }
            s_030_start = 0;
        }
    }
    E.best_0_30_all = s_en.best_0_30;

    /* ---- launch timer ---- */
    if (!isnan(mph)) {
        bool stopped = mph < 1.0f;
        switch (LN.state) {
        case LN_WAIT_STOP: case LN_DONE:
            if (stopped) { if (!s_ln_stop_since) s_ln_stop_since = now; if (now - s_ln_stop_since > 500000) LN.state = LN_READY; }
            else s_ln_stop_since = 0;
            break;
        case LN_READY:
            if (!stopped) {
                LN.state = LN_RUN; s_ln_t0 = now; s_ln_dist = 0; LN.peak_kw = NAN; LN.trap_mph = NAN;
                for (int i = 0; i < LN_N; i++) LN.last[i] = NAN;
            }
            break;
        case LN_RUN: {
            float t = (now - s_ln_t0) / 1e6f;
            LN.elapsed = t;
            if (dt > 0 && dt < 2) s_ln_dist += mph * dt / 3600.0f;
            if (!isnan(kw) && (isnan(LN.peak_kw) || kw > LN.peak_kw)) LN.peak_kw = kw;
            for (int i = 0; i < 3; i++) if (isnan(LN.last[i]) && mph >= k_ln_mph[i]) LN.last[i] = t;
            if (isnan(LN.last[LN_8TH]) && s_ln_dist >= 0.125f) { LN.last[LN_8TH] = t; LN.trap_mph = mph; }
            bool all = true;
            for (int i = 0; i < LN_N; i++) if (isnan(LN.last[i])) all = false;
            if (all || stopped || t > 60) {
                bool chg = false;
                for (int i = 0; i < LN_N; i++)
                    if (!isnan(LN.last[i]) && (isnan(LN.best[i]) || LN.last[i] < LN.best[i])) { LN.best[i] = LN.last[i]; chg = true; }
                if (chg) {
                    nvs_handle_t h;
                    if (nvs_open("hud349", NVS_READWRITE, &h) == ESP_OK) { launch_nvs_t b; memcpy(b.best, LN.best, sizeof b.best); nvs_set_blob(h, "launch", &b, sizeof b); nvs_commit(h); nvs_close(h); }
                }
                LN.state = LN_DONE; s_ln_stop_since = 0;
            }
            break;
        }
        }
    }

    /* ---- ride log ---- */
    if (!isnan(mph)) {
        if (!s_ride_on && mph > 3.0f) {
            memset(&s_cur, 0, sizeof s_cur);
            time_t tn = time(NULL);
            s_cur.epoch = tn > 1700000000 ? (uint32_t)tn : 0;
            s_cur.min_v = NAN; s_cur.peak_mot_c = NAN; s_cur.peak_esc_c = NAN; s_cur.peak_kw = 0;
            s_ride_wh0 = E.wh_used - E.wh_regen; s_ride_mi0 = E.miles; s_ride_moving = 0; s_ride_on = true; s_ride_idle_since = 0;
        }
        if (s_ride_on) {
            if (mph > 1.0f && dt > 0 && dt < 2) { s_ride_moving += dt; s_ride_idle_since = 0; }
            else if (!s_ride_idle_since) s_ride_idle_since = now;
            if (mph > s_cur.top_mph) s_cur.top_mph = mph;
            if (!isnan(kw) && kw > s_cur.peak_kw) s_cur.peak_kw = kw;
            up_max(&s_cur.peak_mot_c, d->motor_temp_c);
            up_max(&s_cur.peak_esc_c, d->ctrl_temp_c);
            up_min(&s_cur.min_v, d->pack_volts);
            if (s_ride_idle_since && now - s_ride_idle_since > 120000000) stats_ride_end();
        }
    }

    feed1(&s_boot, d, kw, dt, NULL);
    feed1(&s_all, d, kw, dt, &s_dirty);
    if (s_dirty && now - s_saved_us > 60000000) { s_saved_us = now; save(); }
}

const hud_stats_t *stats_boot(void) { return &s_boot; }
const hud_stats_t *stats_all(void) { return &s_all; }
void stats_clear(bool all_time)
{
    if (all_time) { blank(&s_all); save(); }
    else blank(&s_boot);
}

const hud_energy_t *stats_energy(void) { return &E; }
const hud_launch_t *stats_launch(void) { return &LN; }
void stats_launch_clear_best(void)
{
    for (int i = 0; i < LN_N; i++) LN.best[i] = NAN;
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READWRITE, &h) == ESP_OK) { nvs_erase_key(h, "launch"); nvs_commit(h); nvs_close(h); }
}
void stats_ride_end(void)
{
    if (!s_ride_on) return;
    s_ride_on = false;
    s_cur.miles = E.miles - s_ride_mi0;
    s_cur.seconds = (uint32_t)s_ride_moving;
    s_cur.wh = (E.wh_used - E.wh_regen) - s_ride_wh0;
    s_cur.avg_mph = s_ride_moving > 5 ? s_cur.miles / (s_ride_moving / 3600.0f) : NAN;
    s_cur.whpm = s_cur.miles > 0.05f ? s_cur.wh / s_cur.miles : NAN;
    if (s_cur.miles < 0.1f || !s_rides) return;   /* too short to keep */
    s_rides->r[s_rides->head] = s_cur;
    s_rides->head = (s_rides->head + 1) % RIDES_MAX;
    if (s_rides->n < RIDES_MAX) s_rides->n++;
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READWRITE, &h) == ESP_OK) { nvs_set_blob(h, "rides", s_rides, sizeof *s_rides); nvs_commit(h); nvs_close(h); }
}
int stats_rides(hud_ride_t *out, int max)
{
    int k = 0;
    if (s_ride_on && k < max) {   /* the ride in progress first */
        hud_ride_t c = s_cur;
        c.miles = E.miles - s_ride_mi0; c.seconds = (uint32_t)s_ride_moving; c.wh = (E.wh_used - E.wh_regen) - s_ride_wh0;
        c.avg_mph = s_ride_moving > 5 ? c.miles / (s_ride_moving / 3600.0f) : NAN;
        c.whpm = c.miles > 0.05f ? c.wh / c.miles : NAN;
        out[k++] = c;
    }
    for (uint32_t i = 0; s_rides && i < s_rides->n && k < max; i++) out[k++] = s_rides->r[(s_rides->head + RIDES_MAX - 1 - i) % RIDES_MAX];
    return k;
}
void stats_rides_clear(void)
{
    if (s_rides) memset(s_rides, 0, sizeof *s_rides);
    nvs_handle_t h;
    if (nvs_open("hud349", NVS_READWRITE, &h) == ESP_OK) { nvs_erase_key(h, "rides"); nvs_commit(h); nvs_close(h); }
}
void stats_energy_clear(void)
{
    float pw = E.pack_wh;
    memset(&E, 0, sizeof E);
    E.whpm_trip = E.whpm_mile = E.whpm_now = E.wh_left = E.range_mi = E.best_0_30_boot = E.avg_mph = NAN;
    E.pack_wh = pw; E.best_0_30_all = s_en.best_0_30;
    s_ring_n = 0; s_ring_i = 0; s_last_ring_mi = 0; s_moving_s = 0;
}

bool stats_ride_active(void) { return s_ride_on; }
