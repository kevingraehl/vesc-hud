/*
 * BLUETOOTH page (Kevin, 2026-11-16): every device heard, strongest first, with dBm and
 * what it is. ONE tap on a row connects through the right client and saves it (no
 * signal limit: Kevin's TORP was heard at -85..-88 dBm, under the -80 auto-pick floor).
 * Tapping a controller also switches the controller mode to match. FORGET drops every
 * saved device. TORP PIN opens a number pad for the TORP password (vesc_set_password()).
 *
 *   [SCAN]    | FARDRIVER  YuanQu-1234        -71 dBm  connected |
 *   [FORGET]  | TORP       TORP-0042          -86 dBm            |
 *   [TORP PIN]| BMS        ANT-BLE22PHUB      -73 dBm  saved     |
 *   [BACK]    | (scrolls)                                        |
 */
#include "ui_ble.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "esp_timer.h"
#include "settings.h"
#include "ui_common.h"
#include "ui_pages.h"
#include "ble_scan.h"
#include "ble_beelatch.h"
#include "ble_ant.h"
#include "ble_vesc.h"
#include "ble_fardriver.h"

#define C_BG     lv_color_hex(0x000000)
#define C_BTN    lv_color_hex(0x1c2530)
#define C_ROW    lv_color_hex(0x10161e)
#define C_TEXT   lv_color_hex(0xffffff)
#define C_MUTED  lv_color_hex(0x7d8794)
#define C_YELLOW lv_color_hex(0xffd400)
#define C_GREEN  lv_color_hex(0x33d17a)

enum { K_OTHER = 0, K_FARDRIVER, K_TORP, K_VESC, K_BEELATCH, K_ANT };
static const char *k_kind[] = { "", "FARDRIVER", "TORP", "VESC", "BEELATCH", "BMS" };

#define MAXDEV 24
typedef struct { ble_found_t d; int kind; int64_t seen_us; } dev_t_;
static dev_t_ s_dev[MAXDEV];
static int s_ndev;

static lv_obj_t *s_scr, *s_back_to, *s_list, *s_msg;
static lv_obj_t *s_rows[MAXDEV];
static lv_timer_t *s_timer;
static ble_found_t s_pending;          /* tapped while that client was busy: connect when idle */
static int s_pending_kind;
static int64_t s_pending_until;

/* number pad */
static lv_obj_t *s_pad, *s_pad_val;
static char s_pin[11];

static int kind_of(const ble_found_t *d)
{
    if (fardriver_name_match(d->name)) return K_FARDRIVER;
    if (d->torp || strcasestr(d->name, "torp")) return K_TORP;
    if (strncmp(d->name, "BeeLatch", 8) == 0) return K_BEELATCH;
    if (strncmp(d->name, "ANT-", 4) == 0) return K_ANT;
    if (vesc_name_match(d->name) || (d->nus && !d->emg)) return K_VESC;
    return K_OTHER;
}

static bool is_connected(int k, const uint8_t *addr)
{
    (void)addr;   /* clients expose names, not addresses: match by kind + name below */
    switch (k) {
    case K_FARDRIVER: return fardriver_state() == FD_CONNECTED;
    case K_TORP: case K_VESC: return vesc_state() == VESC_CONNECTED;
    case K_BEELATCH: return beelatch_state() == BL_CONNECTED;
    case K_ANT: return ant_state() == ANT_CONNECTED;
    default: return false;
    }
}

static const char *client_name(int k)
{
    switch (k) {
    case K_FARDRIVER: return fardriver_name();
    case K_TORP: case K_VESC: return vesc_name();
    case K_BEELATCH: return beelatch_name();
    case K_ANT: return ant_name();
    default: return "";
    }
}

static bool client_idle(int k)
{
    switch (k) {
    case K_FARDRIVER: return fardriver_state() == FD_IDLE;
    case K_TORP: case K_VESC: return vesc_state() == VESC_IDLE;
    case K_BEELATCH: return beelatch_state() == BL_IDLE;
    case K_ANT: return ant_state() == ANT_IDLE;
    default: return true;
    }
}

