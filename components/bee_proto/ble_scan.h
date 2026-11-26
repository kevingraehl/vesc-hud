#pragma once
/*
 * BLE bring-up + scanner.
 *
 * Bluedroid runs on the P4; the radio is the onboard ESP32-C6, reached through
 * esp_hosted's HCI-over-SDIO link. This is the first thing to prove on real
 * hardware before any controller protocol (VESC / Fardriver / EBMX) is ported.
 */
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define BLE_SCAN_MAX_DEVICES 32

typedef struct {
    uint8_t addr[6];
    char    name[32];   /* empty string if the device advertises no name */
    int     rssi;
    uint8_t addr_type;  /* esp_ble_addr_type_t, needed to connect */
    bool    torp;       /* advertises the TORP controller service */
    bool    nus;        /* advertises the Nordic UART service (stock VESC / VESC Express BLE) */
    bool    emg;        /* advertises the EMG service UUID or an EMG name */
} ble_found_t;

esp_err_t ble_init(void);                 /* open hosted HCI, init + enable Bluedroid */
bool      ble_ready(void);
esp_err_t ble_scan_start(uint32_t seconds);
bool      ble_scan_running(void);
int       ble_scan_results(ble_found_t *out, int max);  /* returns count, sorted by RSSI */
void      ble_scan_stop(void);
void      ble_pause(bool p);   /* OTA: stop scanning; managers stay idle while paused */
