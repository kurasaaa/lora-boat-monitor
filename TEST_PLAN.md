# Test Plan (Phase 1, 1.5, 2)

Status of every check in this repo is labelled **compile-only**, **static review**,
**host test**, **bench test** or **field test**. As of this commit:
- All firmware is **compile-only**, including the compile-time `static_assert` simulations of the filter, tilt and water logic.
- Backend logic is **host test**: `python test_backend.py`, `python test_route.py`.

No bench or field results exist yet. Record them here (or in the CSVs) before anyone cites them.

## Common setup

- Firmware: commits from `61c390d` (Task 1) to `f7485ea` (Task 4). Record the git hash in every CSV.
- Both devices at boot must print `Radio read back: SF<n> BW125000 Hz CRC on`. Abort the run if not.
- Logs: boat USB Serial and gateway USB Serial captured to files with host timestamps
  (e.g. PuTTY "log all output" with timestamps, or `arduino-cli monitor --timestamp`).
- Backend: `python backend.py`. The ground truth for end-to-end delivery is the `packets` / `sos_events`
  tables in `boat_log.db` (`/history?limit=2000`, `/sos_log`).
- Duplicates: a POST that times out after the backend has already processed it is re-sent by
  the gateway. The backend drops these on `(boat_id, bootId, seq)` (status `duplicate`). For analysis from
  Serial logs, deduplicate the same way: seq restarts at 0 on reboot, but bootId changes.
- Regulatory: check TX power (17 dBm) and duty cycle against NTC rules for 433 MHz and the module before any outdoor test.

## Task acceptance checks (bench)

