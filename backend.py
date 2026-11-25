from flask import Flask, request, jsonify, render_template, abort
from zeroconf import Zeroconf, ServiceInfo
import socket
import time
import sqlite3
import math
import threading
import os
import sys
import requests

import route

# Windows consoles choke on some characters in packet prints; never crash on a print.
sys.stdout.reconfigure(errors="backslashreplace")

app = Flask(__name__)
latest_data = {}
latest_by_boat = {}  # newest packet per boat_id, for the dashboard boat selector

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
SOS_EVENT_COLUMNS = ["id", "ts", "boat_id", "lat", "lng", "sos_id", "sos_type",
                     "received_ts", "stored_ts", "displayed_ts", "ack_ts"]
# sos_type values from the boat. One type per event: the trigger that created it.
SOS_TYPES = {0: "none", 1: "button", 2: "auto_tilt", 3: "water"}


def finite_float(text):
    """float() that rejects nan/inf, which would poison stats and break JSON."""
    value = float(text)
    if not math.isfinite(value):
        raise ValueError(f"non-finite number {text!r}")
    return value


# Boat payload: 9 legacy fields, then these fields appended in this order.
# Older firmware stops early; missing fields are None.
LEGACY_FIELDS = 9
EXTENDED_FIELDS = 13  # has seq/fixAgeMs/sosId/gpsUtc
def bounded_int(low, high):
    """int parser with a range check: unbounded ints from an unauthenticated
    POST would otherwise overflow SQLite's 64-bit INTEGER and 500 the request."""
    def parse(text):
        value = int(text)
        if not low <= value <= high:
            raise ValueError(f"{value} outside {low}..{high}")
        return value
    return parse


UINT32 = bounded_int(0, 0xFFFFFFFF)
APPENDED_FIELDS = [
    ("seq", UINT32), ("fix_age_ms", bounded_int(-1, 999999)),  # fix_age_ms -1 = never had a fix
    ("sos_id", UINT32), ("gps_utc", UINT32),  # sos_id 0 when sos == 0; gps_utc HHMMSScc, 0 = none
    ("boot_id", UINT32),                      # 14 fields
    ("batt_v", finite_float),                 # volts, -1 = not measured yet
    ("batt_low", bounded_int(0, 1)),          # 16 fields
    ("sos_type", bounded_int(0, 255)),        # 17 fields; see SOS_TYPES
    ("water", bounded_int(0, 1)),             # 18 fields; 1 = ingress confirmed
]
VALID_FIELD_COUNTS = (LEGACY_FIELDS, 13, 14, 16, 17, 18)

# packets table columns, in insert order (also returned by /history).
PACKET_COLUMNS = ["ts", "boat_id", "gps_fix", "lat", "lng", "speed_kmph", "roll", "pitch",
                  "sea_condition", "sos", "rssi"] + [name for name, _ in APPENDED_FIELDS] + \
                 ["rx_ms", "queued", "arrival_ts", "age_ms", "via"]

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
                ("packets", "batt_v", "REAL"), ("packets", "batt_low", "INTEGER"),
                ("packets", "sos_type", "INTEGER"), ("packets", "water", "INTEGER"),
                ("packets", "via", "TEXT"),
                ("sos_events", "sos_id", "INTEGER"), ("sos_events", "sos_type", "INTEGER"),
                ("sos_events", "boot_id", "INTEGER"),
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
        db_conn.execute("""
            CREATE TABLE IF NOT EXISTS route_events (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                ts REAL NOT NULL,
                boat_id TEXT,
                event TEXT,
                lat REAL,
                lng REAL,
                distance_m REAL
            )
        """)
        db_conn.commit()
    init_route()


# ---- Route corridor (P2.5) ----
# Route comes from a config file supplied by the user (route.json, or the
# ROUTE_CONFIG env var); with no route configured the feature is disabled.
ROUTE_CONFIG_PATH = os.environ.get(
    "ROUTE_CONFIG", os.path.join(os.path.dirname(os.path.abspath(__file__)), "route.json"))
ROUTE_EVENT_COLUMNS = ["id", "ts", "boat_id", "event", "lat", "lng", "distance_m"]
route_monitor = None


def init_route(path=None):
    """(Re)load the route; seed each boat's on/off state from its last stored
    event so a backend restart does not re-raise an event already logged."""
    global route_monitor
    cfg, reason = route.load_route_config(path or ROUTE_CONFIG_PATH)
    if cfg is None:
        route_monitor = None
        print("Route corridor alert disabled:", reason)
        return
    with db_lock:
        rows = db_conn.execute(
            "SELECT boat_id, event FROM route_events WHERE id IN "
            "(SELECT MAX(id) FROM route_events GROUP BY boat_id)").fetchall()
    route_monitor = route.RouteMonitor(cfg, {b: ev == "off_route" for b, ev in rows})
    print(f"Route corridor alert enabled: {len(cfg['points'])} points, "
          f"width {cfg['corridor_width_m']} m, count {cfg['off_route_count']}")


