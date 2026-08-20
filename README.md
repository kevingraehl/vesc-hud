# VescHUD

A wireless Bluetooth LE dashboard for VESC-based motor controllers. No wired connection to the controller — connects over BLE, same as the manufacturer's phone app.

Tested against a **FOCBOX Unity running VESC firmware 7.0**. Should work with any VESC-based controller running mainline firmware in the same family (7.x), since it talks the standard VESC serial "COMM" protocol.

> **Safety note:** this project can change your controller's speed/current limits (ride profiles) and, on the Manual Control screen, send direct motor current commands. Test any change with the vehicle secured and wheels off the ground before riding, verify your own wheel diameter/pole-pair/gear-ratio constants before trusting the speed readout, and use at your own risk — see [LICENSE](LICENSE). PRs for other controllers/hardware welcome.

> **Tested hardware:** this has only been tested against a **FOCBOX Unity running VESC firmware 7.0**. It has not been tested against any other VESC controller, hardware revision, or firmware version. It's all on GitHub, so if you've got something different, fork it and adapt away — see [Status / roadmap](#status--roadmap) for known gaps.

> **BLE scanning connects to the strongest match, not a specific paired device.** The scan filter looks for any advertising BLE device whose name contains "unity", "vesc", "focbox", "tronic", "trampa", or "focer", collects candidates over a short scan window, and connects to whichever one has the strongest RSSI — there's no pairing, bonding, or MAC-address targeting. Fine for a single controller in range; if you've got more than one VESC-based BLE device nearby, it may connect to a different one than you expect.

## Project layout

This repo supports multiple display boards sharing one BLE/VESC connection core:

```
components/vesc_core/     -- BLE client + VESC protocol + settings storage.
                              Zero display/LVGL dependencies. Shared by every app.
apps/waveshare_349/        -- Waveshare ESP32-S3-Touch-LCD-3.49, 640x172 landscape
                              strip, AXS15231B (QSPI) + built-in touch. The
                              original, fully-featured dashboard. See below.
apps/waveshare_35/         -- Waveshare ESP32-S3-Touch-LCD-3.5, 320x480 portrait,
                              ST7796 (SPI) + FT6336 (I2C) touch. NEW, currently
                              a bring-up scaffold only (panel/touch/LVGL init +
                              a placeholder screen) -- the portrait dashboard UI
                              hasn't been designed yet. See its own notes below.
```

Any fix to the BLE connection, VESC packet protocol, or safety logic in `components/vesc_core` benefits every app automatically — that's the whole point of splitting it out. Display-specific code (panel/touch bring-up, LVGL screens) lives in each app's own `main/`.

## What it does (waveshare_349 app)

- Live telemetry: speed (mph), power (watts, arc gauge), battery % (arc gauge), motor/FET temp, battery current, phase current, pack voltage, ERPM, and a lifetime odometer computed from the controller's own tachometer.
- **Ride profile switching** — 3 tap-to-cycle profiles (forward/reverse speed caps + drive/brake current %), applied via `COMM_SET_MCCONF_TEMP`: RAM-only, no flash writes, and automatically forwarded over CAN to any linked follower controllers.
- **Manual/direct throttle control** (Settings → Manual Control) — hold-to-apply FORWARD/REVERSE/BRAKE via `COMM_SET_CURRENT`/`COMM_SET_CURRENT_BRAKE`, reaching both of a dual-motor board's (e.g. Unity) motor stages via the real `COMM_FORWARD_CAN` + second-motor-ID mechanism. Live heartbeat counter, RSSI bar graph, and packet-loss estimate on the same screen. Also lets you read/set the controller's `app_to_use` (No App / PPM / ADC) via `COMM_GET/SET_APPCONF`, since a real receiver/app still configured on the controller will fight manual BLE commands for the motor.
- Bluetooth on/off toggle right on the dashboard, so a phone app can take the link over without unplugging the board.
- A settings screen for wheel diameter and battery voltage range.

## Why this exists / hard-won lessons

Getting a reliable BLE connection to this class of controller took a genuinely long debugging session. If you're building something similar, save yourself the time:

- **Use the Bluedroid BLE stack, not NimBLE.** A NimBLE GATT client would connect and discover services fine, but reliably died on an HCI supervision timeout ~6 seconds after connecting, with zero notification data ever received — regardless of write type, poll rate, or connection parameters. A baseline test with the classic Arduino `BLEDevice` library (which wraps Bluedroid) worked immediately and stayed connected indefinitely.
- **Bluedroid alone isn't enough** — it failed the exact same way until two sdkconfig options were set to match Arduino's defaults: `CONFIG_BT_BLE_SMP_ENABLE=y` and `CONFIG_BT_GATTS_ENABLE=y`. Disabling either of those (reasonable-looking trimming for a client-only, no-security use case) silently breaks the link.
- You also need `CONFIG_BT_BLE_42_FEATURES_SUPPORTED=y` / `CONFIG_BT_BLE_50_FEATURES_SUPPORTED=n` — the default config enables BLE 5.0 extended scan APIs instead of the classic `esp_ble_gap_start_scanning`/`esp_ble_gattc_open` surface this code uses.
- BLE scan filtering must be **name-based**, not UUID-based. Matching on the Nordic UART Service / HM-10 UUIDs alone false-positives onto unrelated nearby BLE devices (soundbars, TVs — anything using the same generic UART-bridge UUID pattern).
- Bluedroid + SMP + GATTS is a lot bigger than NimBLE — you'll need a custom partition table with a bigger app partition (see each app's `partitions.csv`).
- **Large BLE writes need manual pacing, not GATT "long write."** Once a packet exceeds one ATT write (e.g. the ~285-byte app-config blob), don't rely on the host stack's automatic long-write (prepare/execute) procedure — this peripheral's simple UART-over-BLE bridge doesn't support it and silently drops the write. Instead split into MTU-sized chunks sent as plain successive writes with a short delay between them, treating the link as the continuous byte stream it actually is.