static void client_drop(int k)
{
    switch (k) {
    case K_FARDRIVER: fardriver_disconnect(); break;
    case K_TORP: case K_VESC: vesc_disconnect(); break;
    case K_BEELATCH: beelatch_disconnect(); break;
    case K_ANT: ant_disconnect(); break;
    default: break;
    }
}

static void client_connect(int k, const ble_found_t *d)
{
    switch (k) {
    case K_FARDRIVER: fardriver_connect(d); break;
    case K_TORP: case K_VESC: vesc_connect(d); break;
    case K_BEELATCH: beelatch_connect(d); break;
    case K_ANT: ant_connect(d); break;
    default: break;
    }
}

static void merge_scan(void)
{
    static ble_found_t f[BLE_SCAN_MAX_DEVICES];
    int n = ble_scan_results(f, BLE_SCAN_MAX_DEVICES);
    int64_t now = esp_timer_get_time();
    for (int i = 0; i < n; i++) {
        int j;
        for (j = 0; j < s_ndev; j++) if (!memcmp(s_dev[j].d.addr, f[i].addr, 6)) break;
        if (j == s_ndev) {
            if (s_ndev == MAXDEV) continue;
            s_ndev++;
            s_dev[j].d = f[i];
        } else {
            char keep[32];
            snprintf(keep, sizeof keep, "%s", s_dev[j].d.name);
            s_dev[j].d = f[i];
            if (!f[i].name[0]) snprintf(s_dev[j].d.name, sizeof s_dev[j].d.name, "%s", keep);
        }
        s_dev[j].kind = kind_of(&s_dev[j].d);
        s_dev[j].seen_us = now;
    }
    /* drop devices not heard for 30 s; sort: known kinds first, then strongest */
    for (int j = 0; j < s_ndev; j++)
        if (now - s_dev[j].seen_us > 30000000) { s_dev[j] = s_dev[--s_ndev]; j--; }
    for (int a = 0; a < s_ndev; a++)
        for (int b = a + 1; b < s_ndev; b++) {
            bool ka = s_dev[a].kind != K_OTHER, kb = s_dev[b].kind != K_OTHER;
            if (kb > ka || (kb == ka && s_dev[b].d.rssi > s_dev[a].d.rssi)) { dev_t_ t = s_dev[a]; s_dev[a] = s_dev[b]; s_dev[b] = t; }
        }
}

static void row_tap(lv_event_t *e);

static void draw_rows(void)
{
    for (int i = 0; i < MAXDEV; i++) {
        lv_obj_t *r = s_rows[i];
        if (i >= s_ndev) { lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN); continue; }
        lv_obj_clear_flag(r, LV_OBJ_FLAG_HIDDEN);
        dev_t_ *d = &s_dev[i];
        const char *nm = d->d.name[0] ? d->d.name : "(no name)";
        bool here = d->kind != K_OTHER && is_connected(d->kind, d->d.addr) && !strcmp(client_name(d->kind), nm);
        bool saved = d->kind != K_OTHER && !here && client_name(d->kind)[0] && !strcmp(client_name(d->kind), nm);
        lv_label_set_text_fmt(lv_obj_get_child(r, 0), "%-9s %s", k_kind[d->kind], nm);
        bool nobike = here && d->kind == K_BEELATCH && !beelatch_bike_live();
        lv_label_set_text_fmt(lv_obj_get_child(r, 1), "%d dBm%s", d->d.rssi,
                              nobike ? "  CONNECTED - NO BIKE DATA" : here ? "  CONNECTED" : saved ? "  saved" : "");
        lv_obj_set_style_text_color(lv_obj_get_child(r, 0), d->kind == K_OTHER ? C_MUTED : C_TEXT, 0);
        lv_obj_set_style_text_color(lv_obj_get_child(r, 1), nobike ? C_YELLOW : here ? C_GREEN : C_MUTED, 0);
        lv_obj_set_style_bg_color(r, here ? lv_color_hex(0x123020) : C_ROW, 0);
    }
}