def check_route(packet):
    if route_monitor is None:
        return
    result = route_monitor.update(packet["boat_id"], packet["lat"], packet["lng"],
                                  packet["gps_fix"], packet["fix_age_ms"])
    if result is None:
        return
    event, dist = result
    with db_lock:
        db_conn.execute(
            "INSERT INTO route_events (ts, boat_id, event, lat, lng, distance_m) VALUES (?, ?, ?, ?, ?, ?)",
            (packet["ts"], packet["boat_id"], event, packet["lat"], packet["lng"], dist))
        db_conn.commit()
    print(f"ROUTE EVENT: {packet['boat_id']} {event} ({dist:.0f} m from route)")


@app.route("/route_events", methods=["GET"])
def get_route_events():
    """Off-route / back-on-route events, most recent first, for the dashboard."""
    with db_lock:
        rows = db_conn.execute(
            f"SELECT {', '.join(ROUTE_EVENT_COLUMNS)} FROM route_events ORDER BY ts DESC LIMIT 500"
        ).fetchall()
    return jsonify([dict(zip(ROUTE_EVENT_COLUMNS, row)) for row in rows])


@app.route("/")
def dashboard():
    return render_template("dashboard.html")


@app.route("/data", methods=["POST"])
def receive_data():
    global last_seen_time, trip_start_time, last_sos_state

    arrival_ts = time.time()
    payload = request.get_json(silent=True)
    if not isinstance(payload, dict):
        payload = {}
    raw = payload.get("raw")
    if not isinstance(raw, str):
        raw = ""
    rssi = payload.get("rssi")
    # From the gateway: its millis() at radio receive, whether the packet
    # waited in its RAM queue, and how long it spent there (age_ms, measured
    # at POST time). Absent from old gateways.
    if not (isinstance(rssi, (int, float)) and not isinstance(rssi, bool) and math.isfinite(rssi)):
        rssi = None
    rx_ms = payload.get("rx_ms")
    if not (isinstance(rx_ms, int) and not isinstance(rx_ms, bool)):
        rx_ms = None
    queued = payload.get("queued")
    age_ms = payload.get("age_ms")
    if age_ms is not None and not (isinstance(age_ms, int) and not isinstance(age_ms, bool)
                                   and 0 <= age_ms <= MAX_GATEWAY_AGE_MS):
        print("Ignoring implausible age_ms:", age_ms)
        age_ms = None

    # Relay name when the packet came through a relay ESP32 (then rssi is
    # relay->gateway, not boat->gateway). Absent/empty when heard directly.
    via = payload.get("via")
    if not (isinstance(via, str) and 0 < len(via) <= 8 and via.isascii() and via.isalnum()):
        via = None

    parts = raw.split(",")
    if len(parts) not in VALID_FIELD_COUNTS:
        print("Unexpected field count, skipping:", raw)
        return jsonify({"status": "ok"})

    # Parse everything before touching any state, so a malformed packet changes nothing.
    try:
        extended = len(parts) >= EXTENDED_FIELDS
        packet = {
            "boat_id": parts[0],
            "gps_fix": parts[1] == "1",
            "lat": finite_float(parts[2]),
            "lng": finite_float(parts[3]),
            "speed_kmph": finite_float(parts[4]),
            "roll": finite_float(parts[5]),
            "pitch": finite_float(parts[6]),
            "sea_condition": parts[7],
            "sos": parts[8] == "1",
            "rssi": rssi,
            "rx_ms": rx_ms,
            "queued": queued,
            "via": via,
        }
        for i, (name, parse) in enumerate(APPENDED_FIELDS, start=LEGACY_FIELDS):
            packet[name] = parse(parts[i]) if i < len(parts) else None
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

    # A drained, older queued packet must not move "last heard" or the
    # "latest" view backwards.
    is_newest = packet["ts"] >= (last_seen_time or 0)
    last_seen_time = max(last_seen_time or 0, packet["ts"])
    if trip_start_time is None and packet["speed_kmph"] > 1.0:
        trip_start_time = packet["ts"]

    if is_newest:
        latest_data.update(packet)
    prev = latest_by_boat.get(packet["boat_id"])
    if prev is None or packet["ts"] >= prev["ts"]:
        latest_by_boat[packet["boat_id"]] = dict(packet)
    print("Updated:" if is_newest else "Stored older queued packet:", packet)

    # One event per SOS: by sosId when the boat sends one (the boat repeats
    # sos=1 for its window with the same ID), else on the legacy false -> true edge.
    # SOS handling comes before anything optional: the packet is already
    # stored, so a later failure would make a gateway retry "duplicate" and
    # the SOS would never be logged.
    if packet["sos"] and (extended or not last_sos_state):
        if log_sos_event_if_new(packet):
            notify_sos_webhook(packet)
    last_sos_state = packet["sos"]

    try:
        check_route(packet)
    except Exception as e:  # route alerts are secondary; never fail the packet
        print("Route check failed:", e)

    return jsonify({"status": "ok"})


