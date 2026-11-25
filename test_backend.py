"""Backend self-checks. Run from anywhere: python test_backend.py
Each test uses a throwaway SQLite DB in a temp dir; never touches boat_log.db.
A "backend restart" is simulated by reloading the module on the same DB file."""
import importlib
import os
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
os.chdir(tempfile.mkdtemp())  # backend opens boat_log.db relative to cwd at import
import backend

webhook_calls = []


def start_backend(fresh_db=True):
    """(Re)load backend.py; fresh_db=False keeps the DB file = restart."""
    global backend
    backend.db_conn.close()
    if fresh_db:
        os.chdir(tempfile.mkdtemp())
    backend = importlib.reload(backend)
    backend.init_db()
    backend.webhook_default = backend.SOS_WEBHOOK_ENABLED  # as configured, before the override
    # Webhook on, but captured instead of sent.
    backend.SOS_WEBHOOK_ENABLED = True
    backend.SOS_WEBHOOK_URL = "http://webhook.invalid/test"
    backend.requests.post = lambda url, **kw: webhook_calls.append(kw["json"])
    return backend.app.test_client()


def pkt(sos=0, seq=0, sos_id=0, boot_id=None, gps_utc=12345678):
    raw = f"B1,1,14.100000,121.600000,0.0,1.0,2.0,calm,{sos},{seq},120,{sos_id},{gps_utc}"
    return raw if boot_id is None else f"{raw},{boot_id}"


def post(client, raw, **gateway_fields):
    return client.post("/data", json={"raw": raw, "rssi": -80, **gateway_fields}).get_json()


def sos_rows(client):
    return client.get("/sos_log").get_json()


def test_parser_formats():
    c = start_backend()
    post(c, "B1,1,14.123456,121.654321,3.2,1.0,2.0,calm,0")  # legacy 9-field
    d = dict(backend.latest_data)
    assert d["lat"] == 14.123456 and d["seq"] is None and d["boot_id"] is None, d
    post(c, "B1,0,0.000000,0.000000,0.0,1.0,2.0,calm,0,7,-1,0,0")  # 13-field
    assert backend.latest_data["seq"] == 7 and backend.latest_data["fix_age_ms"] == -1
    post(c, pkt(seq=8, boot_id=4000000000))  # 14-field, uint32 bootId
    assert backend.latest_data["boot_id"] == 4000000000 and backend.latest_data["batt_v"] is None
    post(c, pkt(seq=9, boot_id=1) + ",7.41,1")  # 16-field: battV, battLow
    assert backend.latest_data["batt_v"] == 7.41 and backend.latest_data["batt_low"] == 1
    # Malformed / wrong field count / non-finite numbers change nothing.
    post(c, "B1,1,x,121.6,0.0,1.0,2.0,calm,1,12,150,305419898,12346078,1")
    post(c, "B1,1,2")
    post(c, pkt(seq=10, boot_id=1) + ",nan,0")
    post(c, "B1,1,inf,121.6,0.0,1.0,2.0,calm,0")
    assert backend.latest_data["seq"] == 9
    assert len(c.get("/history").get_json()) == 4
    assert c.get("/history").get_json()[0]["batt_v"] == 7.41


