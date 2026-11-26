#pragma once
/* Shared UI helpers for the 3.49" strip.
 *
 * Tap guard (Kevin 2026-11-16: "jumps into settings and right back out when my thumb
 * bounces"): every screen/page change arms a 600 ms guard; button handlers ignore
 * touches inside it, so a slow or bouncing thumb can't hit the next screen's button. */
#include <stdbool.h>
#include "lvgl.h"

#define UI_TAP_GUARD_MS 600

extern uint32_t g_ui_guard_until;

static inline void ui_guard(void) { g_ui_guard_until = lv_tick_get() + UI_TAP_GUARD_MS; }
static inline bool ui_tap_ok(void) { return (int32_t)(lv_tick_get() - g_ui_guard_until) >= 0; }
/* load a screen and arm the guard */
static inline void ui_load(lv_obj_t *scr) { ui_guard(); lv_scr_load(scr); }
