"""Route corridor monitoring (Phase 2, P2.5). Pure logic, no Flask/DB.

Distance uses an equirectangular projection centred on the boat's latitude:
x = R * dlon * cos(lat0), y = R * dlat, then point-to-segment distance in
that plane. At harbour scale (segments of a few km) the error vs. a
great-circle distance is well under 1 %; it is not meant for ocean passages.
"""
import json
import math

EARTH_RADIUS_M = 6371000.0
MAX_FIX_AGE_MS = 3000  # same freshness rule as the boat's gpsFix


def load_route_config(path):
    """Return a validated config dict, or None (feature disabled) with a reason.

    File format (route.json):
      {"points": [[lat, lng], ...],   # >= 2 points, the real route, from the user
       "corridor_width_m": 200,       # FULL width; off-route beyond width / 2
       "off_route_count": 5}          # PLACEHOLDER: consecutive valid positions
    """
    try:
        with open(path, encoding="utf-8") as f:
            cfg = json.load(f)
    except FileNotFoundError:
        return None, f"no route config at {path}"
    except (OSError, ValueError) as e:
        return None, f"unreadable route config {path}: {e}"

    points = cfg.get("points")
    width = cfg.get("corridor_width_m")
    count = cfg.get("off_route_count", 5)
    if not points:
        return None, "route config has no points (fill in the real route to enable)"
    try:
        points = [(float(lat), float(lng)) for lat, lng in points]
    except (TypeError, ValueError):
        return None, "route points must be [lat, lng] pairs"
    if len(points) < 2 or not all(-90 <= la <= 90 and -180 <= lo <= 180 for la, lo in points):
        return None, "route needs >= 2 valid [lat, lng] points"
    if not isinstance(width, (int, float)) or isinstance(width, bool) or width <= 0:
        return None, "corridor_width_m must be a positive number"
    if not isinstance(count, int) or isinstance(count, bool) or count < 1:
        return None, "off_route_count must be a positive integer"
    return {"points": points, "corridor_width_m": float(width), "off_route_count": count}, None


def distance_to_route_m(lat, lng, points):
    """Shortest distance in metres from (lat, lng) to the route polyline."""
    cos_lat0 = math.cos(math.radians(lat))

    def to_xy(p_lat, p_lng):
        return (EARTH_RADIUS_M * math.radians(p_lng - lng) * cos_lat0,
                EARTH_RADIUS_M * math.radians(p_lat - lat))

    best = math.inf
    for (a_lat, a_lng), (b_lat, b_lng) in zip(points, points[1:]):
        ax, ay = to_xy(a_lat, a_lng)
        bx, by = to_xy(b_lat, b_lng)
        dx, dy = bx - ax, by - ay
        seg_len2 = dx * dx + dy * dy
        # Boat is the origin; project it onto the segment, clamped to the ends.
        t = 0.0 if seg_len2 == 0 else max(0.0, min(1.0, -(ax * dx + ay * dy) / seg_len2))
        best = min(best, math.hypot(ax + t * dx, ay + t * dy))
    return best


def is_valid_position(gps_fix, fix_age_ms):
    """Only fresh fixes count; everything else is ignored (no count, no reset)."""
    return bool(gps_fix) and fix_age_ms is not None and 0 <= fix_age_ms < MAX_FIX_AGE_MS


class RouteMonitor:
    """Per-boat off-route / back-on-route detection with a consecutive-count filter."""

    def __init__(self, cfg, initial_off_route=None):
        self.points = cfg["points"]
        self.half_width_m = cfg["corridor_width_m"] / 2.0
        self.needed = cfg["off_route_count"]
        # boat_id -> {"off": bool, "streak": int, "distance_m": float | None}
        self.state = {b: {"off": off, "streak": 0, "distance_m": None}
                      for b, off in (initial_off_route or {}).items()}

    def update(self, boat_id, lat, lng, gps_fix, fix_age_ms):
        """Feed one packet. Returns ("off_route" | "on_route", distance_m) on a
        state change, else None. Invalid positions return None and change nothing."""
        if not is_valid_position(gps_fix, fix_age_ms):
            return None
        st = self.state.setdefault(boat_id, {"off": False, "streak": 0, "distance_m": None})
        dist = distance_to_route_m(lat, lng, self.points)
        st["distance_m"] = dist
        outside = dist > self.half_width_m
        if outside == st["off"]:  # consistent with the current state
            st["streak"] = 0
            return None
        st["streak"] += 1
        if st["streak"] < self.needed:
            return None
        st["off"] = outside
        st["streak"] = 0
        return ("off_route" if outside else "on_route"), dist

    def status(self, boat_id):
        st = self.state.get(boat_id)
        return None if st is None else {"off_route": st["off"], "distance_m": st["distance_m"]}
