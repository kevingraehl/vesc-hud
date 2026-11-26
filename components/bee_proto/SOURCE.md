# bee_proto: shared protocol layer (copies, do not edit here)

These files are byte-for-byte copies of the P4 Bright HUD modules, so every BeeDash HUD screen
(4.3" P4, 3.49" widescreen, and later 3.5" / 1.47") decodes controllers the same way.

- Source: `ESP32 Hardware/ESP32 Display/P4 Bright HUD/main/`
- Copied: 2026-11-16 from P4 commit `93e660e` (working tree clean for these files)
- `ble_beelatch.c/.h` = P4 commit `f9af4bf` (skip BeeLatches with no bike data on auto, `beelatch_bike_live()`), verified byte-identical.
- `ble_vesc.c/.h` re-copied 2026-11-16 at P4 commit `8a24786` (0.0 °C = no sensor; TORP auto-pick down to -97 dBm)
- `ble_fardriver.c` re-copied 2026-11-18 at P4 commit `134c34d` (saved dongle matched by name at any RSSI, -97 dBm floor, 10 s connect timeout, temps held 15 s); `.h` unchanged
- `ble_fardriver.c/.h` re-copied 2026-11-25 at P4 commit `fdedf5d` (runtime speed cal `fardriver_set_speed_cal()`, `fardriver_raw_speed()`); the app now passes constant Kconfig defaults and sets wheel/poles at runtime
- `telemetry.c/.h` + `ble_beelatch.c` re-copied 2026-11-18 at P4 commit `43fa3b3` (BeeLatch v3: throttle_pct, traction_on/level, turbo, check_engine, fault_codes[8] provisional); `ble_beelatch.h` unchanged
- Checksums: `SHA256SUMS` (run `shasum -a 256 -c SHA256SUMS` here; a mismatch means someone edited a copy)

| File | Owner chat (send fixes there, not here) |
|---|---|
| `ble_vesc.c/.h` | VESC protocol chat |
| `ble_fardriver.c/.h` | Fardriver protocol chat |
| `ble_ant.c/.h` | ANT BMS protocol chat |
| `ble_beelatch.c/.h` (also the shared GATT callback hub) | BeeLatch protocol chat (local_72d9037b-472a-436e-8325-1d212bab5184) |
| `telemetry.c/.h`, `ble_scan.h`, `net_ota.h`, `ble_charger.h` | 4.3" HUD chat |

To refresh: copy the same files from P4 again, update the commit above and `SHA256SUMS`, rebuild every app.

Each app supplies the board glue behind these headers: `ble_scan.c` (radio bring-up), `net_ota.c`
(Wi-Fi + OTA), `settings.h` + `settings()` (telemetry.c reads `settings()->demo`), charger stubs if
the board has no charger page, and the `CONFIG_HUD_VESC_*` / `CONFIG_HUD_FARDRIVER_*` Kconfig values.

Next step (needs the P4 chat's OK): make P4 compile from this folder too, so there is one copy.
