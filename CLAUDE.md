# CLAUDE.md — Firmware & Gateway Reliability Fix (Phase 1)

## Scope and authority
This task fixes confirmed defects in `boatESP32.ino` and `gatewayesp32.ino`.
Read the project context file (`lora.md` / existing CLAUDE.md) first; it remains
the source of truth for terminology and claim boundaries.

IN SCOPE: boat firmware, gateway firmware, payload extension, a bench-test plan.
CONDITIONAL: backend/dashboard changes — only after you have located and read
their source. If backend source is not in the repo, STOP at the payload step and
report what the backend must change; do not guess its parser.
OUT OF SCOPE: mesh relay, passenger counting, new hardware, SD cards, Raspberry
Pi, LoRa downlink ACKs, dashboard redesign.

Work in the task order below. One task = one commit. Do not combine.

## Ground rules
- Verify library behavior against the INSTALLED library source (check
  `~/Arduino/libraries/LoRa/src/LoRa.cpp`, TinyGPSPlus source) before relying
  on any claim marked "verify" below. Report what you found.
- Preserve the pinout (GPS 26/27, LoRa SS 5 / RST 14 / DIO0 4, I2C 21/22, SOS 13).
- Keep all radio parameters in ONE shared block at the top of each sketch,
  identical on both devices. Add a comment that both must match.
- Existing payload fields keep their order. New fields are APPENDED only.
- No blocking work in the ISR. No unbounded retries anywhere.
- Never claim a test passed unless it was run on hardware. Label checks as:
  compile-only / static review / bench test / field test.
- No Wi-Fi passwords or secrets in committed source. Use a gitignored
  `secrets.h` with a committed `secrets.example.h`.

## Confirmed / suspected defects being fixed

| ID | Defect | Evidence | Status |
|---|---|---|---|
| C1 | Radio config called before `LoRa.begin()`; begin() resets the chip, so SF12/20 dBm likely never applied (actual SF7/17 dBm) | both sketches, setup() order | Order confirmed; effect: VERIFY via `LoRa.dumpRegisters()` reg 0x1E bits 7-4 |
| C2a | SOS sent in exactly one packet, no event ID, no repeat | `checkSosButton()` | Confirmed |
| C2b | SOS re-arm only happens if release bounces; clean release leaves `debouncedSosState` LOW and the next press is silently ignored | ISR is FALLING-only; HIGH branch needs a falling edge while pin reads HIGH | Confirmed logic |
| C2c | `endPacket(true)` is async; a send while TX is in flight makes `beginPacket()` return 0, return value ignored → packet (incl. SOS) lost/corrupted | `sendPacket()` | VERIFY in LoRa.cpp |
| C3 | `gps.location.isValid()` stays true after fix loss → stale coords sent as `gpsFix=1` | `sendPacket()` | VERIFY in TinyGPS++ source |
| C4a | Any failed POST sets `backendResolved=false`; re-resolve only on 30 s timer → up to 30 s of dropped packets | gateway `forwardToBackend()` / `loop()` | Confirmed |
| C4b | 8 s HTTP timeout blocks loop; single-packet radio FIFO can be overwritten meanwhile | `http.setTimeout(8000)` | Confirmed block; overwrite: likely |
| C4c | `wm.autoConnect()` has no portal timeout; open setup hotspot | gateway setup() | Confirmed |
| C5 | Payload CRC not enabled; no sequence number | both sketches | CRC default: VERIFY |

Also note but do not "fix" beyond comments: gyro offsets unused; roll/pitch are
accelerometer-only (motion contaminates them); lat/lng as `float` (~1 m
resolution) — switch to `double` in Task 3 since the line is touched anyway.
Remove/correct the misleading comment claiming `endPacket()` blocks for 1.5–2 s.

## Task 1 — Radio correctness (both sketches)
1. Move `setSpreadingFactor`, `setSignalBandwidth`, `setTxPower` AFTER a
   successful `LoRa.begin()`. Call `LoRa.enableCrc()` on both devices.
2. Make SF, BW, TX power, and SEND_INTERVAL compile-time constants in one block.
   Default: SF9, 125 kHz, TX 17 dBm, SEND_INTERVAL 2000 ms. Add a comment with
   the computed airtime for the max payload at that SF, and a static_assert or
   startup warning if airtime × safety factor ≥ SEND_INTERVAL.
   Do NOT pick SF12 with a ≤ 3 s interval.
3. At startup, print SF/BW read back from the radio registers (or
   `dumpRegisters`) so the actual config is visible on Serial.
4. TX-busy handling: never write a packet while one is in flight. Replace
   fire-and-forget with a pending-send mechanism: if `beginPacket()` returns 0,
   keep the packet pending and retry on the next loop iteration. An SOS packet
   takes priority over a pending periodic packet.
