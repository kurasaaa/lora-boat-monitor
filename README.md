# LoRa Boat Monitor

A low-cost safety and tracking system for small boats. A boat unit (ESP32) sends GPS position, tilt, battery, water-ingress and SOS status over 433 MHz LoRa. A gateway (ESP32) forwards it over Wi-Fi to a Flask backend, and a web dashboard shows the fleet on a map with an SOS alarm. An optional relay unit extends range.

## Project Overview

- **Boat unit** (`boatESP32/`): reads GPS and an MPU6050, filters tilt, watches battery and water, handles the SOS button, and transmits one ASCII packet every 2 s.
- **Relay unit** (`relayESP32/`, optional): re-sends boat packets it hears as `R1|<packet>`.
- **Gateway** (`gatewayesp32/`): receives LoRa, queues up to 32 packets, and POSTs them as JSON to the backend. Wi-Fi is set up from a phone through a `Gateway-Setup` hotspot.
- **Backend** (`backend.py`): Flask + SQLite. Parses and de-duplicates packets, logs SOS events, computes trip status, optionally checks a route corridor, and serves the dashboard.
- **Dashboard** (`templates/dashboard.html`): map (Leaflet), boat cards, SOS alarm with acknowledge, multi-boat selector.

## Engineering Background

_Not documented in the project files_ beyond the design goals below. The code states these design goals: alarms must not be silenced by the boat itself (only an operator acknowledges), no single failure of the IMU, Wi-Fi or backend may stop the SOS path, and LoRa airtime is checked at compile time against the send interval.

## Components and Hardware

| Part | Purpose | Specs / notes from the files |
|---|---|---|
| ESP32 DevKit V1, 30-pin (boat, gateway, relay) | Controller | One per unit |
| Ai-Thinker Ra-01 LoRa module (per `Files/*_DESIGN.png`) | 433 MHz radio | Labelled 410-525 MHz, +18 dBm in the diagrams; used at 433 MHz, 17 dBm |
| GPS module (labelled NEO M8N in `Files/INTERNAL_DESIGN.png`) | Position, speed, UTC | UART2 at 9600 baud |
| MPU6050 | Roll and pitch | I2C |
| Push button | Manual SOS | To GND, internal pull-up |
| Battery divider 220 kOhm / 100 kOhm + 100 nF | Battery voltage | For a 2S pack (8.4 V max) |
| Water sensor (one of three build options) | Water ingress | Analog module (default), float switch, or two-wire probe |
| Enclosures | Boat and gateway boxes | Shown in `Files/EXTERNAL_DESIGN.png`; no waterproofing tested |

Wiring diagrams (Cirkit Designer): [`Files/INTERNAL_DESIGN.png`](Files/INTERNAL_DESIGN.png), [`Files/EXTERNAL_DESIGN.png`](Files/EXTERNAL_DESIGN.png). The diagrams predate the battery and water sensors; the tables below come from the code.

## Software and Technologies

- Firmware: Arduino C++ for ESP32. Libraries (from `#include`): TinyGPS++, LoRa (sandeepmistry), Adafruit MPU6050 and Adafruit Sensor, WiFiManager, ESPmDNS, HTTPClient, Preferences.
- Backend: Python, Flask, requests, zeroconf (`requirements.txt`); SQLite database `boat_log.db`; weather from the Open-Meteo API.
- Dashboard: single HTML page with Leaflet 1.9.4 (cdnjs) and Esri dark-gray tiles, so the dashboard needs internet access for the map.

## System Architecture

```mermaid
flowchart LR
  B[Boat ESP32<br/>GPS, MPU6050, battery,<br/>water, SOS button] -- LoRa 433 MHz --> G[Gateway ESP32]
  B -. LoRa .-> R[Relay ESP32<br/>optional] -. "R1|packet" .-> G
  G -- "Wi-Fi, HTTP POST /data" --> S[Flask backend<br/>SQLite]
  S --> D[Dashboard<br/>map, status, SOS]
  S -. optional webhook .-> W[SOS webhook URL]
```

The gateway finds the backend by mDNS (`boatserver`). Gateway and laptop must be on the same 2.4 GHz network.

## Working Principle

1. Every 2 s the boat builds an 18-field CSV packet (see payload table) and transmits it.
2. The gateway receives it, adds RSSI and timing, and POSTs JSON `{"raw", "rssi", "rx_ms", "age_ms", "queued", "via"}` to `/data`. If the backend is down it queues up to 32 packets in RAM and retries with 1/2/5/10 s backoff.
3. The backend validates the field count (9, 13, 14, 16, 17 or 18), drops duplicates on `(boat, bootId, seq)`, stores the packet, and updates the latest state per boat.
4. If `sos=1`, the backend logs one event per `(boat, bootId, sosId)` and optionally calls the webhook.
5. The dashboard polls `/latest` and shows position, status, battery, tilt, SOS cause and relay path. An SOS stays active until an operator presses Acknowledge (`POST /sos/ack`).
6. A relay, if present, repeats boat packets with an `R1|` prefix; the gateway strips it into `via` and the backend drops the copy if it also heard the boat directly.