static void tick(lv_timer_t *t)
{
    if (lv_scr_act() != s_scr) return;
    merge_scan();
    if (!ble_scan_running() && ble_ready()) ble_scan_start(4);   /* keep the list fresh while open */
    if (s_pending_kind) {
        if (client_idle(s_pending_kind)) { client_connect(s_pending_kind, &s_pending); s_pending_kind = 0; }
        else if (esp_timer_get_time() > s_pending_until) { lv_label_set_text(s_msg, "could not free the link, tap again"); s_pending_kind = 0; }
    }
    draw_rows();
}

static void row_tap(lv_event_t *e)
{
    if (!ui_tap_ok()) return;
    int i = (int)(intptr_t)lv_event_get_user_data(e);
    if (i >= s_ndev) return;
    dev_t_ *d = &s_dev[i];
    if (d->kind == K_OTHER) { lv_label_set_text(s_msg, "not a controller, BMS or BeeLatch"); return; }
    hud_settings_t *st = settings();
    int want = d->kind == K_FARDRIVER ? BIKE_FARDRIVER : d->kind == K_TORP ? BIKE_TORP :
               d->kind == K_VESC ? BIKE_VESC : d->kind == K_BEELATCH ? BIKE_SURRON : -1;
    if (want >= 0) st->bike = (uint8_t)want;
    settings_save();
    if (d->kind == K_ANT) {           /* ANT BMS lives on its own page, never alongside a controller */
        ui_pages_open_bms();
    } else {
        hud_set_bms_mode(false);
        hud_apply_modes(true);
    }
    lv_label_set_text_fmt(s_msg, "connecting to %s", d->d.name[0] ? d->d.name : "device");
    if (client_idle(d->kind)) {
        client_connect(d->kind, &d->d);
    } else {                          /* busy with another device: drop it, connect when free */
        client_drop(d->kind);
        s_pending = d->d;
        s_pending_kind = d->kind;
        s_pending_until = esp_timer_get_time() + 6000000;
    }
}

static void on_scan(lv_event_t *e) { if (!ui_tap_ok()) return; s_ndev = 0; ble_scan_stop(); lv_label_set_text(s_msg, "scanning"); }
static void on_back(lv_event_t *e) { if (!ui_tap_ok()) return; ui_pages_go_setup(); }   /* SETUP may have been rebuilt (theme) */
lv_obj_t *ui_ble_screen(void) { return s_scr; }
/* FORGET is destructive -> family rule (UI lead 2026-11-18): needs a second tap.
 * First tap arms it (red, "TAP AGAIN") for 3 s; a second tap 0.4..3 s later forgets.
 * The 0.4 s floor stops one bouncing touch from counting as two. */
static uint32_t s_forget_armed_at;
static lv_obj_t *s_forget_btn;
static void forget_disarm(lv_timer_t *t)
{
    if (t) lv_timer_del(t);
    s_forget_armed_at = 0;
    if (!s_forget_btn) return;
    lv_obj_set_style_bg_color(s_forget_btn, C_BTN, 0);
    lv_label_set_text(lv_obj_get_child(s_forget_btn, 0), "FORGET");
}
static void on_forget(lv_event_t *e)
{
    if (!ui_tap_ok()) return;
    s_forget_btn = lv_event_get_target(e);
    uint32_t since = s_forget_armed_at ? lv_tick_elaps(s_forget_armed_at) : UINT32_MAX;
    if (since < 400) return;                       /* same touch bouncing */
    if (since <= 3000) {
        fardriver_forget(); vesc_forget(); beelatch_forget(); ant_forget();
        lv_label_set_text(s_msg, "forgot all saved devices");
        forget_disarm(NULL);
        return;
    }
    s_forget_armed_at = lv_tick_get();
    if (!s_forget_armed_at) s_forget_armed_at = 1;
    lv_obj_set_style_bg_color(s_forget_btn, lv_color_hex(0x8a1f1f), 0);
    lv_label_set_text(lv_obj_get_child(s_forget_btn, 0), "TAP AGAIN");
    lv_label_set_text(s_msg, "tap FORGET again to forget all saved devices");
    lv_timer_t *t = lv_timer_create(forget_disarm, 3000, NULL);
    lv_timer_set_repeat_count(t, 1);
}

