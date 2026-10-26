from flask import Flask, request, jsonify, render_template, abort
from zeroconf import Zeroconf, ServiceInfo
import socket
import time
import sqlite3
import threading
import os
import requests

app = Flask(__name__)
latest_data = {}

last_seen_time = None
trip_start_time = None
EXPECTED_TRIP_DURATION = 30 * 60   # seconds — set to your route's typical trip time
OVERDUE_GRACE_PERIOD = 5 * 60
NO_SIGNAL_TIMEOUT = 60

last_weather_check = 0
WEATHER_CHECK_INTERVAL = 300  # only re-fetch weather every 5 minutes
cached_weather = None

# ---- Persistence ----
# Packets and SOS events get logged to SQLite so trip history survives a
# server restart and isn't just held in the in-memory latest_data dict.
DB_PATH = "boat_log.db"
# sqlite3 connections aren't safe to share across threads by default, and
# app.run(threaded=True) means requests can arrive on different threads —
# check_same_thread=False plus a lock around writes keeps this safe without
# needing a connection-per-request.
db_lock = threading.Lock()
db_conn = sqlite3.connect(DB_PATH, check_same_thread=False)

# ---- SOS alerting ----
# Optional webhook fired once per new SOS event (not on every repeat packet).
# Target is whatever SOS_WEBHOOK_URL points at (Slack/Discord webhook, ntfy.sh,
# a Twilio relay...); no URL is configured in this repo. It only fires when
# SOS_WEBHOOK_ENABLED=1 is also set, so test runs never page anyone by default.
SOS_WEBHOOK_URL = os.environ.get("SOS_WEBHOOK_URL")
SOS_WEBHOOK_ENABLED = os.environ.get("SOS_WEBHOOK_ENABLED") == "1"
last_sos_state = False  # edge detection for legacy 9-field packets (no sosId)

# SOS latch: an sos_events row with ack_ts NULL is an active SOS. It is created
# on a NEW sosId and cleared only by an operator via POST /sos/ack, never by the
# boat's sos=0 (the boat stops repeating after its 30 s window).
SOS_EVENT_COLUMNS = ["id", "ts", "boat_id", "lat", "lng", "sos_id",
                     "received_ts", "stored_ts", "displayed_ts", "ack_ts"]

# Boat payload: 9 legacy fields; 13 appends seq,fixAgeMs,sosId,gpsUtc; 14 appends bootId.
LEGACY_FIELDS = 9
EXTENDED_FIELDS = 13
BOOT_ID_FIELDS = 14

# Sanity bound on the gateway's age_ms (/data is unauthenticated on the LAN).
MAX_GATEWAY_AGE_MS = 24 * 3600 * 1000


def init_db():
    with db_lock:
        db_conn.execute("""
            CREATE TABLE IF NOT EXISTS packets (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                ts REAL NOT NULL,
                boat_id TEXT,
                gps_fix INTEGER,
                lat REAL,
                lng REAL,
                speed_kmph REAL,
                roll REAL,
                pitch REAL,
                sea_condition TEXT,
                sos INTEGER,
                rssi INTEGER
            )
        """)
        db_conn.execute("""
            CREATE TABLE IF NOT EXISTS sos_events (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                ts REAL NOT NULL,
                boat_id TEXT,
                lat REAL,
                lng REAL
            )
        """)
        # Columns added after the original schema; ALTER is a no-op error on
        # databases that already have them.
        for table, column, col_type in [
                ("packets", "seq", "INTEGER"), ("packets", "fix_age_ms", "INTEGER"),
                ("packets", "sos_id", "INTEGER"), ("packets", "gps_utc", "INTEGER"),
                ("packets", "rx_ms", "INTEGER"), ("packets", "queued", "INTEGER"),
                ("packets", "boot_id", "INTEGER"),
                ("packets", "arrival_ts", "REAL"), ("packets", "age_ms", "INTEGER"),
                ("sos_events", "sos_id", "INTEGER"),
                ("sos_events", "received_ts", "REAL"), ("sos_events", "stored_ts", "REAL"),
                ("sos_events", "displayed_ts", "REAL"), ("sos_events", "ack_ts", "REAL")]:
            try:
                db_conn.execute(f"ALTER TABLE {table} ADD COLUMN {column} {col_type}")
            except sqlite3.OperationalError:
                continue
            if column == "ack_ts":
                # Events logged before the latch existed were never meant to stay
                # active; mark them acknowledged at migration time.
                db_conn.execute("UPDATE sos_events SET ack_ts = ? WHERE ack_ts IS NULL",
                                (time.time(),))
        db_conn.execute("CREATE INDEX IF NOT EXISTS packets_dedupe ON packets (boat_id, boot_id, seq)")
        db_conn.commit()


