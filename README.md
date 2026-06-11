# thechild

A small ESP32-powered animatronic. Simplified sibling of the
[duckling](https://github.com/) project — same web UI and emote model,
but hardware is just an ESP32 driving a Pololu Maestro servo controller.
No LEDs, no audio.

## Hardware

| Part                          | Connection                    |
| ----------------------------- | ----------------------------- |
| ESP32 dev board               | host (Wi-Fi AP + HTTP server) |
| Pololu Mini/Micro Maestro     | UART (Serial1)                |

### Wiring (Maestro ↔ ESP32)

| Maestro | ESP32          |
| ------- | -------------- |
| TX      | GPIO 16 (RX1)  |
| RX      | GPIO 17 (TX1)  |
| GND     | GND            |

The Maestro is configured for **UART, fixed baud rate, 9600**. Servo power
is supplied separately to the Maestro (not from the ESP32). Share a common
ground between the ESP32 and the Maestro's servo power supply.

## Software

- **Wi-Fi Access Point** — the ESP32 hosts its own Wi-Fi network. Connect
  your phone or tablet to it and browse to `http://192.168.4.1`.
- **Web UI** — a single page with emote buttons, an idle-mode toggle, and
  a live status console. State changes push from the device to the page
  via Server-Sent Events; clicks are fire-and-forget.
- **Idle mode** — when enabled, the device fires a random emote every
  6–15 seconds using a shuffle bag (every emote runs once before any
  repeats). Any user-triggered emote cancels idle mode.

### Configuration

All user-tweakable values live at the top of [`src/main.cpp`](src/main.cpp):

| Constant                  | Default     | Purpose                          |
| ------------------------- | ----------- | -------------------------------- |
| `droidname`               | `"Grogu"`   | Wi-Fi SSID and UI title          |
| `droidcolor`              | `"green"`   | Emote button color (CSS name)    |
| `ap_password`             | `"changeme"`| Wi-Fi AP password (8–63 chars)   |
| `MAESTRO_ENABLED`         | `true`      | Set false to disable Maestro     |
| `MAESTRO_RX_PIN`          | `16`        | ESP32 RX (from Maestro TX)       |
| `MAESTRO_TX_PIN`          | `17`        | ESP32 TX (to Maestro RX)         |
| `MAESTRO_BAUD`            | `9600`      | Maestro UART baud                |
| `IDLE_MIN_DELAY_MS`       | `6000`      | Min idle interval (ms)           |
| `IDLE_MAX_DELAY_MS`       | `15000`     | Max idle interval (ms)           |
| `DEBUG_MODE`              | `false`     | Verbose serial logging           |

**Change `ap_password` before deploying.**

### Emotes

The web UI exposes 8 emote buttons, each mapped to a Maestro script number:

| Path     | Label    | Script # |
| -------- | -------- | -------- |
| `cookie` | cookie   | 0        |
| `force`  | force    | 1        |
| `lazy`   | lazy     | 2        |
| `left`   | left     | 3        |
| `no`     | no       | 4        |
| `right`  | right    | 5        |
| `up`     | up       | 6        |
| `yes`    | yes      | 7        |

Add or rearrange emotes by editing the `emotes[]` array near the top of
[`src/main.cpp`](src/main.cpp). The `scriptNumber` field is the
zero-based index of the Maestro script.

### HTTP endpoints

| Method | Path             | Purpose                                |
| ------ | ---------------- | -------------------------------------- |
| GET    | `/`              | Control page (HTML/CSS/JS)             |
| GET    | `/events`        | Server-Sent Events stream (status)     |
| GET    | `/maestro/<emote>` | Trigger emote (cookie, force, …)     |
| GET    | `/maestro/idle_start` | Start idle mode                   |
| GET    | `/maestro/idle_stop`  | Stop idle mode                    |

Triggers are non-blocking: the HTTP handler enqueues the request and
returns immediately; `loop()` drains the queue and runs the Maestro UART
single-threaded.

## Building and flashing

This project uses **PlatformIO**. Common commands:

```sh
pio run                    # compile only
pio run --target upload    # flash the ESP32
pio device monitor         # 115200 baud serial console
```

The default `upload_port` / `monitor_port` is `/dev/cu.usbserial-1420`.
Change in [`platformio.ini`](platformio.ini) if your adapter enumerates
differently.

## Local preview

You can preview the web UI without flashing the device:

```sh
python3 tools/preview.py
# open http://localhost:8080
```

The emulator serves the same HTML/CSS/JS the firmware would, with mock
emote dispatch and a working SSE stream. Useful for iterating on the UI.
