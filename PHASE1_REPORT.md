# Phase 1 Report: Firmware & Gateway Reliability

## What changed (one commit per task)

| Commit | Change |
|---|---|
| Task 1 | Radio config applied after `LoRa.begin()`, CRC on, shared SF9/125k/17 dBm/2000 ms block with airtime static_assert, register read-back at boot, boat pending-send (no packet written while TX in flight) |
| Task 2 | SOS: level-based re-arm (200 ms HIGH), per-boot random + counter `sosId`, 30 s latch with ~1 s repeats, presses during the window join the event, no boat-side cancel |
| Task 3 | 13-field payload (`seq,fixAgeMs,sosId,gpsUtc` appended), stale-fix detection via `age()`, `double` lat/lon. `backend.py` parser accepts 9 and 13 fields, with DB migration and SOS dedupe by `sosId` |
| Task 4 | Gateway 32-packet RAM queue, immediate re-resolve + 1/2/5/10 s backoff, 1.5 s HTTP timeouts, portal timeout 180 s + password from `secrets.h`, Wi-Fi retry, 10 s STATUS line, JSON-safety filter, RX symbol timeout raised to ~4.2 s |
| Review fixes | LDRO rule matched to the library's integer math, mDNS restarted after Wi-Fi reconnect, TEST_PLAN caveats |

## Library claims verified against installed source

- LoRa 0.8.0. `begin()` pulses RST and calls `setTxPower(17)`, so the old pre-begin SF12/20 dBm calls were wiped (**C1 confirmed**).
  `beginPacket()` returns 0 while `isTransmitting()` (**C2c confirmed**). The library never enables CRC (**C5**).
  `parsePacket()` uses RX_SINGLE: the radio is *deaf* between a timeout/RxDone and the next call.
  The old 8 s POST therefore lost packets because nobody was listening, not because the FIFO was overwritten (**C4b corrected**).
  `getSpreadingFactor()` and `getSignalBandwidth()` are private, so read-back uses raw SPI.
- TinyGPSPlus 1.0.3: `location.valid` is never cleared after fix loss (**C3 confirmed**). `time.value()` is HHMMSScc.
- WiFiManager 2.0.17: `setConfigPortalTimeout()` and `autoConnect(ap, password)` exist.

## How it was verified

- **compile-only:** both sketches with arduino-cli, esp32 core 3.3.11. An SF12 build fails the static_assert as intended.
- **automated (host):** `python test_backend.py` covers the 9/13-field parse, SOS dedupe, malformed packets and the gateway fields.
  The DB migration was run twice on a copy of the real `boat_log.db` (67 rows kept).
- **static review:** independent review pass over all four commits.
- **bench / field:** **none**. Every acceptance criterion in CLAUDE.md is still open (see TEST_PLAN.md).

## Unverified / known limits

- The real SF read-back, CRC and RX symbol timeout on hardware.
- Whether `WiFi.begin()` (no args) reconnects with WiFiManager-saved credentials after a portal timeout.
  If Wi-Fi was never configured, a reboot is needed to reopen the portal.
- During a backend *host* outage each failed POST blocks ~1.5–2 s and the radio holds one packet, so SOS repeats can be lost at the gateway.
- Possible duplicate packets at the backend (POST timed out after the backend processed it): deduplicate on `(boat_id, seq)`.
- SOS at ~1 s repeats is roughly 50 % duty cycle for 30 s. Check this against NTC rules.
- Spec conflict: the back-to-back SOS acceptance (press every 3 s → new ID) contradicts the 30 s latch.
  The test uses a `SOS_HOLD_MS = 2000` build.
- Roll/pitch are accelerometer-only and the gyro offsets are unused. `seaCondition` is not a sea-state measurement.

## What the backend/dashboard must still change

1. **SOS latch (most important).** `/latest` mirrors the newest packet's `sos`. When the boat's 30 s window ends (sos=0),
   the dashboard hides the overlay and logs "SOS cleared by device". An unattended SOS disappears after 30 s.
   After an outage, drained SOS packets are immediately followed by sos=0, so the overlay can flash and clear.
   Needed: a backend `active_sos` record set on a new `sos_id`, cleared only by an operator endpoint, with `/latest.sos` driven by it,
   and the dashboard's clear/ack button calling that endpoint. Firmware did not cause this. Before Phase 1, SOS was true for only one packet.
2. `last_sos_id` is in memory only, so a backend restart mid-window re-logs the event and re-fires the webhook. Seed it from `sos_events`.
3. `last_seen`/`ts` are arrival time. For queued packets use `rx_ms` (gateway clock, wraps at 49 days) or `gps_utc`.
4. Optional: show `fix_age_ms` / stale-fix state and `queued` on the dashboard.