def test_ack_flow():
    c = start_backend()
    webhook_calls.clear()
    assert c.get("/latest").get_json()["sos"] is False  # nothing received yet
    post(c, pkt(sos=1, seq=1, sos_id=77, boot_id=1))
    post(c, pkt(sos=1, seq=2, sos_id=77, boot_id=1))  # repeat, same event
    post(c, pkt(sos=0, seq=3, sos_id=0, boot_id=1))   # boat window ended
    latest = c.get("/latest").get_json()
    assert latest["sos"] is True and latest["packet_sos"] is False, latest
    ev = latest["active_sos"]
    assert ev["sos_id"] == 77 and ev["received_ts"] and ev["stored_ts"], ev
    assert ev["displayed_ts"] is None and ev["ack_ts"] is None
    assert len(sos_rows(c)) == 1 and len(webhook_calls) == 1

    # Displayed -> acknowledged, with input validation.
    assert c.post("/sos/displayed", json={"id": ev["id"]}).get_json()["displayed_ts"]
    assert c.post("/sos/ack", json={}).status_code == 400
    assert c.post("/sos/ack", json={"id": "1"}).status_code == 400
    assert c.post("/sos/ack", json={"id": True}).status_code == 400
    assert c.post("/sos/ack", json={"id": 999}).status_code == 404
    acked = c.post("/sos/ack", json={"id": ev["id"]}).get_json()
    assert acked["ack_ts"] and acked["displayed_ts"], acked
    first_ack = acked["ack_ts"]
    assert c.post("/sos/ack", json={"id": ev["id"]}).get_json()["ack_ts"] == first_ack  # kept once
    latest = c.get("/latest").get_json()
    assert latest["sos"] is False and latest["active_sos"] is None

    # More repeats of the acked sosId do not re-open it.
    post(c, pkt(sos=1, seq=4, sos_id=77, boot_id=1))
    assert c.get("/latest").get_json()["sos"] is False and len(sos_rows(c)) == 1

    # A new sosId is a new active event.
    post(c, pkt(sos=1, seq=5, sos_id=78, boot_id=1))
    latest = c.get("/latest").get_json()
    assert latest["sos"] is True and latest["active_sos"]["sos_id"] == 78
    assert len(webhook_calls) == 2


def test_restart_mid_window():
    c = start_backend()
    webhook_calls.clear()
    post(c, pkt(sos=1, seq=1, sos_id=500, boot_id=9))
    assert len(sos_rows(c)) == 1 and len(webhook_calls) == 1

    c = start_backend(fresh_db=False)  # backend restarts; boat keeps repeating
    post(c, pkt(sos=1, seq=2, sos_id=500, boot_id=9))
    post(c, pkt(sos=1, seq=3, sos_id=500, boot_id=9))
    assert len(sos_rows(c)) == 1, sos_rows(c)
    assert len(webhook_calls) == 1, webhook_calls
    # The latch survives the restart.
    assert c.get("/latest").get_json()["active_sos"]["sos_id"] == 500
    # And a duplicate packet re-sent across the restart is still deduped.
    assert post(c, pkt(sos=1, seq=3, sos_id=500, boot_id=9))["status"] == "duplicate"


def test_reboot_seq_reset_no_false_dedupe():
    c = start_backend()
    for boot in (111, 222):  # boat reboots: seq restarts at 0 with a new bootId
        for seq in range(3):
            assert post(c, pkt(seq=seq, boot_id=boot))["status"] == "ok"
    assert len(c.get("/history").get_json()) == 6
    # A real duplicate (gateway re-send) is dropped and does not touch state.
    backend.latest_data["seq"] = None
    assert post(c, pkt(seq=1, boot_id=111))["status"] == "duplicate"
    assert backend.latest_data["seq"] is None
    assert len(c.get("/history").get_json()) == 6
    # Without bootId (older firmware) nothing is deduped.
    post(c, pkt(seq=5))
    post(c, pkt(seq=5))
    assert len(c.get("/history").get_json()) == 8