@app.route("/latest", methods=["GET"])
def get_latest():
    # ?boat=B2 shows one boat; without it, the newest packet from any boat.
    boat = request.args.get("boat")
    src = latest_by_boat.get(boat, {}) if boat else latest_data
    response = dict(src)
    response["boats"] = sorted(latest_by_boat)
    response["overdue_status"] = compute_status(src.get("last_seen") if boat else last_seen_time)
    # sos comes from the operator latch, not the newest packet; packet_sos is
    # what the boat is currently sending.
    active = active_sos_events()
    response["packet_sos"] = src.get("sos", False)
    response["sos"] = bool(active)
    response["active_sos"] = active[0] if active else None
    response["active_sos_count"] = len(active)
    response["route"] = (None if route_monitor is None or "boat_id" not in src
                         else route_monitor.status(src["boat_id"]))

    if src.get("gps_fix"):
        response["weather"] = get_weather_cached(src["lat"], src["lng"])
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
        limit = max(0, min(int(request.args.get("limit", 200)), 2000))
    except ValueError:
        limit = 200

    with db_lock:
        rows = db_conn.execute(
            f"SELECT {', '.join(PACKET_COLUMNS)} FROM packets ORDER BY ts DESC LIMIT ?",
            (limit,)
        ).fetchall()
    return jsonify([dict(zip(PACKET_COLUMNS, row)) for row in rows])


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
    body = request.get_json(silent=True)
    event_id = body.get("id") if isinstance(body, dict) else None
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
        row = dict(data, queued=None if data["queued"] is None else int(bool(data["queued"])))
        db_conn.execute(
            f"INSERT INTO packets ({', '.join(PACKET_COLUMNS)}) "
            f"VALUES ({', '.join('?' * len(PACKET_COLUMNS))})",
            [row[c] for c in PACKET_COLUMNS]  # bools store as 0/1
        )
        db_conn.commit()
    return True


def log_sos_event_if_new(data):
    """Store a new SOS event; False if this (boat_id, boot_id, sos_id) is already
    stored. Checked against the DB rather than an in-memory last_sos_id, so a
    backend restart in the middle of the boat's repeat window does not log or
    notify twice. boot_id is part of the key because the sosId carries only 16
    random bits per boot: two boots could reuse an ID, and a real new SOS must
    not be swallowed. (boot_id IS NULL matches firmware without bootId.)"""
    with db_lock:
        if data["sos_id"] is not None and db_conn.execute(
                "SELECT 1 FROM sos_events WHERE boat_id = ? AND sos_id = ? AND boot_id IS ?",
                (data["boat_id"], data["sos_id"], data["boot_id"])).fetchone():
            return False
        db_conn.execute(
            "INSERT INTO sos_events (ts, boat_id, lat, lng, sos_id, sos_type, boot_id, received_ts, stored_ts) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)",
            (data["ts"], data["boat_id"], data["lat"], data["lng"], data["sos_id"],
             data["sos_type"], data["boot_id"], data["arrival_ts"], time.time())
        )
        db_conn.commit()
    print("SOS EVENT LOGGED:", data["boat_id"], data["sos_id"],
          SOS_TYPES.get(data["sos_type"], data["sos_type"]), data["lat"], data["lng"])
    return True


def notify_sos_webhook(data):
    if not (SOS_WEBHOOK_ENABLED and SOS_WEBHOOK_URL):
        return
    try:
        requests.post(
            SOS_WEBHOOK_URL,
            json={
                "text": f"SOS ({SOS_TYPES.get(data['sos_type'], 'unknown')}) from "
                        f"{data['boat_id']} at {data['lat']:.6f}, {data['lng']:.6f}",
                "boat_id": data["boat_id"],
                "sos_type": data["sos_type"],
                "lat": data["lat"],
                "lng": data["lng"],
                "ts": data["ts"],
            },
            timeout=5
        )
    except Exception as e:
        # Never let a webhook failure take down SOS handling itself.
        print("SOS webhook notify failed:", e)


def compute_status(last_seen):
    now = time.time()

    if last_seen is None:
        return "no_data"

    time_since_last_packet = now - last_seen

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