Full technical detail (packet formats, byte offsets, VESC command IDs) is documented in the code comments in `components/vesc_core/ble_vesc.c`, which is the source of truth.

## How this was built: remote-verified development via an IP camera

Most of this UI was iterated on without touching the board directly. A cheap Android phone running an IP webcam app sat pointed at the physical dashboard, streaming a local network feed. That let development happen from anywhere on the network — including from the couch — with a real flash-and-look loop: change code, flash over USB, pull a fresh frame from the camera feed, check pixel-level layout, adjust, repeat. Things like nudging a label 20px, fixing overlapping widgets, or checking contrast in different lighting — normally slow, fiddly manual work — turned into a fast loop of small verified changes instead of guessing blind at layout math.

## Safety design (read this if you fork the profile-switching or manual-control features)

The dashboard **never writes a profile to the VESC on connect, reconnect, or boot** — it only ever reads the controller's live limits (`COMM_GET_MCCONF_TEMP`) and displays the truth, polling every ~2 seconds, showing `?` if the live state doesn't match any of the 3 known profiles.

This matters: an earlier version auto-applied a "safe default" profile every time the BLE link came back. That's dangerous on a vehicle — a mid-ride BLE hiccup, or the HUD itself rebooting from a brownout while the controller keeps running and the rider keeps moving, would silently restrict an active rider with no warning. The VESC doesn't change its own limits when a BLE link drops; it keeps running whatever it last received, indefinitely. Writes only ever happen from an explicit tap on the mode chip.

Manual/direct throttle control is a different, higher-risk category (it moves the motor immediately, not just changes a limit) — treat it as bench/emergency-only, not a riding feature, until you've verified it thoroughly on your own setup. The real firmware has its own independent watchdog (`timeout_msec`, default 1000ms) that actively **brakes** (not "holds last value") if it stops receiving fresh commands — confirmed against the actual firmware source (`timeout.c`) — but that protection only covers whatever the controller is *actually* configured to obey, which is why the app-control (No App/PPM/ADC) screen exists: a receiver/app still configured on the controller will keep fighting manual BLE commands for the motor otherwise.

## Hardware

### waveshare_349 (fully featured dashboard)
- [Waveshare ESP32-S3-Touch-LCD-3.49](https://www.waveshare.com/esp32-s3-touch-lcd-3.49.htm) — AXS15231B display over QSPI, capacitive touch, 640×172 landscape strip panel.

### waveshare_35 (bring-up scaffold, dashboard UI not yet built)
- [Waveshare ESP32-S3-Touch-LCD-3.5](https://docs.waveshare.com/ESP32-S3-Touch-LCD-3.5) — ST7796 display over SPI, FT6336 capacitive touch over I2C, 320×480 portrait panel. Pin numbers and driver components (`esp_lcd_st7796`, `esp_lcd_touch_ft6336`, vendored under `apps/waveshare_35/components/`) are ported from Waveshare's own verified ESP-IDF reference example for this exact board — not guessed.

### Either app
- Any VESC-based controller with BLE (tested: FOCBOX Unity, firmware 7.0).

## Building

Requires [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/index.html) v5.5.x. Build from inside the app you want, not the repo root:

```bash
cd apps/waveshare_349    # or apps/waveshare_35
idf.py set-target esp32s3
idf.py build
idf.py -p /dev/cu.usbmodemXXXX flash
```

## Configuration (waveshare_349)

On first boot, set these in the on-screen settings page:
- **Wheel diameter** (mm)
- **Battery voltage range** (empty/full, for the battery % bar)

Motor pole pairs (`VESC_POLE_PAIRS`) and gear ratio (`VESC_GEAR_RATIO`) are fixed constants in `components/vesc_core/settings.h` — edit them there to match your motor if it's not a 24-pole-pair, direct-drive setup.

Ride profile speed/current values are defined in `k_profiles` in `components/vesc_core/ble_vesc.c` — edit to match your own riding preferences.

## Status / roadmap

- [ ] waveshare_35: design and build the actual dashboard UI (currently just a bring-up placeholder screen) -- confirm panel/touch/PSRAM on real hardware first
- [ ] Settings page: scrollable list + on-screen numeric keypad for direct value entry
- [ ] Web-based setup: open WiFi AP + browser settings page, on only while the settings screen is open
- [ ] Boot animation
- [ ] Traction control on/off toggle
- [ ] Range estimate ("miles remaining")
- [ ] Fardriver controller support alongside VESC

## License

MIT — see [LICENSE](LICENSE). The vendored `esp_lcd_st7796` and `esp_lcd_touch_ft6336` components under `apps/waveshare_35/components/` are Apache-2.0, © Espressif Systems (see the `SPDX-License-Identifier` header in each source file).
