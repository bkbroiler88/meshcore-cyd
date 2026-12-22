# Changelog

CYD-specific changes on top of the [meshcore-dev/meshcore](https://github.com/meshcore-dev/meshcore)
snapshot (`81dbae5`, 2026-10-15). Dates are when the change landed on `main`.

## 2026-12-21

- **LoRa radio idle-wedge watchdog + TX-deaf recovery.** Field follow-up to the Dec-20
  Rx-stall fix: an SX126x can wedge after *hours of idle* with RX still *appearing* fine —
  the actual "radio goes deaf" symptom. The Dec-20 watchdog was blind to this because
  `isInRecvMode()` is a cached software flag that stays Rx forever after the last arm, and
  with nothing queued the TX path never runs either, so the node sat silently deaf (UI/BLE
  alive) until someone tried to TX or opened the Spectrum Analyzer ("Radio busy") — a reboot
  being the only fix. Detection uses the model proven in the Meshtastic port on this exact
  hardware — the **return code of the Rx re-arm**, never a chip-status poll: `checkRadioLiveness()`
  runs on a throttled idle tick (~45 s) and, on an otherwise-idle radio (skipped if a packet was
  heard within the window — `last_rx_ms`), re-arms Rx via `restartRecv()`. A healthy chip accepts
  `standby`+`startReceive` (returns OK → treated as alive); a wedged one (BUSY stuck / dead state
  machine) rejects it → escalate to a full `reinitRadio()`. A return code cannot false-positive a
  working chip. Also: the Spectrum Analyzer self-heals (runs the ladder + retries `spectrumBegin()`
  before showing "Radio busy"); a dedicated TX-deaf watchdog (`recoverTxStall()`) covers repeated
  TX start-fails/timeouts; and a reboot backstop exists but is **opt-in** (`-DRADIO_WEDGE_REBOOT`,
  off by default) and only reachable when re-arm *and* re-init both fail. All new logic sits behind
  virtuals with safe defaults, so non-SX126x backends are unaffected. Recoveries feed the existing
  `getRadioRecoverCount()` / "Radio recoveries" Stats row (stays 0 in normal operation).
  Verified on the CYD35 companion: a temporary force-wedge build caught + recovered the wedge, and
  a soak confirmed "Radio recoveries" stays 0 with no reboots. Files: `Dispatcher.h/.cpp`,
  `RadioLibWrappers.h`, `CustomSX1262Wrapper.h`, `ui-cyd/UITask.cpp`. Rebuilt the CYD35 merged image.
  (An interim same-day attempt used a `getStatus()`/`getDeviceErrors()` liveness *poll* with the
  reboot backstop on by default; SX126x GetStatus's mode field reads unreliably in Rx-continuous, so
  it false-"dead"-ed a healthy radio into a reboot loop — replaced by the return-code approach above
  before this shipped.) All six web-flasher images carry the fix (shared dispatcher): the 2.8"/3.5"
  companions + repeaters and both XIAO nRF52 UF2s were rebuilt.

## 2026-12-20

- **LoRa radio Rx-stall watchdog.** The dispatcher already detected "radio not in Rx
  for 8 s" but only raised an error flag and never recovered the radio: an SX126x Rx
  state-machine can wedge after long idle (the chip drops out of Rx; `recvRaw()`'s retry
  only re-issues a bare `startReceive()` with no `standby()`, which the wedged chip
  rejects), so the node went silent for both TX and RX until a reboot while the UI and
  BLE kept running. Reported on the CYD35 companion; the fix is in the shared
  dispatcher/radio layer so it also covers the 2.8 companion, the repeaters, and the
  XIAO nRF52 nodes. On these boards `begin()` toggles `P_LORA_RESET` but that pad is not
  routed to the chip's NRST, so recovery is over SPI and
  escalates: tier 1 (first ~16 s) does `standby` + clear device errors + `startReceive`
  (config-safe); tier 2 (still stuck) does a full `std_init` re-config over SPI and
  restores the live channel/power. A recovery counter is exposed via
  `getRadioRecoverCount()`. Files: `Dispatcher.h/.cpp`, `RadioLibWrappers.h/.cpp`,
  `CustomSX1262Wrapper.h`. Rebuilt the CYD35 companion merged image for the flasher.

## 2026-12-06

- **GPS watchdog now also catches "RX never armed at boot."** Field testing showed
  a second flavour of the nRF52 UARTE bug: `gps diag` reporting `ub:0 / ua:never`
  (not a single byte since boot) with the module still holding a fix — the UARTE
  never started RX, so the Dec-04 watchdog (which only fired after NMEA had been
  seen) never kicked in. `nmeaStalled()` now measures staleness from `begin()`
  when no NMEA has been seen yet, so the watchdog cycles `Serial1` and re-arms RX
  ~30 s into a dead-from-boot session too. A healthy module emits NMEA within
  1–2 s of power, so there are still no false positives during normal acquisition.
  Watch `gps diag` `rc:` climb and `ub:` start counting when it recovers. Rebuilt
  both XIAO nRF52 UF2s (+ `_dfu.zip`).

## 2026-12-04

- **GPS UART-stall watchdog (nRF52).** On nRF52 the `Serial1`/UARTE RX can latch
  up after an RX overrun during a long busy stretch (radio TX, flash, BLE): the
  GPS module keeps its fix and its LED still blinks, but the MCU stops seeing
  NMEA, so the node reports "no fix" until a reboot — typically after many hours
  of continuous run, and it affects every nRF52 MeshCore GPS build, not just this
  one. Added a watchdog in the shared sensor code: if no valid NMEA arrives for
  30 s while GPS is active, it cycles `Serial1` to reset the UARTE DMA and
  recovers in place, no reboot. Keys on any good sentence, so a module still
  searching for a fix never trips it; non-serial providers (RAK i2c u-blox)
  inherit a no-op. Each recovery bumps a counter shown in `gps diag` as `rc:`.
  Touches `LocationProvider.h`, `MicroNMEALocationProvider.h`,
  `EnvironmentSensorManager.cpp`. Rebuilt both XIAO nRF52 UF2s (+ `_dfu.zip`).

## 2026-12-03

- **XIAO nRF52 bkmesh: fixed a deaf-channel bug.** The `bkmesh` repeater/companion envs
  never set the LoRa channel, so they inherited `arduino_base`'s EU default
  (`869.618 MHz / 62.5 / SF8`) — a different channel from the MeshCore USA/Canada stock
  preset (`910.525 / 62.5 / SF7 / CR5`) that the phone app and the CYD client use. A bkmesh
  node was therefore deaf to US-default clients: it never answered neighbour requests or
  pings. The US-stock channel is now baked into the `[Xiao_nrf52_bkmesh]` base so both roles
  boot on it.
- GPS-always (`PERSISTANT_GPS` + `ENV_SKIP_GPS_DETECT`) and a real version stamp
  (`v1.18.0-bkmesh`, check with `ver`) promoted into the base; the throwaway `*_gpson` test
  envs are gone. The nRF52 has no RTC, so always-on GPS keeps the clock on both roles.
- Rebuilt images: `dist/xiao_nrf52_bkmesh_v2_repeater.uf2` and
  `dist/xiao_nrf52_bkmesh_v2_companion_ble.uf2` (+ `_dfu.zip`), added to the browser flasher
  as drag-and-drop UF2 downloads.
- **Already-provisioned devices keep their old channel** after a UF2 drop (the baked channel
  only seeds prefs on first boot). Retune over the CLI: `set radio 910.525,62.5,7,5` + reboot,
  or erase the filesystem first.

## 2026-11-15

- New env `Xiao_nrf52_bkmesh_repeater` — the BKBroiler Mesh V2.1 board (XIAO nRF52840 +
  E22-900M30S + GPS + MAX17048) in the **repeater (router)** role: headless relay running the
  `simple_repeater` firmware, configured over the serial CLI / admin password. Same hardware as
  the companion env; GPS stays on so the clock survives reboots (no RTC) for packet timestamps.
  Image: `dist/xiao_nrf52_bkmesh_v2_repeater.uf2` (+ `_dfu.zip`).

## 2026-11-09

- Companion + repeater: **Settings > Orientation** — Landscape, Landscape 180, Portrait, Portrait 180
  on both panels (replaces *Flip display 180*; a flipped board comes up as Landscape 180). One
  touch calibration serves every orientation. Portrait keeps the landscape font and row sizes;
  settings rows go two-line (label above the controls), and the status bar, list names, tiles,
  tab labels and spectrum text are fitted to the narrower width.
- New env `Xiao_nrf52_bkmesh_companion_radio_ble` for the BKBroiler Mesh V2.1 board (XIAO
  nRF52840 + E22-900M30S): GPS on the NFC pads (P0.09 MCU TX, P0.10 MCU RX, 9600), I2C on
  D6 = SDA / D7 = SCL, battery from a MAX17048 gauge (0x36), TX limit 30 dBm (chip at 20 +
  10 dB PA). The E22's TXEN must be tied to its DIO2 or the PA never switches in.
  Images: `dist/xiao_nrf52_bkmesh_v2_companion_ble.uf2` (drag-and-drop) and `_dfu.zip`.
- `dist/` CYD images refreshed.

## 2026-11-05

- Companion: contact list now shows every stored contact (was capped at 64 rows); the store
  stays at 160, the board's DRAM limit with Bluedroid.
- Companion: **Settings > Rotate contacts when full** — evict the oldest non-favourite node
  instead of rejecting new ones (`AUTO_ADD_OVERWRITE_OLDEST`).
- Companion: **Settings > Flip display 180** — NVS-persisted rotation with a separate touch
  calibration slot per orientation.
- Companion: unread tab badge moved to the Contacts-tab corner, clear of the label.
- Companion: offline SD map screen (`MapView`) reading the Cairn tile card format
  (`/Maps/<set>/`, P8RLE / RGB565); vendored `tools/maptiles.py` + `MAPTILES.md` (MIT) to build
  a card. Map is companion-only.
- **Browser flasher** (`flasher/`, ESP Web Tools) for all four images; live at
  `https://bkbroiler88.github.io/meshcore-cyd/flasher/`.
- `dist/` merged images refreshed to match.

## 2026-10-23

- Serial screenshot dump in the firmware + `tools/screenshot.py`; repeater status and settings
  images added to the README.
- Repeater colour UI (`examples/simple_repeater/ui-cyd`): status with airtime budget, neighbours,
  stats, and BOOT-locked settings.
- Companion colour UI (`examples/companion_radio/ui-cyd`): home, contacts, channels, chat with
  on-screen keyboard and delivery ticks, stats, settings; five themes; spectrum analyser;
  finger-sized settings rows; dual-core split (mesh on core 0, UI on core 1).
- Variant `variants/lcdwiki_cyd/` for the 2.8" (ST7789) and 3.5" (ST7796) boards: LovyanGFX panel
  and XPT2046 touch, NVS 4-point calibration, runtime colour inversion.
- PA-gain handling (`LORA_PA_GAIN_DB=10`): the app shows and accepts 30 dBm antenna power while the
  SX1262 is driven at 20.
- GPS on the companion envs (module TX to GPIO 3, 9600 baud; console RX detached).
- Published as an independent snapshot (no upstream history).
