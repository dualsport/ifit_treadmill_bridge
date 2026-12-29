# Standalone treadmill BLE capture

This is a self-contained ESP-IDF diagnostic app for capturing notifications from
an `I_TL` treadmill. It is isolated from the bridge firmware: it has its own
project, component, and sdkconfig defaults, and is not included in the root
firmware build.

For the XIAO ESP32-C6, startup enables the RF switch on GPIO3 and selects the
internal ceramic antenna on GPIO14 before initializing Bluetooth. The app scans
for `I_TL`, subscribes to the proprietary iFit GATT notifications, sends the
known initialization handshake, and then sends the known
`FE021403` polling group every 200 ms. Every notification is logged as a raw
hex frame with a timestamp relative to boot. It does not decode telemetry.

## Safety and scope

“Read-only” means the app never sends speed, incline, or other treadmill-control
commands. The protocol requires GATT writes for the known initialization and
poll requests that produce responses; the CCCD write enables notifications.
No experimental or undocumented payloads are sent.

Use a spare or disposable ESP32-C6 where possible. Flashing this diagnostic
replaces the currently installed app. The project does not automatically erase
NVS if initialization fails. Captures may contain device-identifying or
configuration data; review and redact logs before sharing them.

## Build and flash

From this directory in an ESP-IDF terminal:

```powershell
idf.py set-target esp32c6
idf.py build
idf.py -p COM5 flash monitor
```

Replace `COM5` with the serial port for the ESP32-C6. The monitor continuously
prints notification logs; exit it with `Ctrl+]`. A notification line includes
its time since boot, received length, and full hex bytes (up to the capture
buffer limit). A queue-full warning means one or more notifications were lost.

To remove the diagnostic from this repository, delete the
`diagnostics/treadmill_ble_capture` directory. It has no root-project build
registration or runtime dependency.