/* ---- number pad: one row of digits, TORP password ---- */
static void pad_show(bool on)
{
    if (on) { ui_guard(); s_pin[0] = 0; lv_label_set_text(s_pad_val, "_"); lv_obj_clear_flag(s_pad, LV_OBJ_FLAG_HIDDEN); }
    else lv_obj_add_flag(s_pad, LV_OBJ_FLAG_HIDDEN);
}
static void on_pin(lv_event_t *e) { if (!ui_tap_ok()) return; pad_show(true); }
static void pad_key(lv_event_t *e)
{
    int k = (int)(intptr_t)lv_event_get_user_data(e);
    size_t n = strlen(s_pin);
    if (k == -1) { if (n) s_pin[n - 1] = 0; }
    else if (n < 10) { s_pin[n] = (char)('0' + k); s_pin[n + 1] = 0; }
    lv_label_set_text(s_pad_val, s_pin[0] ? s_pin : "_");
}
static void pad_ok(lv_event_t *e)
{
    if (!ui_tap_ok()) return;
    unsigned long long v = 0;
    for (const char *p = s_pin; *p; p++) v = v * 10 + (unsigned)(*p - '0');
    if (v > 0xFFFFFFFFull) { lv_label_set_text(s_pad_val, "too big"); s_pin[0] = 0; return; }
    vesc_set_password((uint32_t)v);   /* saved by the VESC client; reconnects with it */
    pad_show(false);
    lv_label_set_text_fmt(s_msg, v ? "TORP password saved" : "TORP password cleared");
}
static void pad_cancel(lv_event_t *e) { if (!ui_tap_ok()) return; pad_show(false); }

static lv_obj_t *btn(lv_obj_t *p, int x, int y, int w, int h, const char *txt, lv_event_cb_t cb, void *ud)
{
    lv_obj_t *b = lv_btn_create(p);
    lv_obj_set_pos(b, x, y);
    lv_obj_set_size(b, w, h);
    lv_obj_set_style_radius(b, 8, 0);
    lv_obj_set_style_shadow_width(b, 0, 0);
    lv_obj_set_style_bg_color(b, C_BTN, 0);
    lv_obj_t *l = lv_label_create(b);
    lv_obj_set_style_text_font(l, &lv_font_montserrat_20, 0);
    lv_label_set_text(l, txt);
    lv_obj_center(l);
    lv_obj_add_event_cb(b, cb, LV_EVENT_PRESSED, ud);   /* fires on touch-down: one tap, never two */
    return b;
}