## Circuit Connections and Pin Configuration

Boat (ESP32 DevKit V1, 30-pin):

| GPIO | Use | Notes |
|---|---|---|
| 26 / 27 | GPS RX / TX | UART2 |
| 5 | LoRa SS | VSPI CS |
| 18 / 19 / 23 | LoRa SCK / MISO / MOSI | VSPI default |
| 14 | LoRa RST | |
| 4 | LoRa DIO0 | |
| 21 / 22 | MPU6050 SDA / SCL | I2C |
| 13 | SOS button to GND | `INPUT_PULLUP`, falling-edge interrupt |
| 34 | Battery divider midpoint | ADC1, input-only |
| 33 | Water sensor sense | analog (default, no pull-up), float (`INPUT_PULLUP`) or probe (`INPUT_PULLDOWN`) |
| 25 | Water probe drive | probe build only |

Gateway and relay use the same LoRa pins (5, 14, 4 and the VSPI bus).

Battery: pack + -> 220 kOhm -> GPIO34 -> 100 kOhm -> GND, battery - to ESP32 GND, 100 nF from GPIO34 to GND. 8.4 V gives 2.625 V at the pin. Set `DIVIDER_RATIO = (R1+R2)/R2` (nominal 3.2) from measured resistor values.

Water sensor, selected in `boatESP32.ino`: `WATER_SENSOR_ANALOG 1` (current setting: red S/+/- module, power + from 3.3 V, wet above `WATER_ANALOG_WET_MV` = 1000 mV, placeholder to calibrate), otherwise `WATER_SENSOR_PROBE` 0 = float switch (prefer normally-closed: broken wire reads wet) or 1 = conductive probe (reads wet only below about 15 kOhm; fresh water likely will not trigger it).

### Payload (boat to backend)

Comma-separated, fields only ever appended.

| # | Field | Notes |
|---|---|---|
| 1 | boat id | e.g. `B1` |
| 2 | gpsFix | 1 only if fix valid and age < 3 s |
| 3, 4 | lat, lon | 6 dp |
| 5 | speedKmph | |
| 6, 7 | roll, pitch | filtered, degrees |
| 8 | seaCondition | `calm`, `rough` (tilt label, not sea state) or `imu_fail` |
| 9 | sos | 1 during the 30 s latch window |
| 10 | seq | +1 per packet |
| 11 | fixAgeMs | -1 = never had a fix |
| 12 | sosId | 0 when no SOS |
| 13 | gpsUtc | `HHMMSScc` |
| 14 | bootId | random per boot |
| 15 | battV | -1.00 until first reading |
| 16 | battLow | 0/1 |
| 17 | sosType | 0 none, 1 button, 2 auto_tilt, 3 water |
| 18 | water | 0/1 |

### Key constants

| Constant | Value |
|---|---|
| `LORA_FREQ`, `LORA_SF`, `LORA_BW`, `LORA_TX_POWER` | 433E6, 9, 125000 Hz, 17 dBm (identical in all three sketches) |
| `SEND_INTERVAL` | 2000 ms |
| `LORA_MAX_PAYLOAD` | 116 B (worst case 115) |
| `SOS_HOLD_MS` / `SOS_REPEAT_MS` | 30000 / 3000 ms |
| `BATT_LOW_V` | 6.8 V (placeholder) |
| `FILTER_ALPHA` | 0.98 (placeholder) |
| `SEA_ROUGH_DEG` | 15 deg (placeholder) |
| `TILT_ALARM_DEG` / `TILT_ALARM_MS` | 45 deg / 10000 ms (placeholders) |
| `WATER_CONFIRM_MS` / `WATER_CLEAR_MS` | 3000 / 10000 ms (placeholders) |
| Gateway `QUEUE_CAP`, `HTTP_TIMEOUT_MS`, `WIFI_LOST_PORTAL_MS` | 32, 1500 ms, 60000 ms |
| Backend `NO_SIGNAL_TIMEOUT`, `EXPECTED_TRIP_DURATION`, `OVERDUE_GRACE_PERIOD` | 60 s, 30 min, 5 min |

## Control Logic and Algorithms

**Tilt filter (complementary, 100 Hz):** the gyro-predicted angle is corrected by the accelerometer angle, wrap-safe across +/-180 deg.

```cpp
return wrap180(predicted + (1.0f - FILTER_ALPHA) * wrap180(accelAngle - predicted));
```

Gyro offsets are calibrated only while the board is still (bounded retries, then zero offsets). A missing MPU6050 reports `imu_fail`; the boat keeps running and the SOS button still works.

