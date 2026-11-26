#include "settings.h"
#include "telemetry.h"

#include <math.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"

/* Demo data is suppressed while a real backend has published within this window. */
#define REAL_BACKEND_HOLD_MS 3000

static SemaphoreHandle_t s_lock;
static telemetry_t s_current;
static uint32_t s_last_real_ms;
static bool s_any_real;

void telemetry_blank(telemetry_t *t, const char *source)
{
    *t = (telemetry_t){
        .source = source,
        .link = LINK_DOWN,
        .speed_mph = NAN,
        .battery_pct = NAN,
        .pack_volts = NAN,
        .battery_amps = NAN,
        .watts = NAN,
        .motor_temp_c = NAN,
        .ctrl_temp_c = NAN,
        .pack_temp_c = NAN,
        .phase_amps = NAN,
        .gear = GEAR_UNKNOWN,
        .kickstand_down = -1,
        .ready = -1,
        .key_on = -1,
        .throttle_pct = -1,
        .traction_on = -1,
        .turbo = -1,
        .check_engine = -1,
    };
    for (int i = 0; i < TELEM_MAX_TEMPS; i++) t->temps_c[i] = NAN;
}

void telemetry_init(void)
{
    s_lock = xSemaphoreCreateMutex();
    telemetry_blank(&s_current, "NONE");
}

static bool is_demo(const telemetry_t *t)
{
    return t->source && strcmp(t->source, "DEMO") == 0;
}

void telemetry_publish(const telemetry_t *t)
{
    uint32_t now = esp_log_timestamp();
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (is_demo(t) && s_any_real && (now - s_last_real_ms) < REAL_BACKEND_HOLD_MS) {
        xSemaphoreGive(s_lock);
        return;     /* a real vehicle is talking; never mix in fake numbers */
    }
    /* Two live sources (CAN, BeeLatch): a source reporting "no link" must not
     * wipe fresh data from the other one. CAN wins when both are live (the
     * BeeLatch backend checks that before publishing). */
    if (t->link != LINK_UP && s_current.link == LINK_UP && s_current.source && t->source &&
        strcmp(s_current.source, t->source) != 0 && now - s_current.updated_ms < 2000) {
        xSemaphoreGive(s_lock);
        return;
    }
    if (!is_demo(t)) {
        s_any_real = true;
        s_last_real_ms = now;
    }
    s_current = *t;
    s_current.updated_ms = now;
    xSemaphoreGive(s_lock);
}

void telemetry_get(telemetry_t *out)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *out = s_current;
    xSemaphoreGive(s_lock);
}

/* ---- Demo backend: sweeps values so layout and redraw speed can be judged ---- */

static void demo_task(void *arg)
{
    float t = 0;
    bool was = false;
    for (;;) {
        telemetry_t d;
        if (!settings()->demo) {          /* DEMO MODE off: say so once, then stay quiet */
            if (was) { telemetry_blank(&d, "DEMO"); d.link = LINK_DOWN; telemetry_publish(&d); was = false; }
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }
        was = true;
        telemetry_blank(&d, "DEMO");
        d.link = LINK_UP;
        d.speed_mph = 30.0f + 30.0f * sinf(t * 0.35f);
        d.battery_pct = 50.0f + 50.0f * cosf(t * 0.05f);
        d.pack_volts = 72.0f + 6.0f * cosf(t * 0.05f);
        d.battery_amps = 60.0f + 60.0f * sinf(t * 0.7f);
        d.watts = d.pack_volts * d.battery_amps;
        d.motor_temp_c = 55.0f + 10.0f * sinf(t * 0.1f);
        d.ctrl_temp_c = 40.0f + 5.0f * sinf(t * 0.08f);
        d.pack_temp_c = 30.0f + 4.0f * sinf(t * 0.06f);
        d.n_cells = 20;
        int hi = 0, lo = 99999;
        for (int i = 0; i < d.n_cells; i++) {
            int mv = 3600 + (int)(20 * sinf(t * 0.2f)) + ((i * 7) % 13) - (i == 13 ? 28 : 0);
            d.cell_mv[i] = (uint16_t)mv;
            if (mv > hi) hi = mv;
            if (mv < lo) lo = mv;
        }
        d.cell_high_mv = hi;
        d.cell_low_mv = lo;
        d.n_temps = 5;
        for (int i = 0; i < 5; i++) d.temps_c[i] = 28.0f + i + 4.0f * sinf(t * 0.06f);
        d.gear = GEAR_SPORT;
        d.kickstand_down = 0;
        d.ready = 1;
        d.key_on = 1;
        telemetry_publish(&d);
        t += 0.05f;
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void demo_backend_start(void)
{
    xTaskCreate(demo_task, "demo_backend", 3072, NULL, 4, NULL);
}
