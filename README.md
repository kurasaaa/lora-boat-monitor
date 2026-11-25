# LoRa Boat Monitor

**Presenting or setting up, and not a programmer? Read [`STUDENT_GUIDE.md`](STUDENT_GUIDE.md).**

ESP32 boat unit → LoRa (433 MHz) → ESP32 gateway → Wi-Fi → Flask backend (`backend.py`) → dashboard (`templates/dashboard.html`).

Verification status of every feature is tracked in `TEST_PLAN.md`. Firmware is **compile-only** verified until bench results are recorded there. Backend logic is verified by host tests (`python test_backend.py`, `python test_route.py`).

## Pin table — boat (ESP32 DevKit V1, 30-pin)

| GPIO | Use | Notes |
|---|---|---|
| 26 | GPS RX (ESP32 ← GPS TX) | UART2 |
| 27 | GPS TX (ESP32 → GPS RX) | UART2 |
| 5 | LoRa SS | VSPI CS |
| 18 / 19 / 23 | LoRa SCK / MISO / MOSI | VSPI default bus |
| 14 | LoRa RST | |
| 4 | LoRa DIO0 | |
| 21 / 22 | MPU6050 SDA / SCL | I2C |
| 13 | SOS button to GND | `INPUT_PULLUP`, FALLING interrupt |
| 34 | Battery divider midpoint | ADC1_CH6, input-only, no internal pull |
| 33 | Water sensor sense | float: `INPUT_PULLUP`; probe: `INPUT_PULLDOWN` |
| 25 | Water probe drive | probe build only; HIGH only while sampling |

The gateway uses the same LoRa pins (5, 14, 4 and the VSPI bus).

## Wiring for Phase 2 sensors (you build this)

**Battery (2S Li-ion/LiPo, 8.4 V max):** battery + → R1 220 kΩ → GPIO34 → R2 100 kΩ → GND, with battery − tied to ESP32 GND.
- 8.4 V gives 2.625 V at the pin, below the ~3.1 V usable ADC range at 11 dB attenuation.
- **Fit a 100 nF capacitor from GPIO34 to GND (across R2).** The divider's ~69 kΩ source impedance is too high for the ESP32 ADC on its own, and readings will be low and noisy without it.
- Measure R1 and R2 with a multimeter and set `DIVIDER_RATIO = (R1 + R2) / R2` in `boatESP32.ino`. The nominal value is 3.2.
- The divider draws about 26 µA continuously.
- This cannot measure a USB power bank's internal cell.

**Water sensor:** pick one and set `WATER_SENSOR_PROBE` in `boatESP32.ino`.
- **Float switch (default, `0`, recommended):** wire it between GPIO33 and GND.
  - **Prefer a normally-closed float** (opens when lifted, `WATER_FLOAT_WET_LEVEL = HIGH`). It is fail-safe: a broken or unplugged wire reads *wet* and raises the alarm.
  - The default `LOW` assumes a normally-open float that *closes* when lifted. With that type, a broken wire reads dry.
- **Two-wire conductive probe (`1`):** one electrode to GPIO25 (drive), the other to GPIO33 (sense, internal pull-down).
  - The probe is powered only for ~100 µs per 500 ms sample, to slow electrolytic corrosion. Salt water will still corrode the electrodes, so inspect them.
  - The read is digital against the ~45 kΩ internal pull-down (Vih ≈ 0.75 VDD), so it reads wet only below roughly 15 kΩ between the electrodes. Salt water should trigger it; fresh water likely will **not**. Bench-test with the actual water.

## Payload (boat → gateway → backend)

Comma-separated ASCII, one LoRa packet. Fields are only ever **appended**. Older firmware stops early, and the backend accepts 9, 13, 14, 16, 17 or 18 fields.