**Capsize alarm:** tilt above 45 deg continuously for 10 s raises SOS type 2. It re-arms only after 5 s below 35 deg (10 deg hysteresis).

**Water alarm:** sampled every 500 ms; wet for 3 s raises SOS type 3; dry for 10 s clears the condition.

**SOS state:** button, tilt and water all go through one `raiseSos()`. A trigger during an active window creates no new sosId and keeps the first type. While tilt or water persists the window is extended with the same sosId. The boat never clears an alert; only `POST /sos/ack` does.

**Battery:** 16 samples averaged every 5 s via `analogReadMilliVolts`; `battLow` needs 3 consecutive readings below 6.8 V to set or clear; a pin below 300 mV means "divider not wired" and reports -1.

**Airtime check:** a constexpr Semtech AN1200.13 airtime function and `static_assert`s require 2 x airtime < `SEND_INTERVAL`. Reported worst case at SF9/125 kHz: 615 ms; duty cycle 30.8 % normal, 20.5 % during SOS (to be checked against NTC rules).

**Route corridor (backend, `route.py`):** equirectangular projection (`x = R*dlon*cos(lat0)`, `y = R*dlat`, R = 6371000 m) and point-to-segment distance. A position is off-route beyond `corridor_width_m / 2`; `off_route_count` (5) consecutive valid fixes raise `off_route` / `on_route` events. Disabled while `route.json` has no points.

**Trip status:** `no_data`, `lost_contact` (> 60 s silent), `overdue` (elapsed > 30 min + 5 min grace), else `on_time`.

## Installation and Setup

Backend and dashboard (Python 3):

```bash
pip install -r requirements.txt
python backend.py            # http://localhost:5000
```

On Windows, double-click `START_DASHBOARD.bat` (needs Python installed with "Add python.exe to PATH"; keep the black window open, because closing it stops the dashboard). Optional environment variables: `SOS_WEBHOOK_ENABLED=1`, `SOS_WEBHOOK_URL`, `ROUTE_CONFIG` (default `route.json`).

Firmware (Arduino IDE or arduino-cli, ESP32 board package):

1. Install the libraries listed above.
2. Copy `gatewayesp32/secrets.example.h` to `gatewayesp32/secrets.h` (gitignored) and set `GATEWAY_AP_PASSWORD` (8+ characters). `WIFI_SSID` / `WIFI_PASS` are optional first-boot defaults.
3. Give each boat a unique `BOAT_ID`; keep the radio block identical in all sketches; set the water sensor option and `DIVIDER_RATIO`.
4. Flash `boatESP32`, `gatewayesp32` and optionally `relayESP32`.
5. Power the gateway. If it does not know the Wi-Fi (new place or network), it opens a `Gateway-Setup` hotspot about 1 minute after losing Wi-Fi, or right after switching on. Join it from a phone with the `GATEWAY_AP_PASSWORD`, open `192.168.4.1` if the setup page does not appear, tap Configure WiFi, pick the network and Save. The hotspot disappears when it worked; if it returns after about a minute, the password was wrong. The gateway works on 2.4 GHz Wi-Fi only, and the gateway and laptop must be on the same network.

For a route alert, fill in `points` and `corridor_width_m` in `route.json` and restart the backend.

## Testing and Validation

- **Host tests (run):** `python test_backend.py` (11 tests) and `python test_route.py` (8 tests) pass without hardware.
- **Compile-time checks:** airtime, filter, tilt and water logic simulations are `static_assert`s in the firmware.
- **Firmware on hardware:** compile-only; no bench or field results are recorded. Planned procedures (packet delivery ratio by SF and distance, SOS capture, GPS-loss behaviour, backend outage queue replay).
- Values marked placeholder in the code are not yet justified by measurement.

## Limitations and Future Improvements

- Not supported: real capsize detection at sea (bench only), flood volume, battery runtime prediction, navigation safety, rescue-service notification, guaranteed delivery, waterproofing, regulatory compliance.
- Gateway queue is RAM only (32 packets, lost on power loss); `/sos/ack` is unauthenticated on the LAN.
- The analog water sensor is not fail-safe if its signal wire comes loose.
- Not fixed, per the Phase 2 review: antimeridian longitude wrap and a lock on the route monitor.
- Next steps implied by the files: bench and field testing, calibrating the placeholder constants, entering the real route.

## Repository Structure

```
backend.py            Flask backend
route.py, route.json  route corridor logic and config
templates/dashboard.html
requirements.txt, START_DASHBOARD.bat
test_backend.py, test_route.py
boatESP32/boatESP32.ino
gatewayesp32/gatewayesp32.ino, secrets.example.h
relayESP32/relayESP32.ino
Files/EXTERNAL_DESIGN.png, INTERNAL_DESIGN.png
README.md
```
