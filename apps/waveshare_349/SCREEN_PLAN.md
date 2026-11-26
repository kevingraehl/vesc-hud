# BeeDash HUD 3.49" widescreen: plan (2026-11-16)

Board: Waveshare ESP32-S3-Touch-LCD-3.49, 640x172 landscape strip, AXS15231B over QSPI, touch on I2C
(0x3B), 16 MB flash, 8 MB octal PSRAM. https://www.waveshare.com/esp32-s3-touch-lcd-3.49.htm

Goal: a sellable 3.49" BeeDash HUD that reads **VESC, Fardriver and SURRON** (SURRON through BeeLatch over
Bluetooth, since this board has no CAN transceiver), plus ANT BMS. Read-only to every controller unless
Kevin OKs a write.

## What exists today (3 code bases for this one board)

| Code | Stack | Talks to | State |
|---|---|---|---|
| `!AI Projects/Dashboard Fardriver` | NimBLE, C++ | Fardriver ND72450B + ANT BMS | **Runs on Kevin's Hyper Bee now** (last build Oct 6). 3630-line UI, many pages. No Wi-Fi/OTA. Has regen *writes*. |
| `vesc-hud/apps/waveshare_349` (this folder) | Bluedroid, C | VESC (FOCBOX Unity fw 7.0) | Aug 20 build. Own `vesc_core`, ride profiles + manual throttle (writes). |
| `begode-waveshare` | Bluedroid, C | Begode EUC | Aug 1, stationary-verified only. |

## Decision: one protocol layer for every screen

Build a **new app, `vesc-hud/apps/bee_hud_349`**, and grow it. Don't grow any of the three above:

- The decoders come from the **P4 Bright HUD** (`ble_vesc.c`, `ble_fardriver.c`, `ble_ant.c`, `ble_beelatch.c`,
  `telemetry.c/.h`). They are Bluedroid + plain C and already handle VESC, TORP, Fardriver, ANT BMS and BeeLatch
  (SURRON). Every controller fills one `telemetry_t`; the UI only reads that, so the screen never knows which
  controller is attached.
- Bluedroid is required anyway: NimBLE dropped the VESC BLE link after ~6 s (see `vesc-hud/README.md`).
  The Hyper Bee build is NimBLE, so its BLE code can't be the shared base.
- P4's `ble_fardriver.c` was written *from* Kevin's NimBLE Hyper Bee code but has **never run on a real
  Fardriver**. The Hyper Bee is the perfect bench to verify it, which helps the 4.3" too.
- The Hyper Bee build stays untouched as the rollback image. Its look (main dash, battery bar, BMS pages)
  is the visual starting point for the new pages.

### How the shared files are kept