@app.route("/")
def dashboard():
    return render_template("dashboard.html")


@app.route("/data", methods=["POST"])
def receive_data():
    global last_seen_time, trip_start_time, last_sos_state

    arrival_ts = time.time()
    payload = request.get_json(silent=True) or {}
    raw = payload.get("raw", "")
    rssi = payload.get("rssi")
    # From the gateway: its millis() at radio receive, whether the packet
    # waited in its RAM queue, and how long it spent there (age_ms, measured
    # at POST time). Absent from old gateways.
    rx_ms = payload.get("rx_ms")
    queued = payload.get("queued")
    age_ms = payload.get("age_ms")
    if age_ms is not None and not (isinstance(age_ms, int) and not isinstance(age_ms, bool)
                                   and 0 <= age_ms <= MAX_GATEWAY_AGE_MS):
        print("Ignoring implausible age_ms:", age_ms)
        age_ms = None

    parts = raw.split(",")
    if len(parts) not in (LEGACY_FIELDS, EXTENDED_FIELDS, BOOT_ID_FIELDS):
        print("Unexpected field count, skipping:", raw)
        return jsonify({"status": "ok"})

    # Parse everything before touching any state, so a malformed packet changes nothing.
    try:
        extended = len(parts) >= EXTENDED_FIELDS
        packet = {
            "boat_id": parts[0],
            "gps_fix": parts[1] == "1",
            "lat": float(parts[2]),
            "lng": float(parts[3]),
            "speed_kmph": float(parts[4]),
            "roll": float(parts[5]),
            "pitch": float(parts[6]),
            "sea_condition": parts[7],
            "sos": parts[8] == "1",
            "rssi": rssi,
            "rx_ms": rx_ms,
            "queued": queued,
            "seq": int(parts[9]) if extended else None,
            "fix_age_ms": int(parts[10]) if extended else None,  # -1 = never had a fix
            "sos_id": int(parts[11]) if extended else None,      # 0 when sos == 0
            "gps_utc": int(parts[12]) if extended else None,     # HHMMSScc, 0 = no GPS time
            "boot_id": int(parts[13]) if len(parts) >= BOOT_ID_FIELDS else None,
        }
    except ValueError as e:
        print("Malformed packet, skipping:", raw, e)
        return jsonify({"status": "ok"})

    # ts = when the gateway heard the boat: arrival minus time queued in the
    # gateway (POST transit time not subtracted, LAN ~ms). arrival_ts is kept raw.
    # For radio-to-alert latency use gps_utc instead, but only when gps_fix=1
    # and fix_age_ms < 3000 (otherwise gps_utc is stale).
    packet["arrival_ts"] = arrival_ts
    packet["age_ms"] = age_ms
    packet["ts"] = arrival_ts - (age_ms or 0) / 1000.0
    packet["last_seen"] = packet["ts"]
    if not log_packet_if_new(packet):
        # Gateway re-sent a packet we already stored (its POST timed out after we
        # processed it). 200 so the gateway drops it from its queue.
        print("Duplicate packet, skipping:", raw)
        return jsonify({"status": "duplicate"})

    # max(): a drained, older queued packet must not move "last heard" backwards.
    last_seen_time = max(last_seen_time or 0, packet["ts"])
    if trip_start_time is None and packet["speed_kmph"] > 1.0:
        trip_start_time = packet["ts"]

    latest_data.update(packet)
    print("Updated:", latest_data)

    # One event per SOS: by sosId when the boat sends one (the boat repeats
    # sos=1 for its window with the same ID), else on the legacy false -> true edge.
    if packet["sos"] and (extended or not last_sos_state):
        if log_sos_event_if_new(packet):
            notify_sos_webhook(packet)
    last_sos_state = packet["sos"]

    return jsonify({"status": "ok"})


@app.route("/latest", methods=["GET"])
def get_latest():
    response = dict(latest_data)
    response["overdue_status"] = compute_status()
    # sos comes from the operator latch, not the newest packet; packet_sos is
    # what the boat is currently sending.
    active = active_sos_events()
    response["packet_sos"] = latest_data.get("sos", False)
    response["sos"] = bool(active)
    response["active_sos"] = active[0] if active else None
    response["active_sos_count"] = len(active)

    if latest_data.get("gps_fix"):
        response["weather"] = get_weather_cached(latest_data["lat"], latest_data["lng"])
    else:
        response["weather"] = None

    return jsonify(response)