| # | Field | Type / format | Since | Notes |
|---|---|---|---|---|
| 1 | boat id | `B1` | v0 | |
| 2 | gpsFix | 0/1 | v0 | 1 only if fix valid **and** age < 3 s |
| 3 | lat | deg, 6 dp | v0 | 0.000000 when gpsFix=0 |
| 4 | lon | deg, 6 dp | v0 | 0.000000 when gpsFix=0 |
| 5 | speedKmph | 1 dp | v0 | 0 when gpsFix=0 |
| 6 | roll | deg, 1 dp | v0 | complementary-filtered since P2.2 |
| 7 | pitch | deg, 1 dp | v0 | complementary-filtered since P2.2 |
| 8 | seaCondition | `calm`/`rough`/`imu_fail` | v0 | tilt label, **not** a sea-state measurement; `imu_fail` = no MPU6050 at boot (tilt alarm off) |
| 9 | sos | 0/1 | v0 | 1 during the boat's 30 s latch window |
| 10 | seq | uint32 | P1 | +1 per packet; restarts at 0 on reboot |
| 11 | fixAgeMs | int | P1 | GPS fix age, capped 999999; −1 = never had a fix |
| 12 | sosId | uint32 | P1 | 0 when sos=0; high 16 bits = bootId high 16 bits |
| 13 | gpsUtc | `HHMMSScc` | P1 | 0 if no GPS time; can be ~1 s stale |
| 14 | bootId | uint32 | P1.5 | random per boot; backend dedupes on (boat, bootId, seq) |
| 15 | battV | V, 2 dp | P2.1 | −1.00 until first reading |
| 16 | battLow | 0/1 | P2.1 | 3 consecutive readings below `BATT_LOW_V` |
| 17 | sosType | 0–3 | P2.3 | 0 none, 1 button, 2 auto_tilt, 3 water |
| 18 | water | 0/1 | P2.4 | ingress confirmed (after `WATER_CONFIRM_MS`) |

Worst-case length is 115 B (`LORA_MAX_PAYLOAD = 116`). Max airtime at SF9 / 125 kHz / CR4/5 is **615 ms**, against `SEND_INTERVAL` 2000 ms and `SOS_REPEAT_MS` 3000 ms. A `static_assert` enforces airtime × 2 < interval. Worst-case duty cycle is 30.8 % normal and 20.5 % during the SOS window. Check this against NTC rules.

Gateway JSON to `/data`: `{"raw": "<payload>", "rssi": n, "rx_ms": n, "age_ms": n, "queued": bool, "via": "<relay id or empty>"}`. A relay re-sends a boat packet as `R1|<payload>`; the gateway strips the prefix into `via`, and then `rssi` is relay→gateway.

## Config constants

Boat values marked **PLACEHOLDER** are starting points that still need to be justified in the study.

### Shared radio block (identical in both sketches)

| Constant | Value | Meaning |
|---|---|---|
| `LORA_FREQ` | 433E6 | Hz |
| `LORA_SF` | 9 | spreading factor |
| `LORA_BW` | 125000 | Hz |
| `LORA_TX_POWER` | 17 | dBm (check NTC limits) |
| `SEND_INTERVAL` | 2000 ms | periodic packet |
| `LORA_MAX_PAYLOAD` | 116 B | airtime budget |

### Boat: SOS

| Constant | Value | Meaning |
|---|---|---|
| `SOS_HOLD_MS` | 30000 ms | boat latch window |
| `SOS_REPEAT_MS` | 3000 ms | repeat during the window |
| `SOS_REARM_MS` | 200 ms | button re-arm |
| `SOS_DEBOUNCE_DELAY` | 50 ms | button debounce |

### Boat: battery (P2.1)

| Constant | Value | Status |
|---|---|---|
| `DIVIDER_RATIO` | 3.2 | **fill in from measured resistors** |
| `BATT_LOW_V` | 6.8 V | PLACEHOLDER (3.4 V/cell) |
| `BATT_SAMPLE_MS` | 5000 ms | PLACEHOLDER |
| `BATT_SAMPLES` | 16 | samples averaged |
| `BATT_LOW_CONFIRM` | 3 | readings to set or clear |

