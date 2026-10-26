"""Route corridor tests (P2.5), synthetic coordinates only -- NOT the real
ferry route. Run from anywhere: python test_route.py"""
import importlib
import json
import math
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import route

# Synthetic L-shaped route: 0.02 deg east (~2.19 km) then 0.01 deg north (~1.11 km).
POINTS = [(10.3000, 123.9000), (10.3000, 123.9200), (10.3100, 123.9200)]
CFG = {"points": POINTS, "corridor_width_m": 200.0, "off_route_count": 5}  # off beyond 100 m
M_PER_DEG_LAT = route.EARTH_RADIUS_M * math.pi / 180  # ~111195 m


def haversine_m(a, b):
    (la1, lo1), (la2, lo2) = [(math.radians(x), math.radians(y)) for x, y in (a, b)]
    h = math.sin((la2 - la1) / 2) ** 2 + math.cos(la1) * math.cos(la2) * math.sin((lo2 - lo1) / 2) ** 2
    return 2 * route.EARTH_RADIUS_M * math.asin(math.sqrt(h))


ON = (10.3000, 123.9100)      # on the first segment
OUT = (10.3020, 123.9100)     # ~222 m north of it
EDGE_IN = (10.3000 + 95 / M_PER_DEG_LAT, 123.9100)   # 95 m: inside
EDGE_OUT = (10.3000 + 105 / M_PER_DEG_LAT, 123.9100)  # 105 m: outside


def feed(mon, positions, fix=1, age=500):
    return [mon.update("B1", la, lo, fix, age) for la, lo in positions]


def test_distance_matches_haversine():
    # Perpendicular to segment 1: pure latitude offset.
    d = route.distance_to_route_m(*OUT, POINTS)
    assert abs(d - haversine_m(OUT, (10.3000, 123.9100))) < 0.5, d
    # Beyond the start of the route: nearest point is the first vertex.
    p = (10.2990, 123.8980)
    d = route.distance_to_route_m(*p, POINTS)
    ref = haversine_m(p, POINTS[0])
    assert abs(d - ref) / ref < 0.005, (d, ref)
    # Near the corner, east of segment 2.
    p = (10.3050, 123.9230)
    ref = haversine_m(p, (10.3050, 123.9200))
    assert abs(route.distance_to_route_m(*p, POINTS) - ref) / ref < 0.005
    assert route.distance_to_route_m(*ON, POINTS) < 0.01


def test_on_route_no_events():
    mon = route.RouteMonitor(CFG)
    assert feed(mon, [ON, EDGE_IN] * 10) == [None] * 20
    assert mon.status("B1")["off_route"] is False


def test_off_route_after_five_then_back_on():
    mon = route.RouteMonitor(CFG)
    res = feed(mon, [OUT] * 6)
    assert res[:4] == [None] * 4 and res[4][0] == "off_route" and res[5] is None, res
    assert abs(res[4][1] - 222.4) < 1
    res = feed(mon, [ON] * 5)
    assert res[:4] == [None] * 4 and res[4][0] == "on_route", res


def test_invalid_fixes_ignored():
    mon = route.RouteMonitor(CFG)
    feed(mon, [OUT] * 3)
    # No fix, stale fix, legacy (no fixAgeMs), never-had-fix: neither count nor reset.
    assert mon.update("B1", *ON, 0, 500) is None
    assert mon.update("B1", *ON, 1, 3000) is None
    assert mon.update("B1", *ON, 1, None) is None
    assert mon.update("B1", *ON, 1, -1) is None
    assert mon.update("B1", *OUT, 0, 500) is None   # an invalid OUT does not count either
    res = feed(mon, [OUT] * 2)
    assert res[0] is None and res[1][0] == "off_route", res  # 3 + 2 valid = 5