@app.route("/history", methods=["GET"])
def get_history():
    """
    Recent packet history for charting (RSSI trend, sea condition over
    time, etc). Query params: limit (default 200, max 2000).
    """
    try:
        limit = min(int(request.args.get("limit", 200)), 2000)
    except ValueError:
        limit = 200

    with db_lock:
        rows = db_conn.execute(
            """
            SELECT ts, boat_id, gps_fix, lat, lng, speed_kmph, roll, pitch,
                   sea_condition, sos, rssi, seq, fix_age_ms, sos_id, gps_utc,
                   rx_ms, queued, boot_id, arrival_ts, age_ms
            FROM packets
            ORDER BY ts DESC
            LIMIT ?
            """,
            (limit,)
        ).fetchall()

    columns = ["ts", "boat_id", "gps_fix", "lat", "lng", "speed_kmph",
               "roll", "pitch", "sea_condition", "sos", "rssi",
               "seq", "fix_age_ms", "sos_id", "gps_utc", "rx_ms", "queued", "boot_id",
               "arrival_ts", "age_ms"]
    history = [dict(zip(columns, row)) for row in rows]
    return jsonify(history)


@app.route("/sos_log", methods=["GET"])
def get_sos_log():
    """Past SOS events with their lifecycle timestamps, most recent first."""
    with db_lock:
        rows = db_conn.execute(
            f"SELECT {', '.join(SOS_EVENT_COLUMNS)} FROM sos_events ORDER BY ts DESC"
        ).fetchall()
    return jsonify([dict(zip(SOS_EVENT_COLUMNS, row)) for row in rows])


def active_sos_events():
    """Unacknowledged SOS events, newest first."""
    with db_lock:
        rows = db_conn.execute(
            f"SELECT {', '.join(SOS_EVENT_COLUMNS)} FROM sos_events "
            "WHERE ack_ts IS NULL ORDER BY id DESC"
        ).fetchall()
    return [dict(zip(SOS_EVENT_COLUMNS, row)) for row in rows]


def mark_sos_event(column):
    """Set displayed_ts / ack_ts once for the event id in the JSON body."""
    event_id = (request.get_json(silent=True) or {}).get("id")
    if not isinstance(event_id, int) or isinstance(event_id, bool):
        abort(400, 'body must be {"id": <sos event id>}')
    with db_lock:
        if not db_conn.execute("SELECT 1 FROM sos_events WHERE id = ?", (event_id,)).fetchone():
            abort(404, "no such SOS event")
        db_conn.execute(f"UPDATE sos_events SET {column} = ? WHERE id = ? AND {column} IS NULL",
                        (time.time(), event_id))
        db_conn.commit()
        row = db_conn.execute(
            f"SELECT {', '.join(SOS_EVENT_COLUMNS)} FROM sos_events WHERE id = ?", (event_id,)
        ).fetchone()
    return jsonify(dict(zip(SOS_EVENT_COLUMNS, row)))


@app.route("/sos/displayed", methods=["POST"])
def sos_displayed():
    """Dashboard reports it has shown the alert (first time only is kept)."""
    return mark_sos_event("displayed_ts")


@app.route("/sos/ack", methods=["POST"])
def sos_ack():
    """Operator acknowledgement: the ONLY way an active SOS is cleared."""
    return mark_sos_event("ack_ts")


@app.route("/reset_trip", methods=["POST"])
def reset_trip():
    global trip_start_time
    trip_start_time = None
    return jsonify({"status": "trip reset"})