void ui_ble_create(void)
{
    s_scr = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_scr, C_BG, 0);
    lv_obj_clear_flag(s_scr, LV_OBJ_FLAG_SCROLLABLE);

    btn(s_scr, 4, 4, 140, 38, "SCAN", on_scan, NULL);
    btn(s_scr, 4, 46, 140, 38, "FORGET", on_forget, NULL);
    btn(s_scr, 4, 88, 140, 38, "TORP PIN", on_pin, NULL);
    btn(s_scr, 4, 130, 140, 38, "BACK", on_back, NULL);

    s_list = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_list);
    lv_obj_set_pos(s_list, 150, 4);
    lv_obj_set_size(s_list, 486, 146);
    lv_obj_set_flex_flow(s_list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(s_list, 4, 0);
    lv_obj_set_scroll_dir(s_list, LV_DIR_VER);
    for (int i = 0; i < MAXDEV; i++) {
        lv_obj_t *r = lv_obj_create(s_list);
        lv_obj_remove_style_all(r);
        lv_obj_set_size(r, 480, 34);
        lv_obj_set_style_bg_opa(r, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(r, C_ROW, 0);
        lv_obj_set_style_radius(r, 6, 0);
        lv_obj_add_flag(r, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_clear_flag(r, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *a = lv_label_create(r);
        lv_obj_set_style_text_font(a, &lv_font_montserrat_14, 0);
        lv_obj_set_width(a, 250);
        lv_label_set_long_mode(a, LV_LABEL_LONG_DOT);
        lv_obj_align(a, LV_ALIGN_LEFT_MID, 8, 0);
        lv_obj_t *b = lv_label_create(r);
        lv_obj_set_style_text_font(b, &lv_font_montserrat_14, 0);
        lv_obj_align(b, LV_ALIGN_RIGHT_MID, -8, 0);
        /* rows scroll, so they act on CLICKED (a drag isn't a tap); still one tap */
        lv_obj_add_event_cb(r, row_tap, LV_EVENT_SHORT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
        s_rows[i] = r;
    }
    s_msg = lv_label_create(s_scr);
    lv_obj_set_style_text_font(s_msg, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_msg, C_YELLOW, 0);
    lv_obj_set_pos(s_msg, 152, 153);
    lv_label_set_text(s_msg, "tap a device to connect + save");

    /* number pad overlay */
    s_pad = lv_obj_create(s_scr);
    lv_obj_remove_style_all(s_pad);
    lv_obj_set_size(s_pad, 640, 172);
    lv_obj_set_style_bg_color(s_pad, C_BG, 0);
    lv_obj_set_style_bg_opa(s_pad, LV_OPA_COVER, 0);
    lv_obj_add_flag(s_pad, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *t = lv_label_create(s_pad);
    lv_obj_set_style_text_font(t, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(t, C_MUTED, 0);
    lv_label_set_text(t, "TORP PASSWORD (0 = none)");
    lv_obj_set_pos(t, 8, 8);
    s_pad_val = lv_label_create(s_pad);
    lv_obj_set_style_text_font(s_pad_val, &lv_font_montserrat_32, 0);
    lv_obj_set_style_text_color(s_pad_val, C_TEXT, 0);
    lv_obj_set_pos(s_pad_val, 8, 28);
    btn(s_pad, 380, 6, 120, 52, "CANCEL", pad_cancel, NULL);
    btn(s_pad, 508, 6, 128, 52, "OK", pad_ok, NULL);
    for (int i = 0; i < 10; i++) {                 /* 1 2 3 4 5 / 6 7 8 9 0 */
        int digit = (i + 1) % 10;
        char lbl[2] = { (char)('0' + digit), 0 };
        btn(s_pad, 4 + (i % 5) * 104, 64 + (i / 5) * 54, 98, 50, lbl, pad_key, (void *)(intptr_t)digit);
    }
    btn(s_pad, 524, 64, 112, 104, LV_SYMBOL_BACKSPACE, pad_key, (void *)(intptr_t)-1);
    lv_obj_add_flag(s_pad, LV_OBJ_FLAG_HIDDEN);

    s_timer = lv_timer_create(tick, 500, NULL);
}

void ui_ble_open(void)
{
    lv_obj_t *cur = lv_scr_act();
    if (cur != s_scr) s_back_to = cur;
    pad_show(false);
    merge_scan();
    draw_rows();
    ui_load(s_scr);
}

/* ---- Wi-Fi debug hooks (http://<ip>/ble): same list and same connect path as a tap ---- */
int ui_ble_remote_list(char *out, int n)
{
    static ble_found_t f[BLE_SCAN_MAX_DEVICES];
    int c = ble_scan_results(f, BLE_SCAN_MAX_DEVICES);
    int w = snprintf(out, n, "controller %s | fard %d vesc %d bl %d ant %d | scanning %d\n",
                     settings_bike_name(settings()->bike), fardriver_state(), vesc_state(),
                     beelatch_state(), ant_state(), ble_scan_running());
    for (int i = 0; i < c && w < n - 80; i++)
        w += snprintf(out + w, n - w, "%02X:%02X:%02X:%02X:%02X:%02X %4d dBm %-9s %s\n",
                      f[i].addr[0], f[i].addr[1], f[i].addr[2], f[i].addr[3], f[i].addr[4], f[i].addr[5],
                      f[i].rssi, k_kind[kind_of(&f[i])], f[i].name);
    return w;
}

const char *ui_ble_remote_connect(const char *name)
{
    static ble_found_t f[BLE_SCAN_MAX_DEVICES];
    int c = ble_scan_results(f, BLE_SCAN_MAX_DEVICES);
    for (int i = 0; i < c; i++) {
        if (strcasecmp(f[i].name, name)) continue;
        int k = kind_of(&f[i]);
        if (k == K_OTHER) return "not a known device";
        hud_settings_t *st = settings();
        int want = k == K_FARDRIVER ? BIKE_FARDRIVER : k == K_TORP ? BIKE_TORP :
                   k == K_VESC ? BIKE_VESC : k == K_BEELATCH ? BIKE_SURRON : -1;
        if (want >= 0) st->bike = (uint8_t)want;
        settings_save();
        hud_set_bms_mode(k == K_ANT);
        hud_apply_modes(true);
        if (!client_idle(k)) { client_drop(k); return "client busy: dropped its link, call again in 3 s"; }
        client_connect(k, &f[i]);
        return "connecting";
    }
    return "not in the last scan";
}

/* ---- Reconnect by name ------------------------------------------------------------
 * The Fardriver dongle changes its Bluetooth address (C0:03:C3:50:00:22 -> E0:05:32:9D:00:57
 * on 2026-11-16), so the clients' saved-address match never fires and the name auto-pick
 * skips it below -80 dBm. Remember the last controller's NAME and reconnect to it at any
 * signal while auto-connect is on. */
static int ctrl_kind_of_bike(int b)
{
    return b == BIKE_FARDRIVER ? K_FARDRIVER : b == BIKE_TORP ? K_TORP : b == BIKE_VESC ? K_VESC :
           b == BIKE_SURRON ? K_BEELATCH : K_OTHER;
}

static void reconnect_tick(lv_timer_t *t)
{
    hud_settings_t *st = settings();
    int k = ctrl_kind_of_bike(st->bike);
    if (k == K_OTHER || !st->bt_on || hud_bms_mode()) return;
    if (is_connected(k, NULL)) {                      /* remember who we're connected to */
        const char *nm = client_name(k);
        if (nm[0] && strcmp(nm, st->ctrl_name)) { snprintf(st->ctrl_name, sizeof st->ctrl_name, "%s", nm); settings_save(); }
        return;
    }
    if (!st->ctrl_name[0] && client_name(k)[0])      /* seed from the client's own saved name */
        snprintf(st->ctrl_name, sizeof st->ctrl_name, "%s", client_name(k));
    if (!st->auto_on || !st->ctrl_name[0] || !client_idle(k) || s_pending_kind) return;
    static ble_found_t f[BLE_SCAN_MAX_DEVICES];
    int c = ble_scan_results(f, BLE_SCAN_MAX_DEVICES);
    for (int i = 0; i < c; i++)
        if (!strcmp(f[i].name, st->ctrl_name) && kind_of(&f[i]) == k) { client_connect(k, &f[i]); return; }
}

void ui_ble_start_reconnect(void) { lv_timer_create(reconnect_tick, 2000, NULL); }