def test_flapping_at_edge_no_events():
    mon = route.RouteMonitor(CFG)
    assert feed(mon, [EDGE_IN, EDGE_OUT] * 20) == [None] * 40
    # The sequence above ended on EDGE_OUT (streak 1); EDGE_IN resets it.
    assert feed(mon, [EDGE_IN] + [EDGE_OUT] * 4 + [EDGE_IN] + [EDGE_OUT] * 4) == [None] * 10
    assert feed(mon, [EDGE_OUT])[0][0] == "off_route"  # 5 consecutive at last
    assert feed(mon, [EDGE_IN, EDGE_OUT] * 20) == [None] * 40  # flapping while off: stays off


def test_boats_independent():
    mon = route.RouteMonitor(CFG)
    for _ in range(4):
        mon.update("B1", *OUT, 1, 500)
        mon.update("B2", *ON, 1, 500)
    assert mon.update("B2", *ON, 1, 500) is None
    assert mon.update("B1", *OUT, 1, 500)[0] == "off_route"


def test_config_validation():
    d = tempfile.mkdtemp()

    def load(obj):
        p = os.path.join(d, "r.json")
        with open(p, "w", encoding="utf-8") as f:
            f.write(obj if isinstance(obj, str) else json.dumps(obj))
        return route.load_route_config(p)

    shipped, reason = route.load_route_config(
        os.path.join(os.path.dirname(os.path.abspath(__file__)), "route.json"))
    assert shipped is None and "no points" in reason  # repo ships disabled
    assert load({"points": [[10.3, 123.9]], "corridor_width_m": 200})[0] is None  # 1 point
    assert load({"points": [[10.3, 123.9], [95, 0]], "corridor_width_m": 200})[0] is None
    assert load({"points": POINTS, "corridor_width_m": 0})[0] is None
    assert load({"points": POINTS, "corridor_width_m": True})[0] is None
    assert load({"points": POINTS, "corridor_width_m": 200, "off_route_count": 0})[0] is None
    assert load("{not json")[0] is None
    assert route.load_route_config(os.path.join(d, "missing.json"))[0] is None
    cfg, _ = load({"points": [list(p) for p in POINTS], "corridor_width_m": 200})
    assert cfg["off_route_count"] == 5 and cfg["corridor_width_m"] == 200.0


def test_backend_integration_and_restart():
    os.chdir(tempfile.mkdtemp())
    cfg_path = os.path.join(os.getcwd(), "route.json")
    with open(cfg_path, "w", encoding="utf-8") as f:
        json.dump({"points": [list(p) for p in POINTS], "corridor_width_m": 200}, f)
    os.environ["ROUTE_CONFIG"] = cfg_path
    import backend
    backend = importlib.reload(backend)
    backend.init_db()
    c = backend.app.test_client()

    def send(seq, pos, fix=1, age=500):
        raw = (f"B1,{fix},{pos[0]:.6f},{pos[1]:.6f},0.0,1.0,2.0,calm,0,{seq},{age},0,0,7,7.40,0,0,0")
        assert c.post("/data", json={"raw": raw, "rssi": -80}).get_json()["status"] == "ok"

    for s in range(4):
        send(s, OUT)
    send(4, OUT, fix=0)  # ignored
    assert c.get("/route_events").get_json() == []
    send(5, OUT)
    events = c.get("/route_events").get_json()
    assert [e["event"] for e in events] == ["off_route"] and abs(events[0]["distance_m"] - 222.4) < 1
    assert c.get("/latest").get_json()["route"]["off_route"] is True

    # Restart: state seeded from the DB, so more OUT positions raise nothing new.
    backend.db_conn.close()
    backend = importlib.reload(backend)
    backend.init_db()
    c = backend.app.test_client()
    for s in range(6, 12):
        send(s, OUT)
    assert len(c.get("/route_events").get_json()) == 1
    for s in range(12, 17):
        send(s, ON)
    assert [e["event"] for e in c.get("/route_events").get_json()] == ["on_route", "off_route"]
    del os.environ["ROUTE_CONFIG"]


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