def log_packet_if_new(data):
    """Store the packet; False if (boat_id, boot_id, seq) is already stored.
    Packets without bootId (older firmware) are never deduped: seq restarts at
    0 on every reboot, so seq alone would drop real packets."""
    with db_lock:
        if data["boot_id"] is not None and data["seq"] is not None and db_conn.execute(
                "SELECT 1 FROM packets WHERE boat_id = ? AND boot_id = ? AND seq = ?",
                (data["boat_id"], data["boot_id"], data["seq"])).fetchone():
            return False
        db_conn.execute(
            """
            INSERT INTO packets
                (ts, boat_id, gps_fix, lat, lng, speed_kmph, roll, pitch,
                 sea_condition, sos, rssi, seq, fix_age_ms, sos_id, gps_utc,
                 rx_ms, queued, boot_id, arrival_ts, age_ms)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (
                data["ts"], data["boat_id"], int(data["gps_fix"]),
                data["lat"], data["lng"], data["speed_kmph"],
                data["roll"], data["pitch"], data["sea_condition"],
                int(data["sos"]), data["rssi"],
                data["seq"], data["fix_age_ms"], data["sos_id"], data["gps_utc"],
                data["rx_ms"],
                None if data["queued"] is None else int(bool(data["queued"])),
                data["boot_id"], data["arrival_ts"], data["age_ms"]
            )
        )
        db_conn.commit()
    return True


def log_sos_event_if_new(data):
    """Store a new SOS event; False if this (boat_id, sos_id) is already stored.
    Checked against the DB rather than an in-memory last_sos_id, so a backend
    restart in the middle of the boat's repeat window does not log or notify twice."""
    with db_lock:
        if data["sos_id"] is not None and db_conn.execute(
                "SELECT 1 FROM sos_events WHERE boat_id = ? AND sos_id = ?",
                (data["boat_id"], data["sos_id"])).fetchone():
            return False
        db_conn.execute(
            "INSERT INTO sos_events (ts, boat_id, lat, lng, sos_id, received_ts, stored_ts) "
            "VALUES (?, ?, ?, ?, ?, ?, ?)",
            (data["ts"], data["boat_id"], data["lat"], data["lng"], data["sos_id"],
             data["arrival_ts"], time.time())
        )
        db_conn.commit()
    print("SOS EVENT LOGGED:", data["boat_id"], data["sos_id"], data["lat"], data["lng"])
    return True


def notify_sos_webhook(data):
    if not (SOS_WEBHOOK_ENABLED and SOS_WEBHOOK_URL):
        return
    try:
        requests.post(
            SOS_WEBHOOK_URL,
            json={
                "text": f"SOS from {data['boat_id']} at "
                        f"{data['lat']:.6f}, {data['lng']:.6f}",
                "boat_id": data["boat_id"],
                "lat": data["lat"],
                "lng": data["lng"],
                "ts": data["ts"],
            },
            timeout=5
        )
    except Exception as e:
        # Never let a webhook failure take down SOS handling itself.
        print("SOS webhook notify failed:", e)


def compute_status():
    now = time.time()

    if last_seen_time is None:
        return "no_data"

    time_since_last_packet = now - last_seen_time

    if time_since_last_packet > NO_SIGNAL_TIMEOUT:
        return "lost_contact"

    if trip_start_time is not None:
        elapsed = now - trip_start_time
        if elapsed > (EXPECTED_TRIP_DURATION + OVERDUE_GRACE_PERIOD):
            return "overdue"

    return "on_time"


def get_weather_cached(lat, lng):
    global last_weather_check, cached_weather
    now = time.time()

    if cached_weather is None or (now - last_weather_check) > WEATHER_CHECK_INTERVAL:
        cached_weather = fetch_weather(lat, lng)
        last_weather_check = now

    return cached_weather


def fetch_weather(lat, lng):
    try:
        url = f"https://api.open-meteo.com/v1/forecast?latitude={lat}&longitude={lng}&current=wind_speed_10m,weather_code"
        res = requests.get(url, timeout=5)
        data = res.json()
        return {
            "wind_speed_kmh": data["current"]["wind_speed_10m"],
            "weather_code": data["current"]["weather_code"]
        }
    except Exception as e:
        print("Weather fetch failed:", e)
        return None


def get_lan_ip():
    """
    socket.gethostbyname(socket.gethostname()) is unreliable on laptops —
    it often returns 127.0.0.1 or an unrelated interface, especially over
    WiFi. This trick asks the OS which interface it would use to reach the
    outside world (no packets are actually sent) and returns that address,
    which is the one other devices on your LAN can actually reach.
    """
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("8.8.8.8", 80))
        return s.getsockname()[0]
    except Exception:
        return "127.0.0.1"
    finally:
        s.close()


def advertise_mdns():
    zeroconf = Zeroconf()
    ip = get_lan_ip()
    info = ServiceInfo(
        "_http._tcp.local.",
        "boatserver._http._tcp.local.",
        addresses=[socket.inet_aton(ip)],
        port=5000,
        server="boatserver.local.",
    )
    zeroconf.register_service(info)
    print(f"Advertising as boatserver.local -> {ip}")


if __name__ == "__main__":
    init_db()
    advertise_mdns()
    # threaded=True so a slow /latest request (e.g. waiting on the weather
    # API) can't block an incoming /data POST from the gateway behind it
    app.run(host="0.0.0.0", port=5000, threaded=True)