- Copied byte-for-byte into `vesc-hud/components/bee_proto/` with a `SOURCE.md` that records the P4 commit
  they came from. **No local edits.** A fix goes to the owning chat (VESC / Fardriver / ANT protocol chats),
  lands in P4, then gets re-copied. Later step: move them into one shared component both projects point at
  (needs the P4 chat's OK).
- Board-specific glue lives in the app, implementing the same headers:
  - `ble_scan.c`: S3 native radio (P4's version goes through the C6 over esp_hosted).
  - `net_ota.c`: bench Wi-Fi + HTTP OTA, same `net_ota.h` API.
  - `can_ultrabee` + `settings` stubs: no CAN on this board; settings cut down to what the strip uses.
- Controller numbers that are still Kconfig in P4 (pole pairs, wheel size, VESC empty/full volts) come from
  the app's `Kconfig.projbuild`, same names.

## Pages for a 640x172 strip (proposal; the UI lead chat decides)

Strip rules: one row of big numbers, read at a glance. Speed always largest, left of center. No page needs
scrolling while riding. Swipe left/right between ride pages; settings only when stopped.

1. **RIDE**: speed (huge) | power kW bar | battery % + volts | **motor temp + controller temp** (always on
   this page when the controller reports them; "--" otherwise) | gear/mode | link dot.
2. **BIG SPEED**: speed only, max contrast, plus battery % and the hotter of the two temps in a corner.
3. **BATTERY**: SOC bar across the strip, volts, amps, Wh used, cell high/low/spread (ANT BMS or BeeLatch).
4. **CELLS**: every cell group in a 2-row bar strip (ANT BMS / BeeLatch only; hidden if no cell data).
5. **TEMPS + FAULTS**: motor, controller, pack temps with peak-this-ride; controller fault text (Fardriver bits).
6. **CONNECT** (stopped only): bike picker (VESC / Fardriver / SURRON via BeeLatch / ANT BMS), scan list,
   forget device, Wi-Fi status + IP, firmware version.

Temps rule (Kevin's must-have): motor + controller temp show on page 1 whenever `telemetry_t` has them,
on every screen size. Red above a set limit.

## Build order (first pass)

1. Board bring-up in the new app: panel, touch, backlight, LVGL 8 (reuse `waveshare_349/main` BSP files).
2. Bench Wi-Fi (Harlee bench network, strongest AP + roam) + OTA at `http://<ip>/ota`; creds in
   `main/local_secrets.h` (git-ignored), stripped from shipping builds. Partition table: two 6 MB OTA slots.
3. Shared protocol copies + S3 glue; RIDE page bound to `telemetry_t`.
4. Back up the Hyper Bee's current flash to a `.bin`, flash the new build over USB, verify **live
   Fardriver data** (read-only) against the old dash numbers.
5. Then VESC on the bench, then BeeLatch (SURRON), then the rest of the pages from the UI lead.

## Open items

- UI lead to confirm page list + layout for the strip.
- SURRON on the Hyper Bee itself: its CAN isn't decoded yet (`Ultra Bee Can Bus/analysis/HYPER_BEE_*.md`);
  SURRON support here means Ultra Bee / LB2 through BeeLatch for now.
- Old Hyper Bee build writes regen settings to the Fardriver. The shared layer is read-only; regen writes
  need Kevin's OK before they come back.

## Status 2026-11-16 (first pass)

- New app `vesc-hud/apps/bee_hud_349` builds clean (0 warnings, 1.6 MB of a 6 MB OTA slot).
- Flashed over USB onto the 3.49 with MAC 20:6E:F1:9B:D6:D8. That board was running the DVR camera
  snapshot screen (`ChatGPT Codex/DVR JPEG Snapshot Cams LTS`), not the Hyper Bee dash. Kevin said to flash without a backup.
- Wi-Fi: joins Harlee (strongest AP), `http://<ip>/` status + upload page. OTA verified:
  `curl --data-binary @build/bee_hud_349.bin http://<ip>/ota` (~47 s), rebooted into ota_1.
- Live Bluetooth (read-only) verified: ANT BMS `ANT-BLE22PHUB` 14S 48.3 V 37 %, BeeLatch Pro connected.
- **Not yet verified:** a live Fardriver (Hyper Bee off/out of range), VESC on this board, and how the
  RIDE page looks on the glass (no camera here).

**Build with ESP-IDF 5.5.2** (`~/.espressif/v5.5.2/esp-idf`, python env `idf5.5_py3.14_env`), not `~/esp/esp-idf`
(v5.5): on v5.5 the S3 BT controller asserts `llc_llcp.c 489` during the PHY update right after connecting
to a VESC and the chip hangs (found by the 1.47 chat, 2026-11-16). Current builds already use 5.5.2.

## SETUP page (Kevin, 2026-11-16) - built
Open with the SETUP button (bottom right of RIDE) or a long-press anywhere. Controller picker
BEELATCH / FARDRIVER / VESC / TORP, BLUETOOTH on/off, ANT BMS on/off (these three apply after SAVE + RESTART),
wheel mm and pole pairs per controller, MPH/KM/H (these apply at once). Only the chosen controller's
Bluetooth client starts. Default is FARDRIVER + ANT BMS on. Verified in the serial log: Fardriver mode only
connects to the BMS, and the BeeLatch is no longer grabbed. Touch on the page itself hasn't been tested yet.
Chat roster for all HUD screens and protocols: side-session-notes/local_5763ca07-.../HUD_CHATS_ROSTER.md

## 2026-11-18 status
- One-link rule verified by Kevin on the glass: FARDRIVER picked on SETUP -> Fardriver connected (bike close), nothing else connected.
- "BeeDash HUD Wide" rename built (build/bee_hud_349.bin); not yet on the screen (board off Wi-Fi/USB at 10.0.0.4 when checked). OTA: `curl --data-binary @build/bee_hud_349.bin http://10.0.0.4/ota`.
- Family rules from UI lead (2026-11-18) applied in source, built, not yet on the screen: temps ESC 70/85, motor 100/120 (RIDE, TEMPS, BIG SPEED); FORGET needs a second tap within 3 s.
- Still to match the lead's page list: CELLS hidden without cell data, FAULTS on TEMPS, CONNECT only when stopped.
- BeeLatch v3 fields (P4 43fa3b3) copied into bee_proto and shown, built, not yet on the screen: RIDE speed tile top-left ASR (green "ASR 2" / amber "ASR OFF"), top-right TURBO (LB2; yellow while running), bottom-left red "⚠ ENGINE" + status line leads with the ER/AL codes in red; POWER tile top-right "THR 45%" (LB2). DATA page: BIKE line + Ultra Bee codes on FAULTS. All blank / "--" when unknown.
- Alert rule (Kevin 2026-11-18 via UI lead) built, not on the screen: every active alert takes over the RIDE status line, all at once if they fit, else rotating every 2 s with (1/3). Order + limits = 4.3 defaults: CHECK ENGINE, BATTERY HOT >=55 C, LOW CELL <3.30 V, LOW BATTERY <=15 %, TURBO/TURBO ARMED. Red if any is red, else amber. Limits are fixed (no SETUP rows yet).

## 2026-11-25 status (second 3.49 on Kevin's Hyper Bee, MAC 20:6E:F1:9B:D8:D0, 10.0.0.154)
- RIDE rewritten: layouts A hero / B race / C power strip / D gauges (SETUP → LAYOUT), DAY theme, BT icon top-left (no connection text), battery colour green→yellow, red <20 %, LOW BATTERY flashes ≤15 %, gear icon top-right (C: top-left), long-press = SETUP.
- Big numbers use generated fonts main/fonts/num_{120,96,64}.c (lv_font_conv 1.5.2, Montserrat-Medium, digits only). transform_zoom on labels drew nothing.
- LVGL printf has no %f (CONFIG_LV_SPRINTF_USE_FLOAT off): lv_label_set_text_fmt with %f crashes (LoadStoreError). Use snprintf + lv_label_set_text.
- STATS page (since boot + all-time in NVS "stats", two-tap clear). SETUP compact 36 px rows: LAYOUT, DAY/NIGHT, °F/°C, BRIGHT, VOLTS CTRL/BMS (BMS keeps ANT connected beside the controller; ANT telemetry_publish dropped via --wrap outside the BMS pages), FLIP 180.
- DAY on non-RIDE pages: 64K RGB565 LUT in flush (lightness inverted, hue kept).
- Wi-Fi debug: /log (RAM log ring), /fd (raw Fardriver frames), /scr (BMP screenshot), /ble?auto=1 / ?layout=0..3 / ?day=0|1.
- Fardriver speed confirmed live: 18 mph on glass (raw E2 2940 = raw/7900*50).