def test_queued_packet_timestamps():
    c = start_backend()
    before = time.time()
    post(c, pkt(seq=1, boot_id=5), rx_ms=1000, queued=True, age_ms=7000)
    row = c.get("/history?limit=1").get_json()[0]
    assert abs((row["arrival_ts"] - row["ts"]) - 7.0) < 1e-6, row
    assert row["arrival_ts"] >= before and row["age_ms"] == 7000 and row["queued"] == 1
    # A live packet then an older drained one: "last heard" never goes backwards.
    post(c, pkt(seq=3, boot_id=5), age_ms=0)
    live_seen = backend.last_seen_time
    post(c, pkt(seq=2, boot_id=5), queued=True, age_ms=5000)
    assert backend.last_seen_time == live_seen
    # Implausible age_ms is ignored: ts == arrival.
    for i, bad in enumerate(("7000", -5, True, 10 ** 12)):
        assert post(c, pkt(seq=10 + i, boot_id=6), age_ms=bad)["status"] == "ok"
        row = c.get("/history?limit=50").get_json()
        newest = max(row, key=lambda r: r["arrival_ts"])
        assert newest["age_ms"] is None and newest["ts"] == newest["arrival_ts"], (bad, newest)
    # Old gateway JSON without age_ms: ts == arrival.
    post(c, pkt(seq=20, boot_id=6))
    newest = max(c.get("/history?limit=50").get_json(), key=lambda r: r["arrival_ts"])
    assert newest["ts"] == newest["arrival_ts"] and newest["rx_ms"] is None
    # SOS event time comes from the corrected ts, received_ts from arrival.
    post(c, pkt(sos=1, seq=21, sos_id=42, boot_id=6), queued=True, age_ms=4000)
    ev = sos_rows(c)[0]
    assert abs((ev["received_ts"] - ev["ts"]) - 4.0) < 1e-6, ev


def test_sos_type():
    c = start_backend()
    webhook_calls.clear()
    base = pkt(sos=1, seq=1, sos_id=300, boot_id=2) + ",7.40,0"
    post(c, base + ",2")  # 17 fields: auto_tilt
    # Same event repeated; a mid-window trigger never changes the boat's type,
    # and the backend keeps the type of the packet that created the event.
    post(c, pkt(sos=1, seq=2, sos_id=300, boot_id=2) + ",7.40,0,2")
    ev = c.get("/latest").get_json()["active_sos"]
    assert ev["sos_type"] == 2 and len(sos_rows(c)) == 1, ev
    assert webhook_calls[0]["sos_type"] == 2 and "auto_tilt" in webhook_calls[0]["text"]
    assert c.get("/history?limit=1").get_json()[0]["sos_type"] == 2
    # 18 fields: water ingress event with water=1.
    post(c, pkt(sos=1, seq=4, sos_id=302, boot_id=2) + ",7.40,0,3,1")
    assert backend.latest_data["water"] == 1
    assert [r["sos_type"] for r in sos_rows(c) if r["sos_id"] == 302] == [3]
    # Older firmware: no sos_type -> None, still an event.
    post(c, pkt(sos=1, seq=3, sos_id=301, boot_id=2))
    assert c.get("/latest").get_json()["active_sos"]["sos_type"] is None


def test_review_fixes():
    c = start_backend()
    # Out-of-range ints are rejected as malformed (no 500, nothing stored).
    for raw in (pkt(seq=2 ** 70, boot_id=1), pkt(seq=1, boot_id=-5),
                pkt(seq=1, boot_id=1) + ",7.4,2", pkt(seq=1, boot_id=1) + ",7.4,0,1,7"):
        r = c.post("/data", json={"raw": raw, "rssi": -80})
        assert r.status_code == 200, (raw, r.status_code)
    assert c.get("/history").get_json() == []
    # Same sosId from two different boots = two real events.
    post(c, pkt(sos=1, seq=1, sos_id=0x12340001, boot_id=0x1234AAAA))
    post(c, pkt(sos=1, seq=1, sos_id=0x12340001, boot_id=0x1234BBBB))
    assert len(sos_rows(c)) == 2
    # A failing route check must not lose the SOS in the same packet.
    original = backend.check_route
    backend.check_route = lambda packet: 1 / 0
    try:
        assert post(c, pkt(sos=1, seq=2, sos_id=0x12340002, boot_id=0x1234BBBB))["status"] == "ok"
    finally:
        backend.check_route = original
    assert len(sos_rows(c)) == 3


