#pragma once
#include <stdbool.h>
/* Bench Wi-Fi + OTA over HTTP (dev builds). See net_ota.c. */
void        net_start(void);
bool        net_up(void);
const char *net_ip(void);          /* "" until connected */
int         net_ota_progress(void);   /* -1 idle, 0..100 while receiving */

/* Wi-Fi setup (CONNECTIONS page). The network is saved in NVS; with nothing
 * saved, the bench Kconfig network is used. */
typedef struct { char ssid[33]; int rssi; bool open; } net_ap_t;
void        net_scan(void);                      /* async; results via net_scan_results() */
bool        net_scanning(void);
int         net_scan_results(net_ap_t *out, int max);   /* strongest first, one row per name */
void        net_join(const char *ssid, const char *pass);   /* saves and joins */
const char *net_ssid(void);                      /* "" = no network set */
int         net_rssi(void);                      /* 0 = not joined */
bool        net_fixed_ip(void);                  /* using the saved address (DHCP failed) */
const char *net_status(void);                    /* short words for the UI */
