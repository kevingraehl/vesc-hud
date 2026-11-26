#include "theme.h"
#include <string.h>
#include "settings.h"

hud_theme_t T;
#define H(x) lv_color_hex(x)
void theme_load(void)
{
    if (settings()->day)
        T = (hud_theme_t){ H(0xF4F7F2), H(0xFFFFFF), H(0xE7EDF0), H(0x071014), H(0x43545F), H(0x71808A), H(0xCBD5DA),
                           H(0x006BD6), H(0xB97800), H(0x138A45), H(0xB85C00), H(0xC62828), H(0x71808A), H(0xC62828),
                           H(0x6E9E19), true };
    else
        T = (hud_theme_t){ H(0x050708), H(0x11171C), H(0x18232B), H(0xF7F9FA), H(0x9BAAB5), H(0x61727D), H(0x263943),
                           H(0x28A8FF), H(0xFFD400), H(0x35D66F), H(0xFF9F1A), H(0xFF3B30), H(0x7D8B95), H(0xFF3B30),
                           H(0x9DDF3B), false };
}

lv_color_t theme_batt(float p)
{
    if (isnan(p)) return T.muted;
    if (p < 20.0f) return T.hot;
    if (p >= 100.0f) return T.ok;
    if (p >= 50.0f) return lv_color_mix(T.ok, T.batt50, (uint8_t)((p - 50.0f) / 50.0f * 255));
    return lv_color_mix(T.batt50, T.power, (uint8_t)((p - 20.0f) / 30.0f * 255));
}
lv_color_t theme_temp(float c, float warn, float hot)
{
    if (isnan(c)) return T.muted;
    return c >= hot ? T.hot : c >= warn ? T.amber : T.text;
}

lv_obj_t *th_label(lv_obj_t *p, int x, int y, int w, int h, const lv_font_t *f, lv_color_t c, lv_text_align_t a, const char *t)
{
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_pos(l, x, y);
    lv_obj_set_size(l, w, h);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_obj_set_style_text_align(l, a, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_label_set_text(l, t ? t : "");
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}
lv_obj_t *th_card(lv_obj_t *p, int x, int y, int w, int h, lv_color_t fill, int radius)
{
    lv_obj_t *o = lv_obj_create(p);
    lv_obj_remove_style_all(o);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, fill, 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_set_style_border_width(o, 1, 0);
    lv_obj_set_style_border_color(o, T.outline, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}
lv_obj_t *th_bar(lv_obj_t *p, int x, int y, int w, int h)
{
    lv_obj_t *b = lv_bar_create(p);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_bar_set_range(b, 0, 100);
    lv_obj_set_style_bg_color(b, T.outline, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(b, h / 2, LV_PART_MAIN);
    lv_obj_set_style_radius(b, h / 2, LV_PART_INDICATOR);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_CLICKABLE);
    return b;
}
void th_bar_set(lv_obj_t *b, int pct, lv_color_t c)
{
    if (!b) return;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (lv_bar_get_value(b) != pct) lv_bar_set_value(b, pct, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(b, c, LV_PART_INDICATOR);
}
void th_set(lv_obj_t *l, const char *t)
{
    if (!l) return;
    if (strcmp(lv_label_get_text(l), t)) lv_label_set_text(l, t);
}
void th_unknown(lv_obj_t *l)
{
    if (!l) return;
    th_set(l, "--");
    lv_obj_set_style_text_color(l, T.muted, 0);
}
float th_temp_unit(float c) { return settings()->temp_f ? c * 1.8f + 32.0f : c; }
lv_obj_t *th_value(lv_obj_t *p, int x, int y, int w, int h, const lv_font_t *f, lv_color_t c, lv_text_align_t a)
{
    lv_font_glyph_dsc_t g;
    int top = 0, gh = (int)(lv_font_get_line_height(f) * 0.7f);
    if (lv_font_get_glyph_dsc(f, &g, '8', 0)) {
        gh = g.box_h;
        top = (lv_font_get_line_height(f) - f->base_line) - (g.box_h + g.ofs_y);
    }
    lv_obj_t *l = lv_label_create(p);
    lv_obj_set_width(l, w);
    lv_obj_set_pos(l, x, y + (h - gh) / 2 - top);
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, c, 0);
    lv_obj_set_style_text_align(l, a, 0);
    lv_label_set_long_mode(l, LV_LABEL_LONG_CLIP);
    lv_label_set_text(l, "--");
    lv_obj_clear_flag(l, LV_OBJ_FLAG_CLICKABLE);
    return l;
}
