from flask import Flask, request, jsonify, render_template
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
# Optional webhook fired once when SOS transitions from inactive to active
# (not on every packet while held). Point it at anything that takes a POST
# with a JSON body — Slack/Discord incoming webhook, ntfy.sh, a Twilio
# relay, etc. Leave the env var unset to disable; this is a no-op by default.
SOS_WEBHOOK_URL = os.environ.get("SOS_WEBHOOK_URL")
last_sos_state = False
last_sos_id = None

# Boat payload: 9 legacy fields, or 13 with seq,fixAgeMs,sosId,gpsUtc appended.
LEGACY_FIELDS = 9
EXTENDED_FIELDS = 13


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
        # Columns added with the 13-field payload; ALTER is a no-op error on
        # databases that already have them.
        for table, column in [("packets", "seq"), ("packets", "fix_age_ms"),
                              ("packets", "sos_id"), ("packets", "gps_utc"),
                              ("packets", "rx_ms"), ("packets", "queued"),
                              ("sos_events", "sos_id")]:
            try:
                db_conn.execute(f"ALTER TABLE {table} ADD COLUMN {column} INTEGER")
            except sqlite3.OperationalError:
                pass
        db_conn.commit()


@app.route("/")
def dashboard():
    return render_template("dashboard.html")


@app.route("/data", methods=["POST"])
def receive_data():
    global last_seen_time, trip_start_time, last_sos_state, last_sos_id

    payload = request.get_json(silent=True) or {}
    raw = payload.get("raw", "")
    rssi = payload.get("rssi")
    # From the gateway: its millis() at radio receive, and whether the packet
    # waited in its RAM queue (backend/Wi-Fi outage). Absent from old gateways.
    rx_ms = payload.get("rx_ms")
    queued = payload.get("queued")

    parts = raw.split(",")
    if len(parts) in (LEGACY_FIELDS, EXTENDED_FIELDS):
        try:
            extended = len(parts) == EXTENDED_FIELDS
            ext = {
                "seq": int(parts[9]) if extended else None,
                "fix_age_ms": int(parts[10]) if extended else None,  # -1 = never had a fix
                "sos_id": int(parts[11]) if extended else None,      # 0 when sos == 0
                "gps_utc": int(parts[12]) if extended else None,     # HHMMSScc, 0 = no GPS time
            }

            last_seen_time = time.time()

            if trip_start_time is None and float(parts[4]) > 1.0:
                trip_start_time = time.time()

            latest_data.update({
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
                "last_seen": last_seen_time,
                "rx_ms": rx_ms,
                "queued": queued,
                **ext,
            })
            print("Updated:", latest_data)

            log_packet(latest_data)

            # One event per SOS: by sosId when the boat sends one (the boat
            # repeats sos=1 for 30 s with the same ID), else on the false -> true edge.
            if extended:
                new_event = latest_data["sos"] and ext["sos_id"] != last_sos_id
            else:
                new_event = latest_data["sos"] and not last_sos_state
            if new_event:
                log_sos_event(latest_data)
                notify_sos_webhook(latest_data)
            if latest_data["sos"]:
                last_sos_id = ext["sos_id"]
            last_sos_state = latest_data["sos"]

        except ValueError as e:
            print("Malformed packet, skipping:", raw, e)
    else:
        print("Unexpected field count, skipping:", raw)

    return jsonify({"status": "ok"})


@app.route("/latest", methods=["GET"])
def get_latest():
    response = dict(latest_data)
    response["overdue_status"] = compute_status()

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
                   rx_ms, queued
            FROM packets
            ORDER BY ts DESC
            LIMIT ?
            """,
            (limit,)
        ).fetchall()

    columns = ["ts", "boat_id", "gps_fix", "lat", "lng", "speed_kmph",
               "roll", "pitch", "sea_condition", "sos", "rssi",
               "seq", "fix_age_ms", "sos_id", "gps_utc", "rx_ms", "queued"]
    history = [dict(zip(columns, row)) for row in rows]
    return jsonify(history)


@app.route("/sos_log", methods=["GET"])
def get_sos_log():
    """Past SOS events, most recent first."""
    with db_lock:
        rows = db_conn.execute(
            "SELECT ts, boat_id, lat, lng FROM sos_events ORDER BY ts DESC"
        ).fetchall()

    events = [
        {"ts": ts, "boat_id": boat_id, "lat": lat, "lng": lng}
        for ts, boat_id, lat, lng in rows
    ]
    return jsonify(events)


@app.route("/reset_trip", methods=["POST"])
def reset_trip():
    global trip_start_time
    trip_start_time = None
    return jsonify({"status": "trip reset"})


def log_packet(data):
    with db_lock:
        db_conn.execute(
            """
            INSERT INTO packets
                (ts, boat_id, gps_fix, lat, lng, speed_kmph, roll, pitch,
                 sea_condition, sos, rssi, seq, fix_age_ms, sos_id, gps_utc,
                 rx_ms, queued)
            VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
            """,
            (
                data["last_seen"], data["boat_id"], int(data["gps_fix"]),
                data["lat"], data["lng"], data["speed_kmph"],
                data["roll"], data["pitch"], data["sea_condition"],
                int(data["sos"]), data["rssi"],
                data["seq"], data["fix_age_ms"], data["sos_id"], data["gps_utc"],
                data["rx_ms"],
                None if data["queued"] is None else int(bool(data["queued"]))
            )
        )
        db_conn.commit()


def log_sos_event(data):
    with db_lock:
        db_conn.execute(
            "INSERT INTO sos_events (ts, boat_id, lat, lng, sos_id) VALUES (?, ?, ?, ?, ?)",
            (data["last_seen"], data["boat_id"], data["lat"], data["lng"], data["sos_id"])
        )
        db_conn.commit()
    print("SOS EVENT LOGGED:", data["boat_id"], data["lat"], data["lng"])


def notify_sos_webhook(data):
    if not SOS_WEBHOOK_URL:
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
                "ts": data["last_seen"],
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