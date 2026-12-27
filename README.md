# iFit Treadmill Bridge

[![Buy Me A Coffee](https://img.shields.io/badge/Buy%20Me%20A%20Coffee-support-%23FFDD00.svg?logo=buy-me-a-coffee)](https://www.buymeacoffee.com/aamat09)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)

ESP32 BLE-to-MQTT bridge for older proprietary-BLE **NordicTrack / iFit treadmills** — Home Assistant auto-discovery.

Connects to the treadmill over its proprietary iFit Bluetooth protocol (advertises as `I_TL`, service `00001533-1412-efde-1523-785feabcd123` — *not* FTMS), replays the host-polled command loop, decodes live telemetry, and publishes it via MQTT. Home Assistant discovers the treadmill automatically — no YAML required. Powered, it stays connected and streams hands-free: walk up, run, data lands in HA.

<p align="center">
  <img src="enclosure/images/enclosure-usbc.jpg" alt="3D-printed enclosure on the NordicTrack console" width="300">
  <img src="homeassistant/images/dashboard-run.jpg" alt="Home Assistant Fitness dashboard" width="300">
</p>

## Features

- Proprietary iFit BLE protocol: GATT discovery, `nordictrack10` init handshake, host-polled **200 ms** loop (nothing is pushed — you must poll)
- BLE polling cadence and MQTT telemetry publish cadence are independently configurable in `idf.py menuconfig`; MQTT publication is capped at a configurable 1–300 seconds.
- Live telemetry decode (page `0x29`): speed and incline; the one-byte elapsed field is not verified as cumulative seconds
- MQTT with Home Assistant auto-discovery (speed, incline, elapsed, distance, moving, connectivity)
- **Weight-aware calories** (ACSM model) using your real smart-scale weight — see [`homeassistant/`](homeassistant/)
- Dual provisioning: SoftAP captive portal **and** BLE GATT — WiFi + MQTT creds stored in NVS
- MQTT-triggered OTA, mDNS (`esp_treadmill.local`), auto-reconnect
- 3D-printed enclosure (OpenSCAD + STLs) with a flush USB-C cutout — see [`enclosure/`](enclosure/)

## Supported Hardware

- **Microcontroller**: ESP32-S3 SuperMini, ESP32-C3 SuperMini, or Seeed Studio XIAO ESP32-C6 (≥4 MB flash); the C6 target is built and its Wi-Fi antenna paths have been tested.
- **Treadmill**: NordicTrack / ProForm / iFit machines / Commercial LE, using the older Nordic-Semi proprietary board (advertises `I_TL`, service `1533…`). Telemetry decode was validated on a console running firmware `2017.0908`; compatibility with other models remains unverified.
- **Power**: an always-on USB source (not the treadmill's USB) so the bridge is ready when you step on.

## Prerequisites

- [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/stable/) v5.3 or later
- An MQTT broker (e.g., Mosquitto / EMQX)
- Home Assistant with the MQTT integration enabled

## Flash from the browser

**<https://dualsport.github.io/ifit_treadmill_bridge/>** (Chrome or Edge on a desktop): plug in
an ESP32-S3 or ESP32-C3 and press *Connect and install*; the image for your chip is picked
automatically. Every tag rebuilds both images and republishes the page
(`.github/workflows/flasher.yml`), and attaches them to the tag's release.
The browser flasher does not currently include an ESP32-C6 image; build and flash the C6
from ESP-IDF.

## Build & flash

```bash
. $IDF_PATH/export.sh
idf.py set-target esp32s3        # or esp32c3 / esp32c6
idf.py -p /dev/ttyACM0 flash monitor
```

Target-specific defaults are applied on top of `sdkconfig.defaults`. The ESP32-C3
SuperMini uses GPIO9 for its BOOT button and GPIO8 for its status LED. The Seeed
XIAO ESP32-C6 uses GPIO9 for BOOT and its active-low user LED on GPIO15; these defaults
are in `sdkconfig.defaults.esp32c6`.

First boot → no creds → it starts SoftAP **`Treadmill-Setup`** (captive portal) and a BLE
provisioning service. Enter WiFi + MQTT (host/port/user/pass); it reboots into RUN mode,
connects to the belt, and Home Assistant auto-discovers the **iFit Treadmill** device.
If WiFi is temporarily unavailable, saved credentials are retained, the bridge continues
starting BLE, WiFi retries in the background with backoff, and MQTT reconnects when
networking returns.

### ESP32-S3 notes

The cheap SuperMini boards need a little care when running WiFi + BLE together:

- `CONFIG_BT_BTC_TASK_STACK_SIZE=8192` — the default 3072 overflows on the S3 (larger Xtensa frames) during GATT service discovery and panics.
- `CONFIG_SW_COEXIST_ENABLE=y`, and WiFi power-save is disabled at runtime for reliable BLE coexistence.
- `CONFIG_TX_POWER_QDBM` (default 34 ≈ 8.5 dBm) — the on-board PCB antenna overdrives at max power and *reduces* reliability; tune on the bench.

### Seeed Studio XIAO ESP32-C6

The C6 target defaults configure the XIAO BOOT button and active-low user LED. Wi-Fi
startup explicitly enables the RF switch with
GPIO3 low, then selects the antenna with GPIO14. Choose **Internal ceramic
antenna** (GPIO14 low, the default) or **External U.FL antenna** (GPIO14 high)
in `idf.py menuconfig` under **iFit Treadmill Bridge**. This follows
[Seeed's XIAO ESP32-C6 RF-switch instructions](https://wiki.seeedstudio.com/xiao_esp32c6_getting_started/).
Select the external path only when an external antenna is connected.

## TODO

- Add a runtime provisioning trigger: a debounced 5-second BOOT-button hold
  should visibly confirm the request, persist PROV mode, and reboot into the
  captive portal. Preserve existing WiFi credentials until replacement settings
  are saved, and make startup honor the persisted provisioning mode.
- Add treadmill user attribution for a two-person household, starting with a
  Home Assistant user selector and investigating whether the treadmill BLE
  protocol exposes a reliable selected-profile identifier.
- Create a read-only treadmill BLE diagnostic build that logs all notification
  frames during initialization and polling to identify additional response
  pages and available telemetry. Use only the known initialization/poll writes.
- Move workout-derived metrics to Home Assistant. Keep the firmware focused on
  publishing decoded speed and incline plus BLE availability; stop relying on
  the wrapped byte-14 elapsed value and the current speed-times-elapsed distance
  calculation. In HA, derive Moving from speed with a small noise threshold,
  integrate speed over time for distance, and track moving duration for workout
  elapsed time. Define behavior for pauses, session resets, and BLE/HA outages;
  optionally estimate calories from speed, incline, and the selected user's
  weight, clearly labeling them as estimates.
- After a BLE disconnect, stop publishing cached speed/incline as current data
  or mark them unavailable until a fresh telemetry page arrives; verify HA treats
  stale readings correctly across disconnect and reconnect.
- Reduce normal log noise by moving per-sample telemetry messages to debug level
  while retaining connection, error, and periodic status messages at info level.

## Home Assistant

The firmware publishes discovery automatically. Add weight-aware calories + a ready-made
**Fitness dashboard** from [`homeassistant/`](homeassistant/) (set your scale's weight entity
in one placeholder).

## Enclosure (3D-printed)

A parametric **OpenSCAD** rugged-box for a single ESP32-S3 SuperMini — filament-pin
hinge, snap-fit lid, heat-relief grill, and a **flush USB-C cutout**. Both the `.scad`
source and ready-to-print **STLs** ship in [`enclosure/`](enclosure/).

Just print `enclosure/treadmill-s3-bottom.stl` + `treadmill-s3-top.stl` (PETG/PLA) and
join them with a ~14 mm snip of 1.75 mm filament as the hinge pin — no screws. To tweak
board dimensions / cutout and re-export the STLs:

```bash
cd enclosure
openscad -D 'Part="bottom"' -o treadmill-s3-bottom.stl treadmill-s3-enclosure.scad
openscad -D 'Part="top"'    -o treadmill-s3-top.stl    treadmill-s3-enclosure.scad
```

## Repository layout

| Path | What |
|------|------|
| `main/` | ESP-IDF firmware (Bluedroid GATTC + WiFi + MQTT + OTA + provisioning) |
| `enclosure/` | OpenSCAD rugged-box (single S3 board, flush USB-C) + printable STLs |
| `homeassistant/` | Fitness dashboard + weight-aware calorie templates |
| `docs/` | `TREADMILL_PROTOCOL.md` (verified decode) + `SDD-001..005` design specs |
| `tools/treadmill_poll.py` | Python (bleak) reference reader used to RE & validate the protocol |

## Credits

Protocol reverse-engineered with help from [taylorbowland.com](https://taylorbowland.com)
and [qdomyos-zwift](https://github.com/cagnulein/qdomyos-zwift) (`nordictrack10` family).
Companion deep-dive: the `nordictrack-t5-ble-protocol` repo.

## License

MIT — see [LICENSE](LICENSE).
