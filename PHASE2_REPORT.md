# Phase 2 Report: Automatic Distress Detection

**Precondition gate:** passed. Phase 1 and Phase 1.5 were all present in the code at `24aa11c`.

**Your hardware answers:** 2S battery (8.4 V max), ESP32 DevKit V1 30-pin, water sensor not bought yet, no real route coordinates yet.

## What changed

| Commit | Task | Summary |
|---|---|---|
| `da39d40` | P2.1 battery | GPIO34 divider (220k/100k), `analogReadMilliVolts`, 16-sample average every 5 s, `battLow` after 3 readings. Generic backend parser; nan/inf rejected. |
| `2b4ff5b` | P2.2 filter | Complementary filter at 100 Hz with gyro offsets, wrap-safe across ±180°. Still-only calibration with bounded retries. `IMU_LOG` for the side-by-side comparison. |
| `41e67ae` | P2.3 capsize | 45° for 10 s → SOS type 2 through the shared `raiseSos()`. Re-arm below 35° for 5 s. `sosType` field; backend and dashboard show the cause. |
| `edbf18a` | P2.4 water | Float switch (default) or pulsed probe. 500 ms sampling, 3 s confirm → SOS type 3, re-arm after 10 s dry. |
| `4247e59` | P2.5 route | `route.json` (ships empty, so disabled), `route.py` equirectangular corridor, off/on-route events after 5 consecutive valid fixes, `/route_events`. |
| `aec6e7f` | review fixes | See below. |
| docs | | `README.md` (pin, payload and config tables, wiring), `TEST_PLAN.md` (P2.1–P2.5), this report. |

**Payload order.** `bootId` (Phase 1.5) already held field 14, so the Phase 2 fields follow it:
`…,gpsUtc,bootId,battV,battLow,sosType,water` (18 fields). Append-only was kept.

**SOS type rule.** A trigger during an active window creates no new sosId and does not change the event's type: the first trigger wins. The backend stores one type per event, so a change could not be shown.

## Airtime check after the payload grew

| | Before Phase 2 | After |
|---|---|---|
| Worst-case packet | 103 B | 115 B (`LORA_MAX_PAYLOAD` 116) |
| Max airtime, SF9/125 kHz/CR4/5 | 574 ms | **615 ms** |
| 2 × airtime vs `SEND_INTERVAL` 2000 ms | 1148 < 2000 | **1231 < 2000** ✓ |
| 2 × airtime vs `SOS_REPEAT_MS` 3000 ms | ✓ | **1231 < 3000** ✓ |
| Worst-case duty cycle, normal / SOS | 28.7 % / 19.1 % | **30.8 % / 20.5 %** |

The `static_assert`s enforce this at compile time. Duty cycle must still be checked against NTC rules.

## Independent review (goat-review): verdict FAIL, fixed in `aec6e7f`

- **A1 (high):** a capsize or flood that outlasted the 30 s window made the boat send `sos=0` while still inverted or flooded. The window is now extended (same sosId) while the condition persists.
- **A2:** window expiry now runs before the triggers.
- **A3:** a missing MPU6050 halted the whole boat, including the SOS button. It now runs without tilt and reports `imu_fail`.
- **B1:** a route-check exception could lose the SOS in the same packet. SOS is now handled first and the route check is guarded.
- **B2:** oversized ints caused a 500 on `/data`. They are now range-checked.
- **C3:** a 16-bit sosId tag collision across reboots could swallow a real SOS. SOS dedupe now includes `boot_id`.
- **Docs only:** a normally-closed float is fail-safe; the 100 nF capacitor is required; the probe only senses below ~15 kΩ.
- **Not fixed (noted):** antimeridian longitude wrap (irrelevant here); a lock on the route monitor (the gateway POSTs one at a time).

## What was verified and how

| Check | Kind | Result |
|---|---|---|
| Boat sketch, float build and probe build | compile-only | builds; all `static_assert`s pass |
| Filter: steady state, convergence, gyro integration, no collapse at ±180° | compile-time simulation of the exact firmware code | pass. Naive-formula mutation fails the build |
| Tilt alarm: hold, 9 s tilt, rocking 40/50°, hysteresis band, re-arm + second alarm, inverted | compile-time simulation at 100 Hz | pass. No-hysteresis and timer-never-resets mutations fail the build |
| Water: 3 s confirm, splash, intermittent, restart on dry sample, clear + second alarm | compile-time simulation at 500 ms | pass. Dry-doesn't-reset mutation fails the build |
| Gateway sketch | compile-only | builds; shared radio block identical |
| `python test_backend.py` | host test | **8/8 pass** |
| `python test_route.py` (synthetic route) | host test | **8/8 pass**. Freshness, streak, threshold and clamp mutations each fail a test |
| Dashboard JS | syntax only (`node --check`) | OK. Not opened in a browser |

During the work, my first `test_route.py` run failed one test. The test was wrong: its flapping sequence left a streak of 1, and the monitor's behaviour was correct. I fixed the test and committed with the fix noted.

## Needs your hardware and measurements

- **Battery:** fit the 220k/100k divider plus a 100 nF capacitor, measure R1/R2, and set `DIVIDER_RATIO`. Then run P2.1: ≥ 5 voltages against a multimeter.
- **Filter:** bench angles of 0/15/30/45° against an inclinometer. Do the **gyro sign check**: the sign was derived, not measured. Also run the shake test and calibration rejection.
- **Capsize:** 20 holds, 20 false-alarm trials, window extension, IMU disconnected.
- **Water:** buy a sensor (a normally-closed float switch is recommended) and set `WATER_SENSOR_PROBE` / `WATER_FLOAT_WET_LEVEL`. Then 20 fill and 20 splash trials.
- **Route:** put the real route and corridor width in `route.json`, then run the field test.
- **Thresholds:** every PLACEHOLDER (README tables) still needs justifying from that data.

## Claims this phase does NOT support

Real capsize detection on a vessel at sea (bench only), flood volume measurement, battery runtime prediction beyond a measured discharge test, navigation safety, rescue notification, marine durability.