| Task | Procedure | Pass criterion |
|---|---|---|
| 1 | Boot both devices; read the Serial header. Then flash a gateway build with `LORA_SF = 7` only (temporary local change, don't commit). | Both print SF9 / CRC on, and the gateway receives boat packets. The mismatched-SF gateway receives **zero** packets in 2 min. |
| 1 | Try to build with `LORA_SF = 12` and `SEND_INTERVAL = 2000`. | Compile fails on the static_assert (already confirmed compile-only). |
| 2 | See "SOS capture" M2a–M2c below (production constants only). | Every press is logged exactly once as either `SOS PRESS: new sosId` or `SOS PRESS joined active event`. No press is unlogged. |
| 3 | Cover the GPS antenna with foil after a stable fix. | `gpsFix` goes to 0 within ≤ 3.5 s (3 s threshold + one packet interval at most) while `fixAgeMs` keeps climbing. Boat Serial shows no `seq` gaps. |
| 4 | Stop the backend for 20 s while the boat transmits, then restart it. | Queued packets arrive at the backend in `seq` order with `queued=1` and no `seq` gaps. Any gap must equal the gateway `drop=` counter. |

## Metrics

### M1 — Packet delivery ratio (PDR) per SF and distance

- **Start/end event:** first/last `seq` the boat logged during the condition window.
- **Tool:** boat Serial log (sent seqs), gateway Serial log (radio PDR), backend DB (end-to-end PDR).
- **Conditions:** SF ∈ {7, 9, 10} at BW 125 kHz, 17 dBm. SF11/12 need `SEND_INTERVAL` ≥ 5000 / 8000 ms
  (static_assert enforces this), so test them only as a separate, labelled condition.
  Distances: 3 line-of-sight points (e.g. 50 m, 300 m, max usable). Record them with GPS and note antenna height,
  orientation and weather. Both SF constants must be changed and both devices reflashed per SF.
- **Trials:** ≥ 300 packets per (SF, distance) condition, i.e. ≥ 10 min at 2 s. One boot per condition.
- **Pass/fail:** report the number, no single threshold. Flag a condition as failing if radio PDR < 90 %.
  Flag the run as invalid if the boat log itself has seq gaps.
- **Compute:** PDR = unique seq received ÷ (last_seq − first_seq + 1).
- **CSV `pdr.csv`:** `git_hash,sf,distance_m,boot_id,seq,tx_host_ts,rx_gateway(0/1),rssi,rx_backend(0/1),queued,backend_ts`

### M2 — SOS capture

All SOS tests use the **production constants** (`SOS_HOLD_MS = 30000`, `SOS_REPEAT_MS = 3000`). There is no special test build.

- **Start event:** physical press (boat Serial `SOS PRESS: new sosId 0x…`).
- **End event:** a `sos_events` row with that `sos_id` in the backend DB, still active (`ack_ts` NULL) until the operator acks it.
- **Tool:** boat Serial + `/sos_log`.
- **Controlled conditions:** fixed distance (bench, ~5 m), SF9, same button. Webhook disabled (`SOS_WEBHOOK_ENABLED` unset).
- **Trials:**

| ID | Procedure | Trials | Pass criterion |
|---|---|---|---|
| M2-normal | Press; ack on the dashboard after the alert appears; wait ≥ 35 s before the next press. | 30 | 30/30 produce exactly one `sos_events` row per sosId. The alert stays up until acked, even after the boat's window ends. |
| M2-paused | Stop the backend 0–2 s before the press, restart after 10 s. | 10 | 10/10 captured, one row per sosId, no duplicate event or webhook after restart. |
| M2a re-arm | Press, hold ~1 s, release cleanly. | 20 | Boat Serial shows `SOS ARMED … (+N ms)` with N ≥ 200 after every release. 20/20. |
| M2b in-window join | Press, release, wait 3–10 s (inside the 30 s window), press again. | 10 | The second press logs `SOS PRESS joined active event 0x<same id> (event type stays PRESS)`. The backend still has exactly one row for that sosId. 10/10. |
| M2c new event | Press, release, wait 35 s (window ended, `SOS window ended` logged), press again. | 10 | The second press logs `SOS PRESS: new sosId` with a different ID, and the backend has two rows. 10/10. |

- **Pass/fail:** any miss in any row is a fail; log the trial number.
- **CSV `sos_capture.csv`:** `git_hash,trial,variant(normal|paused|rearm|join|new),press_host_ts,release_host_ts,armed_plus_ms,sos_id_boat,sos_id_backend,backend_rows_for_id,captured(0/1),ack_host_ts,notes`

### M3 — SOS press-to-alert latency

- **Start event:** first video frame where the finger fully depresses the button.
- **End event:** first frame where the dashboard SOS overlay is visible.
- **Tool:** phone video at ≥ 60 fps, with the button and the dashboard screen in the same frame.
  Latency = frame difference ÷ fps.
- **Expected bound (static):** debounce 50 ms + ≤ 1 airtime wait (533 ms) + airtime (533 ms) + POST + dashboard poll (1500 ms).
  That is roughly 2.7 s worst case. The dashboard poll dominates.
- **Trials:** 20, SF9, bench distance, backend up.
- **Pass/fail:** report median and max. Fail if any trial is > 5 s.
- **Cross-check:** `gpsUtc` in the packet vs GPS-disciplined clock in frame (optional).
  `gpsUtc` is the time of the last NMEA sentence, not the TX instant, so it can be up to ~1 s stale.
  Use it only when `gps_fix=1` and `fix_age_ms < 3000`.
  Backend `ts` = `arrival_ts − age_ms` (time the gateway heard the packet, corrected for gateway queueing).
  `arrival_ts` is the raw backend arrival time. Use `ts`, not `arrival_ts`, for any analysis spanning an outage.
- **CSV `sos_latency.csv`:** `git_hash,trial,fps,press_frame,alert_frame,latency_ms,notes`

### M4 — Backend-outage recovery

- **Start event:** backend process stopped (host timestamp).
- **End event:** backend DB contains every seq sent during the outage, or the gateway `drop=` counter accounts for the gap.
- **Tool:** gateway `STATUS` lines, backend DB.
- **Trials:** 10. Use outage lengths 10 s, 20 s and 60 s. 60 s at 2 s per packet is about 30 packets, close to the 32 buffer, so overflow is exercised.
- **Pass/fail:** per trial, `missing_seqs == gateway drop delta` and the queued packets arrive in seq order.
  Recovery time is from backend restart to queue depth 0. Report it; fail if > 30 s for a 20 s outage.
- **Known limit:** each failed POST blocks loop() and the radio can hold only one received packet meanwhile.
  Stopping the backend *process* (connection refused, fast fail) is a different condition from unplugging the
  backend *host* (connect timeout, 1.5 s block), so run and label both variants.
  Expect seq gaps during SOS repeats (~1 s) in the host-down variant. These gaps are lost at the radio, not counted in `drop=`.
- **CSV `outage.csv`:** `git_hash,trial,outage_s,first_seq_in_outage,last_seq_in_outage,missing_seqs,drop_delta,fail_delta,recovery_ms,order_ok(0/1)`

### M5 — GPS fix-loss detection time

- **Start event:** antenna covered (foil or metal can), host timestamp / video frame.
- **End event:** first boat packet with `gpsFix=0`.
- **Tool:** boat Serial with host timestamps.
- **Trials:** 10, outdoors with a stable fix (≥ 6 satellites) before each trial.
- **Pass/fail:** detection ≤ 3.5 s in 10/10. `fixAgeMs` keeps increasing monotonically after loss, and lat/lon read 0.000000 while `gpsFix=0`.
- **CSV `gps_loss.csv`:** `git_hash,trial,cover_host_ts,first_fix0_host_ts,detect_ms,fixAgeMs_at_detect,sats_before`

## Phase 2 metrics

Every threshold below is a PLACEHOLDER constant (see README). Record the constant values in every CSV row through `git_hash` plus a `config` column if you change any.

### P2.1 — Battery voltage accuracy (bench)

- **Setup:** bench power supply in place of the battery, feeding the 220k/100k divider plus ESP32 GND.
  First measure R1 and R2 with a multimeter, set `DIVIDER_RATIO`, and reflash.
- **Start/end event:** set the supply, wait ≥ 15 s (3 readings), then read the multimeter at the battery terminals and the boat Serial `BATT pinMv=… battV=…`.
- **Tool:** multimeter (record model and accuracy), boat Serial.
- **Trials:** ≥ 5 voltages spanning 6.0–8.4 V (e.g. 6.0, 6.6, 7.2, 7.8, 8.4), 3 readings each.
- **Controlled conditions:** same wiring, room temperature, Wi-Fi not used on the boat.
- **Pass/fail:** report the error per point (battV − multimeter) and the max absolute error. PLACEHOLDER target: ≤ 0.1 V.
  `battLow` must go to 1 on the 3rd reading below `BATT_LOW_V` and clear on the 3rd reading at or above it.
- **Note:** with no divider fitted (e.g. USB-only bench), GPIO34 floats and reads near 0 V, so `battLow` goes to 1 after 15 s. That is expected, not a failure.
- Run once without the 100 nF capacitor and once with it, to record its effect on noise.
- **CSV `battery.csv`:** `git_hash,divider_ratio,r1_ohm,r2_ohm,set_v,multimeter_v,pin_mv,batt_v,error_v,batt_low`

### P2.2 — Tilt filter accuracy and motion rejection (bench)

- **Setup:** `IMU_LOG = true`. Serial then prints `IMU,ms,accRoll,accPitch,filtRoll,filtPitch` at 10 Hz.
  Mount the unit on a hinged board with a digital inclinometer (or phone inclinometer app, recording which) as the reference.
- **Static angles:**
  - Start/end: hold each angle 10 s and average the last 5 s of log lines.
  - Angles 0, 15, 30, 45° in roll, then the same in pitch; 3 trials each.
  - Pass/fail: report the error vs the inclinometer. PLACEHOLDER target: ≤ 2°.
  - **Sign check:** while tilting, `filtRoll`/`filtPitch` must move in the same direction as `accRoll`/`accPitch`.
    If they oppose, flip the gyro sign in `updateImu()` and record that.
- **Shake without tilt:** hand-shake or translate the level board horizontally for 10 s. 10 trials.
  - Pass: peak |filtered| < peak |accel-only| in ≥ 9/10 trials. Report both peaks.
- **Calibration rejection:** boot while moving the unit. 5 trials.
  - Pass: Serial shows `Calibration REJECTED … variance …` and then retries.
  - Boot still: `Calibration done` on attempt 1. 5 trials.
- **CSV `tilt.csv`:** `git_hash,test(static|shake|calib),axis,ref_deg,trial,acc_mean_deg,filt_mean_deg,acc_peak_deg,filt_peak_deg,error_deg,notes`, plus the raw `IMU,…` log saved per trial.

### P2.3 — Capsize/knockdown alarm (bench)

- **Start event:** the board passes 45° (from the `IMU` log, or a video frame with the inclinometer).
- **End event:** boat Serial `TILT ALARM at <ms>`, then a backend `sos_events` row with `sos_type=2`.
- **Detection trials:** hold beyond 45° (e.g. 60°, and ~170° inverted) for 15 s. 20 trials, ≥ 10 of them inverted.
  - Pass: 20/20 alarms, each after 10.0–10.5 s beyond the threshold, exactly one sosId per hold.
  - After returning upright, `TILT RE-ARMED` appears ≥ 5 s after the angle drops below 35°.
- **False-alarm trials:** 20 trials of shaking, short tilts (60° for 5 s), and rocking 35–55° for 60 s.
  - Pass: 0/20 alarms.
- **Window interaction:** press the SOS button, then tilt beyond 45° for 12 s inside the 30 s window.
  - Pass: no new sosId, the log says `SOS AUTO_TILT joined active event … (event type stays PRESS)`, and the backend keeps `sos_type=1`.
- **Window extension:** hold inverted for 60 s.
  - Pass: one sosId the whole time, `SOS window extended … tilt still active` roughly every 30 s, `sos=1` in every packet until upright plus 5 s, then `SOS window ended` at the next expiry.
- **IMU failure:** boot with the MPU6050 disconnected.
  - Pass: `WARNING: MPU6050 not found … DISABLED`, packets carry `imu_fail`, and the SOS button and water alarm still work. 3 trials.
- **Controlled:** placeholders unchanged, unit calibrated still, bench distance, backend up.
- **CSV `capsize.csv`:** `git_hash,trial,kind(hold|inverted|shake|short|rock|in_window),peak_deg,beyond_start_ms,alarm_ms,time_to_alert_ms,alarm(0/1),rearm_ms,sos_id,backend_sos_type`

### P2.4 — Water ingress (bench)

- **Setup:** record the sensor type (`WATER_SENSOR_PROBE`), the sensor model, and the water used (tap or salt, with salinity if known).
- **Detection:** fill a container to a marked level that covers the sensor.
  - Start: the water reaches the mark (video). End: `WATER ALARM at <ms>` plus a `sos_events` row with `sos_type=3`.
  - 20 trials. Pass: 20/20, time to alert between 3.0 and 3.5 s after continuous contact.
  - Drain, then expect `WATER CLEARED` ≥ 10 s after dry.
- **Splash:** splash or dip the sensor for < 2 s, or slosh intermittently, 20 trials. Pass: 0/20 alarms.
- **Broken wire (float):** unplug the float lead, 3 trials. A normally-closed float must alarm; a normally-open float will not (record which type you have).
- **Sustained:** keep the sensor wet for 60 s. Pass: one sosId, with the window extended while water is confirmed.
- **Probe only:** inspect the electrodes after the trials and photograph any corrosion. Record the total wet time.
- **CSV `water.csv`:** `git_hash,sensor,water_type,trial,kind(fill|splash),contact_start_ms,alarm_ms,time_to_alert_ms,alarm(0/1),clear_ms,notes`

### P2.5 — Route corridor (host tests; field later)

- **Host (done):** `python test_route.py` uses synthetic coordinates only. It covers:
  - distance vs haversine,
  - on-route (no events),
  - off-route on exactly the 5th valid position,
  - no-fix / stale / legacy packets ignored,
  - flapping at the corridor edge (no events),
  - multiple boats,
  - config validation,
  - end-to-end through `/data` including a backend restart.
- **Result:** 8/8 pass (host test).
- **Field (needs the real route):** fill `route.json` with the real route and corridor width.
  - Replay a recorded track (POST the logged packets) or ride the route.
  - Then deliberately leave the corridor 3 times.
  - Pass: 3/3 `off_route` and 3/3 `on_route` events, and none while inside the corridor.
- **CSV `route.csv`:** `git_hash,corridor_width_m,trial,leave_ts,off_route_event_ts,distance_m_at_event,return_ts,on_route_event_ts,false_events`

## Not covered by this plan

Guaranteed delivery, rescue notification, sea-state measurement (`seaCondition`
is a tilt label), real capsize detection at sea, flood volume measurement,
battery runtime prediction beyond a measured discharge test, navigation safety,
multiple-boat fleet operation, regulatory compliance, marine durability,
gateway power-loss (the RAM queue is lost by design).
