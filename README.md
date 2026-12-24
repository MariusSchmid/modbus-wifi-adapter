# Modbus RS485 → WiFi Adapter (ESP32-C6-Zero-M + MAX485)

Turns a Modbus RTU (RS485) bus into a WiFi **Modbus TCP gateway** on port 502.
First boot (or after a factory reset) starts an open setup Access Point with a captive
portal for WiFi and RS485 settings. After provisioning it connects automatically on every
boot. Hold the button for 5 seconds to erase everything and return to the setup AP.

Compatible with [nathanmarlor/foxess_modbus](https://github.com/nathanmarlor/foxess_modbus)
(Home Assistant): Modbus TCP, port 502, unit ID 247 by default, 9600 8N1, multiple
simultaneous clients, serialised RS485 access (no crossed responses).

See [PLAN.md](PLAN.md) for the full design.

![Pinout and wiring](pinout.svg)

> The diagram is exported from [`pinout.drawio`](pinout.drawio) as an editable SVG with a
> white background — open `pinout.svg` in draw.io to edit it, then re-export with
> `python tools/export_drawio.py pinout` (uses draw.io headless in Docker and keeps the
> white background).

## Hardware

| MAX485 pin | Connect to | Notes |
|---|---|---|
| VCC | Board **5 V** (USB VBUS) | MAX485 is a 5 V part |
| GND | Board GND | common ground |
| DI | GPIO 4 (UART TX) | direct |
| RO | GPIO 5 (UART RX) via **10 kΩ / 20 kΩ divider** | 5 V → 3.33 V |
| DE + RE (tied) | GPIO 3 (UART RTS) | driven automatically by UART RS485 mode |
| A / B | RS485 bus A–A, B–B | enable 120 Ω terminator at bus end |
| — | 100 nF between VCC and GND near MAX485 | optional |

RO divider:

```
MAX485 RO ──[ 10 kΩ ]──┬── ESP32 GPIO5 (UART RX)
                       │
                    [ 20 kΩ ]   (or 18 kΩ → 3.21 V)
                       │
                      GND
```

Button: the onboard **BOOT button (GPIO 9)** — hold it for 5 s to factory reset. GPIO 9 is
a strapping pin, so holding BOOT while pressing RESET/power-on still enters download mode.
Status LED: onboard WS2812 RGB on **GPIO 8**.

> ESP32-C6-Zero-M (Waveshare header version) pinout: the headers expose GPIO0–5, TX/RX,
> GPIO14/15 and GPIO18–22. **GPIO6, GPIO7 and GPIO23 are rear solder pads only**, which is
> why DE/RE uses GPIO 3 and the factory reset uses the onboard BOOT button instead of
> extra pins. All RS485 signals above are on the left header.

## Building

Requires ESP-IDF v5.2 or newer (v5.3 / v5.4 recommended).

```sh
idf.py set-target esp32c6
idf.py build
idf.py -p <PORT> flash monitor
```

## Using it

1. **First boot**: join the open WiFi network `ModbusAdapter-XXXX` (last 2 bytes of the
   SoftAP MAC). The setup page pops up automatically; otherwise open `http://192.168.4.1`.
2. Enter WiFi SSID / password (use **Scan** to list networks) and the RS485 settings:
   baud, parity, stop bits, response timeout, gateway protocol
   (Modbus TCP or RTU over TCP), optional unit-ID filter, optional static IP.
3. **Save and connect** — the adapter stores the settings and reboots into station mode.
   It connects automatically from now on.
4. Point your Modbus TCP client at `<adapter-ip>:502`.
   The configuration page stays available in station mode at `http://<adapter-ip>/`
   (no password, no DNS captive portal there) — saving changes reboots the adapter into
   the new settings.
5. If the configured WiFi is unreachable for ~60 s, the setup AP comes back.
6. **Factory reset**: hold the button for 5 s (LED strobes red) — all settings are erased
   and the device reboots into the setup AP.
7. **Bench-test emulation**: tick *Emulate a FoxESS H3-10.0-E inverter* in the portal to test
   Home Assistant / `foxess_modbus` (or any Modbus client) without an inverter or RS485
   wiring. The adapter itself answers Modbus (FC3/FC4/FC6/FC16, any unit ID) with simulated
   FoxESS H3 register values based on the *FOX Inverter Modbus definition V1.02.00.00*
   (doc V1.05.03.00): model name ` H3-10.0-E` at 30000 (autodetect), identity at 39000+,
   moving PV/grid/battery/load values at 39070+/39118+/39123+/39201+, battery/BMS at
   31024+, writes stored for read-back. RS485 is ignored in this mode.

### Status LED

| Pattern | Meaning |
|---|---|
| Blue fast blink | Setup AP / captive portal active |
| Yellow slow blink | Connecting to WiFi / reconnecting |
| Green solid | Connected, gateway running |
| Red rapid strobe | Factory-reset button held |

### Home Assistant (`foxess_modbus`)

Add the integration, choose the inverter and adapter type (`LAN`/TCP), then:

| Field | Value |
|---|---|
| Host | IP shown in your router's DHCP lease for `modbus-adapter` |
| Port | `502` |
| Unit / slave ID | `247` (or let autodetect probe) |
| Protocol | Modbus TCP (`TCP`) |

The gateway passes every unit ID and function code (`0x03`, `0x04`, `0x06`, `0x10`, …)
through unchanged, handles several simultaneous TCP clients and returns Modbus exception
`0x0B` when the RS485 side does not answer within the configured timeout.

## NVS configuration keys

Stored as one blob (`cfg`) in namespace `modbus_gw`: WiFi SSID/password, baud, parity,
stop bits, protocol, unit filter, RTU timeout, static IP settings. `config_store_erase()`
removes the whole namespace.

## Project layout

```
main/main.c                      boot flow, event supervision, factory reset
components/config_store/         NVS-backed configuration
components/rs485/                UART RS485 half-duplex, CRC16, transaction with timeout
components/button/               debounced button + 5 s hold detection
components/status_led/           WS2812 status LED via RMT
components/wifi_manager/         SoftAP, STA, reconnect, 60 s AP fallback
components/provisioning/         captive portal: DNS wildcard, DHCP opt 114, HTTP UI
components/modbus_gateway/       TCP server, MBAP / RTU-over-TCP framing, RTU bridge
```