Acceptance (bench): Serial shows SF9 read back on both devices; gateway receives
packets with CRC enabled; a deliberately mismatched-SF build receives nothing.

## Task 2 — SOS state machine (boat)
1. Re-arm by LEVEL, not by edge: in loop(), if the debounced state is LOW and the
   pin has read HIGH continuously for ≥ 200 ms, set state back to HIGH (armed).
   Keep the ISR for catching the press edge.
2. On a confirmed press, create a new `sosId` (incrementing counter; combine with
   a per-boot random value from `esp_random()` so IDs differ across reboots).
3. Latch: send `sos=1` with that `sosId` immediately, then include `sos=1` and
   the same `sosId` in every packet for SOS_HOLD_MS (default 30000), and send
   SOS packets at a faster bounded rate during that window
   (default every max(airtime×2, 1000 ms)). After the window, `sos=0`, `sosId`
   retained as last value or 0 — document which.
4. A new press during an active window does not create a new ID (prevents
   floods); a press after the window creates a new event.
5. No cancel feature in this phase. Document that clearing is an operator action
   on the backend, not the boat.
Acceptance (bench): 30 trials incl. 10 back-to-back presses (release, wait 3 s,
press): every press produces exactly one new sosId in Serial; no press ignored.

## Task 3 — Payload extension (boat)
New payload (fields 1–9 unchanged, 10–13 appended):
`B1,gpsFix,lat,lon,speedKmph,roll,pitch,seaCondition,sos,seq,fixAgeMs,sosId,gpsUtc`
- `seq`: uint32, increments every transmitted packet (including SOS repeats).
- `gpsFix`: 1 only if `location.isValid() && location.age() < 3000`.
- `fixAgeMs`: `location.age()` capped at 999999, or -1 if never valid.
- lat/lon: still 0.000000 when gpsFix=0 (receiver must use gpsFix).
- `gpsUtc`: `HHMMSScc` from GPS time if valid, else 0 — used for latency tests.
- Use `double` for lat/lng.
Before committing: grep the whole repo for every consumer of the payload
(backend parser, dashboard, tests, scripts). List them in the commit message.
If the backend is not present, write `BACKEND_CHANGES_REQUIRED.md` describing
the new fields and that old 9-field packets must still parse.
Acceptance: covering the GPS antenna flips gpsFix to 0 within ~3 s while
fixAgeMs climbs; seq has no gaps in boat Serial log.

## Task 4 — Gateway hardening
1. On POST failure: re-resolve immediately (not after 30 s), with a bounded
   backoff (e.g. 1 s, 2 s, 5 s, cap 10 s). Do not mark backend dead on a
   single HTTP error code ≥ 400 — only on connection failure (code ≤ 0).
2. HTTP timeout 1500 ms.
3. RAM ring buffer of 32 packets (raw + rssi + gateway `millis()` at receive).
   If forward fails, enqueue; on recovery, drain oldest-first, at most N per
   loop so radio polling continues. On overflow, drop oldest and count drops.
   Forward JSON adds `"rx_ms"` and `"queued":true|false`. Document that the
   buffer is lost on gateway power loss.
4. `wm.setConfigPortalTimeout(180)`; on timeout, keep receiving LoRa and retry
   Wi-Fi periodically instead of blocking forever. Setup hotspot gets a password
   from `secrets.h`.
5. Optional, only if simple: WiFiManager custom parameter for backend hostname/IP
   with mDNS as default, so non-programmers can configure without editing code.
6. Print a status line every 10 s: Wi-Fi state, backend IP, queue depth,
   forwarded/failed/dropped counters.
Acceptance (bench): stop the backend for 20 s while the boat transmits; on
restart, queued packets arrive in order with no seq gaps (unless overflow,
which must be counted).

## Deliverables at the end
1. The four commits.
2. `TEST_PLAN.md` with, for each metric: start/end event, tool, trials,
   controlled conditions, pass/fail criterion, CSV columns:
   - PDR per SF at 2–3 distances (≥300 packets/condition, from seq gaps)
   - SOS capture: 30 trials normal + 10 with backend paused 10 s
   - SOS press-to-alert latency (phone video, frame count)
   - Backend-outage recovery (10 trials)
   - GPS fix-loss detection time (10 trials)
3. A short report: what changed, what was verified and how (compile-only vs
   bench), what remains unverified, and what the backend/dashboard must change.

## Claims this phase does NOT support
Guaranteed delivery, rescue notification, sea-state measurement, multi-boat
fleet support, legal compliance of radio settings (TX power/duty cycle must be
checked against NTC rules for the band and module), marine durability.