def test_hostile_input_no_500():
    c = start_backend()
    # Wrong JSON shapes/types must not 500: the gateway drops a packet on any >= 400.
    for body in ([1, 2], {"raw": 5}, {"raw": None}, {"raw": ["a"]},
                 {"raw": pkt(seq=1, boot_id=1), "rssi": {"a": 1}},
                 {"raw": pkt(seq=2, boot_id=1), "rssi": [1]}):
        assert c.post("/data", json=body).status_code == 200, body
    assert [r["rssi"] for r in c.get("/history").get_json()] == [None, None]
    assert c.post("/sos/ack", json=[1]).status_code == 400
    # SQLite treats a negative LIMIT as unlimited.
    assert len(c.get("/history?limit=-1").get_json()) == 0
    # Non-ASCII boat id: SOS still logged (print used to raise on cp1252 consoles).
    c.post("/data", json={"raw": "Ω☃" + pkt(sos=1, seq=3, sos_id=5, boot_id=1)[2:]})
    assert len(sos_rows(c)) == 1
    # A drained older packet is stored but does not overwrite the live position.
    post(c, pkt(seq=10, boot_id=2).replace("14.100000", "10.000000"))
    post(c, pkt(seq=9, boot_id=2).replace("14.100000", "9.000000"), queued=True, age_ms=20000)
    assert backend.latest_data["lat"] == 10.0 and backend.latest_data["seq"] == 10


def test_mesh_relay_path():
    c = start_backend()
    # Relayed copy arrives first and is stored with its path; the later direct
    # copy of the same packet is a duplicate.
    assert post(c, pkt(sos=1, seq=1, sos_id=7, boot_id=3), via="R1")["status"] == "ok"
    assert post(c, pkt(sos=1, seq=1, sos_id=7, boot_id=3), via="")["status"] == "duplicate"
    post(c, pkt(seq=2, boot_id=3), via="")
    post(c, pkt(seq=3, boot_id=3))  # old gateway: no via field
    post(c, pkt(seq=4, boot_id=3), via="R1;drop")  # junk -> treated as unknown/direct
    assert [r["via"] for r in c.get("/history").get_json()] == [None, None, None, "R1"]
    assert len(sos_rows(c)) == 1 and backend.latest_data["via"] is None


def test_boat_selector():
    c = start_backend()
    post(c, pkt(seq=1, boot_id=1))
    post(c, pkt(seq=1, boot_id=2).replace("B1,", "B2,", 1).replace("14.100000", "10.000000"))
    assert c.get("/latest").get_json()["boat_id"] == "B2"  # newest from any boat
    b1 = c.get("/latest?boat=B1").get_json()
    assert b1["boat_id"] == "B1" and b1["lat"] == 14.1 and b1["boats"] == ["B1", "B2"]
    assert c.get("/latest?boat=B2").get_json()["lat"] == 10.0
    unknown = c.get("/latest?boat=B9").get_json()
    assert "boat_id" not in unknown and unknown["overdue_status"] == "no_data"
    # SOS from B2 still shows while B1 is selected.
    post(c, pkt(sos=1, seq=2, sos_id=4, boot_id=2).replace("B1,", "B2,", 1))
    b1 = c.get("/latest?boat=B1").get_json()
    assert b1["sos"] and b1["active_sos"]["boat_id"] == "B2" and not b1["packet_sos"]


def test_webhook_disabled_by_default():
    c = start_backend()
    webhook_calls.clear()
    assert "SOS_WEBHOOK_ENABLED" not in os.environ, "run tests without SOS_WEBHOOK_ENABLED"
    assert backend.webhook_default is False, "webhook must default to off"
    backend.SOS_WEBHOOK_ENABLED = backend.webhook_default
    post(c, pkt(sos=1, seq=1, sos_id=9, boot_id=1))
    assert len(sos_rows(c)) == 1 and webhook_calls == []


if __name__ == "__main__":
    tests = [v for k, v in sorted(globals().items()) if k.startswith("test_")]
    failed = 0
    for t in tests:
        try:
            t()
            print(f"PASS {t.__name__}")
        except Exception as e:  # a crash is a failure too, not an aborted run
            failed += 1
            print(f"FAIL {t.__name__}: {e!r}")
    print(f"{len(tests) - failed}/{len(tests)} passed")
    sys.exit(1 if failed else 0)
