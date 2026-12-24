# Modbus RS485 → WiFi Adapter — Build Plan

ESP32-C6-Zero-M + MAX485 gateway that bridges Modbus RTU (RS485) to Modbus TCP over WiFi,
with an open setup Access Point + captive portal for provisioning, and a 5-second button
hold for a full factory reset.

Target compatibility: [nathanmarlor/foxess_modbus](https://github.com/nathanmarlor/foxess_modbus)
(Home Assistant integration, standard Modbus TCP client).

---

## 1. Overview

```
[RS485 bus] <-> MAX485 <-> UART + DE (ESP32-C6-Zero-M)
                              │
                              ├─ WiFi STA ── Modbus TCP :502 (gateway)
                              └─ WiFi AP  ── 192.168.4.1 captive portal (setup)
GPIO button: hold 5 s -> factory reset -> reboot into AP mode
```

- Framework: **ESP-IDF** (v5.x+), target `esp32c6`.
- WiFi side: **standard Modbus TCP server** on port 502, transparently forwarded to
  Modbus RTU on the RS485 bus.
- First boot / after factory reset: open SoftAP with a captive portal to enter WiFi
  credentials and RS485 settings.
- After provisioning: connects automatically on every boot, no button presses or passwords.

---

## 2. Hardware

### 2.1 Bill of materials

- ESP32-C6-Zero-M board (ESP32-C6, 4 MB flash)
- MAX485 module (5 V part, DE/RE available, 120 Ω terminator jumper)
- Momentary push button (to GND)
- Resistors: 10 kΩ + 18–20 kΩ for the RO divider, optional 100 nF decoupling cap
- MAX485 level shifting: **only RO** needs it (see below)

### 2.2 Wiring

MAX485 is powered from **5 V** (its datasheet specifies 4.75–5.25 V; 3.3 V is out of spec).
ESP32-C6 GPIOs are 3.3 V only, so only the MAX485 receiver output (`RO`), which swings to
5 V, must be brought down. `DI`, `DE` and `RE` are driven directly by 3.3 V logic because
the MAX485 input thresholds are VIH = 2.0 V min / VIL = 0.8 V max.

| MAX485 pin | To | Notes |
|---|---|---|
| VCC | Board **5 V** (USB VBUS) | Never 3.3 V for a genuine MAX485 |
| GND | Board GND | Common ground mandatory |
| DI | GPIO 4 (UART TX) | direct |
| RO | GPIO 5 (UART RX) via **10 kΩ / 20 kΩ divider** | 5 V → 3.33 V (18 kΩ → 3.21 V) |
| DE + RE | GPIO 3 (UART RTS) | tied together, driven by UART RS485 half-duplex mode |
| A / B | RS485 bus A–A, B–B | enable 120 Ω terminator if end of bus |
| — | 100 nF VCC–GND near MAX485 | optional decoupling |

RO divider:

```
MAX485 RO ──[ 10 kΩ ]──┬── ESP32 GPIO5 (UART RX)
                       │
                    [ 20 kΩ ]   (or 18 kΩ)
                       │
                      GND
```

| Function | ESP32-C6 GPIO | Notes |
|---|---|---|
| UART TX → MAX485 DI | GPIO 4 | |
| UART RX ← MAX485 RO | GPIO 5 | via divider |
| DE+RE | GPIO 3 (UART RTS) | `UART_MODE_RS485_HALF_DUPLEX` |
| Button | GPIO 9 (onboard BOOT button) | internal pull-up, debounced; strapping pin (hold at reset = download mode) |
| Status | onboard RGB LED (GPIO 8) if present | see LED patterns |

> Verify all GPIO choices against the ESP32-C6-Zero-M silkscreen/schematic before soldering;
> avoid strapping pins and any pins used by the onboard flash/connector. If the board exposes
> no 5 V pin, take 5 V from USB VBUS (test pad or connector side of the diode).

### 2.3 Level-shifter decision

- A dedicated level-shifter module (BSS138 / 74LVC245) also works, but a 2-resistor divider
  on RO is sufficient for UART speeds and is the recommended minimal solution.
- Do **not** level-shift DI/DE/RE — 3.3 V already exceeds MAX485 VIH (2.0 V).
- Do **not** power a genuine MAX485 from 3.3 V. If the module actually carries a 3.3 V
  part (MAX3485 / SP3485), everything can run at 3.3 V directly; check the chip marking.

---

## 3. Firmware behaviour

### 3.1 Boot logic / state machine

| State | Behaviour |
|---|---|
| No WiFi config in NVS | Start open SoftAP `ModbusAdapter-<last 4 MAC hex>` + captive portal |
| WiFi config present | STA mode, auto-connect on every boot (no user interaction, no password entry) |
| STA connected | Start Modbus TCP gateway on port 502, LED solid |
| STA fails repeatedly | Retry in background; after ~60 s without connection, return to AP + portal (LED slow blink) |
| Button held ≥ 5 s | LED fast-blinks during hold, then erase **entire** NVS config (WiFi + RS485 settings) and reboot → AP mode |

### 3.2 Button / factory reset

- Active-low button: the onboard BOOT button on GPIO 9, internal pull-up, debounced in
  software. GPIO 9 is the BOOT strapping pin, so holding it during reset still enters
  download mode; during normal operation a 5 s hold triggers the factory reset.
- ESP32-C6-Zero-M note: GPIO 6/7/23 are only rear solder pads, not on the headers; the
  header pins GPIO0–5, TX/RX, GPIO14/15 and GPIO18–22 are used instead.
- Hold timer ≥ 5000 ms triggers factory reset:
  1. LED rapid blink while held (feedback that the timer is running).
  2. Erase config NVS namespace (all settings).
  3. `esp_restart()`.
- Releasing before 5 s cancels with no side effects.

### 3.3 LED patterns

| State | Pattern |
|---|---|
| Setup AP active | fast blink (e.g. 5 Hz) |
| Connecting to WiFi | slow blink (e.g. 1 Hz) |
| Connected, gateway running | solid on |
| Button hold in progress | rapid strobe |
| Factory reset triggered | brief solid, then reboot |

### 3.4 WiFi setup Access Point + captive portal

- Open SoftAP, SSID `ModbusAdapter-<last 4 MAC hex>`, IP `192.168.4.1`.
- Captive portal:
  - Wildcard DNS server answering all A queries with the AP IP.
  - DHCP option 114 (captive portal URI) where supported.
  - HTTP 404 handler → `303 See Other` to `/` so the portal pops up on iOS/Android/Windows.
- Portal page (`GET /`):
  - WiFi **SSID** field + **Scan** button listing nearby networks.
  - WiFi **password** field.
  - RS485 settings: **baud** (9600 / 19200 / 38400 / 57600 / 115200), **parity** (N/E/O),
    **stop bits** (1/2), RTU **response timeout** (default 1000 ms).
  - Optional: **fixed unit-ID filter** (disabled by default — an active filter breaks
    foxess_modbus autodetection on other unit IDs).
  - Optional: **protocol** selector — Modbus TCP (default) or RTU over TCP.
  - Optional: **static IP** for STA mode (or rely on DHCP reservation).
- Submit (`POST /save`):
  - Validate inputs, save to NVS, apply RS485 UART settings.
  - Show "Saved, connecting…" page, switch to STA.
  - On `got IP`: show success page with the assigned IP.
  - On failure after N attempts/timeout: show error and stay/revert to AP.
- Re-provisioning while connected: optional small HTTP status/config page reachable on the
  STA IP and/or mDNS `modbus-xxxx.local` (nice to have).

### 3.5 Modbus TCP → RTU gateway

- TCP server on **port 502**, listens on the STA interface, supports **multiple concurrent
  clients** (e.g. several inverters, or HA plus a Modbus diagnostic tool).
- mDNS hostname `modbus-xxxx.local`.
- Per request:
  1. Receive MBAP frame from TCP client (transaction ID, protocol ID, length, unit ID, PDU).
     Handle fragmented and coalesced frames.
  2. Acquire the RS485 bus mutex (one RTU transaction at a time, fair queue).
  3. Build RTU ADU: unit ID + PDU + CRC16.
  4. Send over UART with DE asserted automatically (RS485 half-duplex mode).
  5. Wait for the RTU response with the configured timeout (default ~1 s).
  6. Verify CRC; strip CRC; rebuild MBAP with the original transaction ID and unit ID.
  7. Send response back to the **originating** TCP connection.
- On RTU timeout / CRC error / no slave: return Modbus exception **0x0B**
  (gateway target device failed to respond) so the client retries cleanly instead of hanging.
- Pass all function codes through transparently; explicitly covered by tests:
  `0x03` read holding registers, `0x04` read input registers, `0x06` write single register,
  `0x10` write multiple registers.
- Broadcast (unit ID 0) write requests: forward without expecting a response.
- Set `TCP_NODELAY` on accepted sockets, keep persistent connections open, handle abrupt
  client disconnects.
- Optional alternative mode: **RTU over TCP** — raw RTU frames over TCP without MBAP.

### 3.6 foxess_modbus compatibility

Derived from `custom_components/foxess_modbus/client/modbus_client.py`,
`custom_modbus_tcp_client.py` and `flow/adapter_flow_segment.py`:

| Requirement | Detail |
|---|---|
| Protocol | Standard Modbus TCP (MBAP), default **port 502** |
| Unit / slave ID | Default **247**; passed through to RTU unchanged; must answer for any unit ID (autodetect probes) |
| Function codes | `0x03`, `0x04`, `0x06`, `0x10` |
| Connection style | One persistent TCP connection per inverter, reused for polling; client reconnects after drop; server uses `TCP_NODELAY` |
| Multiple clients | Several inverters (or HA + Modbus Poll) connect to the same `host:502` simultaneously |
| No crossed responses | foxess_modbus warns about adapters that let two requests reach the inverter at once; the gateway serializes the RS485 bus so at most one RTU transaction is in flight |
| Timing | Client timeout ≈ 3 s with 3 retries and `retry_on_empty`; gateway RTU timeout (~1 s) must be shorter and return exception `0x0B` |
| Framing | One complete MBAP frame per response; tolerate fragmented/coalesced request frames |
| Serial settings | 9600 8N1 default (FoxESS norm), configurable in portal |
| HA setup | Host = ESP32 IP, port `502`, slave `247` (or autodetect), protocol `TCP` |

The optional `RTU_OVER_TCP` mode of foxess_modbus is covered by the portal protocol selector.

### 3.7 Configuration storage (NVS)

Single namespace, e.g. `modbus_gw`:

| Key | Type | Default |
|---|---|---|
| `wifi_ssid` | string | — (presence gates AP vs STA boot) |
| `wifi_pass` | string | — |
| `baud` | uint32 | 9600 |
| `parity` | uint8 | 0 = none |
| `stop_bits` | uint8 | 1 |
| `rtu_timeout_ms` | uint32 | 1000 |
| `unit_filter_enabled` | bool | false |
| `unit_filter_id` | uint8 | 247 |
| `protocol` | uint8 | 0 = Modbus TCP, 1 = RTU over TCP |
| `static_ip_enabled` | bool | false |
| `static_ip` / `netmask` / `gateway` | string | — |

Factory reset erases the whole namespace.

---

## 4. Code layout (ESP-IDF, target `esp32c6`)

```
CMakeLists.txt
sdkconfig.defaults
main/
  main.c                 boot flow, state machine glue
components/
  config_store/          NVS load / save / erase, defaults
  wifi_manager/          AP, STA, reconnect logic, event handlers, AP fallback
  provisioning/          wildcard DNS server, HTTP server, portal HTML, WiFi scan
  rs485/                 UART init (RS485 half-duplex), CRC16, transact() with timeout
  modbus_gateway/        TCP server, MBAP framing, RTU bridge, exception handling
  button/                5 s hold detection + callback, debounce
  status_led/            LED pattern driver
```

---

## 5. Testing plan

1. `idf.py set-target esp32c6 && idf.py build flash monitor`.
2. **First boot**: join `ModbusAdapter-XXXX`, captive portal appears automatically; enter
   WiFi credentials + 9600 8N1; device reboots/connects and shows its IP.
3. **Gateway**: PC with USB-RS485 adapter + Modbus slave simulator (diagslave / Modbus Slave).
   Poll from `pymodbus` / Modbus Poll at `<device-ip>:502` — read holding registers (`0x03`),
   input registers (`0x04`), write single (`0x06`), write multiple (`0x10`).
4. **foxess_modbus**: point the HA integration at the ESP32 with the simulated inverter
   (TCP, port 502, slave 247, 9600 8N1); confirm autodetect + polling works.
5. **Concurrency**: two clients simultaneously polling different unit IDs / same bus —
   no crossed responses, no hangs.
6. **Error cases**: wrong WiFi password; absent slave → exception `0x0B` within ~1 s;
   unplug/replug RS485; client reconnect after WiFi blip.
7. **Factory reset**: hold button 5 s → LED rapid blink → reboot into AP → re-provision.
8. **Fallback**: configured WiFi disappears → after ~60 s device returns to AP mode.

---

## 6. Assumptions / open items

- Automatic AP fallback after ~60 s of failed WiFi connection (assumed yes).
- Static IP is optional in the portal; DHCP reservation is the simpler alternative.
- Pin numbers to be verified against the actual ESP32-C6-Zero-M schematic before soldering.
- MAX485 module: genuine 5 V part → 5 V supply + RO divider as described above.
