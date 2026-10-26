"""Payload parser self-check. Run from anywhere: python test_backend.py
Uses a throwaway SQLite DB in a temp dir; never touches boat_log.db."""
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
os.chdir(tempfile.mkdtemp())  # backend opens boat_log.db relative to cwd at import
import backend

backend.init_db()
client = backend.app.test_client()


def post(raw):
    client.post("/data", json={"raw": raw, "rssi": -80})
    return dict(backend.latest_data)


def sos_events():
    return len(client.get("/sos_log").get_json())


# Old 9-field packets still parse; new fields are None.
d = post("B1,1,14.123456,121.654321,3.2,1.0,2.0,calm,0")
assert d["lat"] == 14.123456 and d["seq"] is None and d["sos_id"] is None, d

# 13-field packet.
d = post("B1,0,0.000000,0.000000,0.0,1.0,2.0,calm,0,7,-1,0,0")
assert d["seq"] == 7 and d["fix_age_ms"] == -1 and not d["gps_fix"], d

# Same sosId repeated = one event; a new sosId = a second event.
post("B1,1,14.1,121.6,0.0,1.0,2.0,calm,1,8,120,305419897,12345678")
post("B1,1,14.1,121.6,0.0,1.0,2.0,calm,1,9,130,305419897,12345778")
assert sos_events() == 1
post("B1,1,14.1,121.6,0.0,1.0,2.0,calm,0,10,140,0,12345878")
post("B1,1,14.1,121.6,0.0,1.0,2.0,calm,1,11,150,305419898,12345978")
assert sos_events() == 2

# Malformed / wrong field count are skipped without changing state.
post("B1,1,x,121.6,0.0,1.0,2.0,calm,1,12,150,305419898,12346078")
post("B1,1,2")
assert backend.latest_data["seq"] == 11

rows = client.get("/history").get_json()
assert [r["seq"] for r in rows][:2] == [11, 10], rows[:2]
assert rows[0]["queued"] is None and rows[0]["rx_ms"] is None  # old gateway JSON

# Gateway fields from the hardened gateway.
client.post("/data", json={"raw": "B1,1,14.1,121.6,0.0,1.0,2.0,calm,0,13,150,0,12346178",
                           "rssi": -90, "rx_ms": 123456, "queued": True})
row = client.get("/history?limit=1").get_json()[0]
assert row["seq"] == 13 and row["rx_ms"] == 123456 and row["queued"] == 1, row
print("backend parser self-check OK")
