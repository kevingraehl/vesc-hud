#pragma once
/* Theme tokens for every page (ChatGPT UI spec 2026-11-25, section 2). theme_load() picks
 * night or day from settings()->day; pages are rebuilt when it changes. */
#include <stdbool.h>
#include <math.h>
#include "lvgl.h"

typedef struct {
    lv_color_t bg, surface, surface2, text, secondary, muted, outline, blue, power, ok, amber, hot, search, off;
    lv_color_t batt50;   /* battery colour at 50 % */
    bool day;
} hud_theme_t;
extern hud_theme_t T;
void theme_load(void);

lv_color_t theme_batt(float pct);                      /* 100 OK -> 50 lime -> 20 power, <20 hot */
lv_color_t theme_temp(float c, float warn, float hot); /* TEXT / AMBER / HOT */
#define ESC_WARN_C 70.0f
#define ESC_HOT_C  85.0f
#define MOT_WARN_C 100.0f
#define MOT_HOT_C  120.0f

/* layout helpers: a label in a fixed box, clipped, aligned left/center/right */
lv_obj_t *th_label(lv_obj_t *p, int x, int y, int w, int h, const lv_font_t *f, lv_color_t c, lv_text_align_t a, const char *t);
lv_obj_t *th_card(lv_obj_t *p, int x, int y, int w, int h, lv_color_t fill, int radius);
lv_obj_t *th_bar(lv_obj_t *p, int x, int y, int w, int h);   /* track; set value 0..100 */
void      th_bar_set(lv_obj_t *bar, int pct, lv_color_t c);
/* set text only if it changed (less redraw), and "--" in MUTED for unknown */
void th_set(lv_obj_t *l, const char *t);
void th_unknown(lv_obj_t *l);
float th_temp_unit(float c);    /* C -> C or F per settings */
/* value label whose digit '8' is vertically centred in the box (x,y,w,h); width fixed, height auto */
lv_obj_t *th_value(lv_obj_t *p, int x, int y, int w, int h, const lv_font_t *f, lv_color_t c, lv_text_align_t a);