### Boat: tilt filter and capsize alarm (P2.2, P2.3)

| Constant | Value | Status |
|---|---|---|
| `FILTER_ALPHA` | 0.98 | PLACEHOLDER (~0.5 s time constant at 100 Hz) |
| `IMU_PERIOD_MS` | 10 ms | 100 Hz |
| `SEA_ROUGH_DEG` | 15° | PLACEHOLDER |
| `CALIB_MAX_ACCEL_VAR` | 0.01 (m/s²)² | PLACEHOLDER |
| `CALIB_MAX_ATTEMPTS` | 5 | then zero offsets |
| `IMU_LOG` | false | true for bench logging |
| `TILT_ALARM_DEG` | 45° | PLACEHOLDER |
| `TILT_ALARM_MS` | 10000 ms | PLACEHOLDER |
| `TILT_REARM_HYST_DEG` | 10° | PLACEHOLDER (re-arm < 35°) |
| `TILT_REARM_MS` | 5000 ms | PLACEHOLDER |

### Boat: water sensor (P2.4)

| Constant | Value | Status |
|---|---|---|
| `WATER_SENSOR_PROBE` | 0 | 0 float, 1 probe |
| `WATER_FLOAT_WET_LEVEL` | LOW | depends on switch |
| `WATER_SAMPLE_MS` | 500 ms | |
| `WATER_PROBE_SETTLE_US` | 100 µs | |
| `WATER_CONFIRM_MS` | 3000 ms | PLACEHOLDER |
| `WATER_CLEAR_MS` | 10000 ms | PLACEHOLDER |

### Gateway

| Constant | Value |
|---|---|
| `HTTP_TIMEOUT_MS` | 1500 ms |
| `MDNS_TIMEOUT_MS` | 500 ms |
| `PROBE_TIMEOUT_MS` | 500 ms |
| `DRAIN_PER_LOOP` | 1 |
| `BACKOFF_MS` | 1/2/5/10 s |
| `QUEUE_CAP` | 32 packets (RAM, lost on power loss) |
| `WIFI_RETRY_MS` | 30 s (paused while a phone is on the setup hotspot) |
| `WIFI_LOST_PORTAL_MS` | 60 s without Wi-Fi, then the `Gateway-Setup` hotspot opens (non-blocking, closes when Wi-Fi is back) |
| `PORTAL_SAVE_CONNECT_S` | 3 s (blocking connect on hotspot save, under the RX symbol timeout) |

### Backend (environment variables / route.json)

| Setting | Default | Meaning |
|---|---|---|
| `SOS_WEBHOOK_ENABLED` | off | `1` to send webhooks |
| `SOS_WEBHOOK_URL` | unset | no URL in repo |
| `ROUTE_CONFIG` | `route.json` | route file path |
| `points` | `[]` | **real route from you**; empty = disabled |
| `corridor_width_m` | null | full corridor width |
| `off_route_count` | 5 | PLACEHOLDER |

## SOS rules

- One transport for every alarm: the button, the tilt alarm and the water alarm all go through `raiseSos()`. They share sosId generation, the 30 s latch, the 3 s repeat and TX priority.
- A trigger during an active window creates **no new sosId**, and the event keeps its first `sosType`. The extra trigger is only logged on Serial.
- While the tilt alarm is still latched (boat not back below 35° for 5 s) or water is still confirmed, the boat **extends** the current window at expiry. It keeps sending `sos=1` with the same sosId instead of going quiet.
- The backend logs one event per (boat, bootId, sosId).
- Clearing is an **operator action**: `POST /sos/ack {"id": n}` from the dashboard. The boat's `sos=0` never clears an alert. `/sos/ack` is unauthenticated on the LAN.

## Not supported by this system

Real capsize detection at sea (bench only), flood volume, battery runtime prediction beyond a measured discharge test, navigation safety, rescue notification, guaranteed delivery, marine durability, regulatory compliance.
