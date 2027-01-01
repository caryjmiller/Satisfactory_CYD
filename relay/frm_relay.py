#!/usr/bin/env python3
"""
FRM relay for the Satisfactory CYD display.

Polls the Ficsit Remote Monitoring (FRM) mod's web server on this PC, boils the
large JSON responses down to one small summary, and serves that summary to the
CYD at  http://<this-pc>:8090/summary

Uses only the Python standard library (Python 3.8+). No pip installs needed.

    python frm_relay.py            # normal use, game running with FRM web server
    python frm_relay.py --demo     # fake animated data, no game needed

Version: 0.2.0
"""

import argparse
import json
import math
import sys
import threading
import time
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

VERSION = "0.2.0"

# Limits that keep the summary small enough for the CYD (no PSRAM).
MAX_ELEVATOR_PARTS = 4
MAX_TRAIN_ALERTS = 5
MAX_DRONE_ALERTS = 4
MAX_GRAPH_POINTS = 10
MAX_NAME_CHARS = 22

# FRM self-driving error codes -> short text for the display.
# SDLE_NoTimeTable is ignored by default: a train parked on purpose with no
# timetable is not a fault. Override with --alert-no-timetable.
SELF_DRIVING_TEXT = {
    "SDLE_NoPower": "NO POWER",
    "SDLE_NoTimeTable": "NO TIMETABLE",
    "SDLE_InvalidNextStop": "BAD NEXT STOP",
    "SDLE_InvalidLocomotivePlacement": "BAD LOCO SETUP",
    "SDLE_NoPath": "NO PATH",
    "SDLE_StationUnreachable": "UNREACHABLE",
    "SDLE_StationUnreachableWithSignals": "BLOCKED SIGNALS",
    "SDLE_LongWaitAtSignal": "STUCK AT SIGNAL",
}
PATH_TEXT = {
    "PDE_StationUnreachable": "UNREACHABLE",
    "PDE_StationUnreachableWithSignals": "BLOCKED SIGNALS",
}

# FRM drone port statuses (getDroneStation "DroneStatus") that need attention.
DRONE_ALERT_TEXT = {
    "Not Enough Fuel": "NO FUEL",
    "Cannot Unload": "CANNOT UNLOAD",
}
DRONE_FLYING = ("En Route", "Taking Off", "Docking")
# A port with no drone of its own is normal (it can be a destination only).
DRONE_NONE = "No Drone"


# --------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------

_warned = set()


def warn_once(key, message):
    """Log a problem the first time it happens so the console stays readable."""
    if key not in _warned:
        _warned.add(key)
        print(f"[warn] {message}", flush=True)


def field(obj, name, default, where):
    """Read a field from an FRM object, logging clearly if the mod no longer sends it."""
    if isinstance(obj, dict) and name in obj and obj[name] is not None:
        return obj[name]
    warn_once(
        f"{where}.{name}",
        f"{where}: field '{name}' is missing. The mod's data format may have "
        f"changed; the display will show {default!r} for it.",
    )
    return default


def num(value, default=0.0):
    try:
        result = float(value)
    except (TypeError, ValueError):
        return default
    return result if math.isfinite(result) else default


def ascii_name(text, limit=MAX_NAME_CHARS):
    """The CYD's built-in fonts are ASCII only, so strip anything else."""
    clean = "".join(ch if 32 <= ord(ch) < 127 else "?" for ch in str(text))
    return clean[:limit]


def as_list(payload):
    if isinstance(payload, list):
        return payload
    if isinstance(payload, dict):
        return [payload]
    return []


# --------------------------------------------------------------------------
# Summarisers: FRM endpoint payload -> compact dict for the CYD
# --------------------------------------------------------------------------

def summarise_power(payload):
    groups = [g for g in as_list(payload) if isinstance(g, dict)]
    prod = cons = cap = maxc = 0.0
    batt_cap = batt_weighted = batt_diff = 0.0
    tripped = 0
    batt_time = "--:--:--"
    biggest_battery = -1.0
    for g in groups:
        prod += num(field(g, "PowerProduction", 0, "getPower"))
        cons += num(field(g, "PowerConsumed", 0, "getPower"))
        cap += num(field(g, "PowerCapacity", 0, "getPower"))
        maxc += num(field(g, "PowerMaxConsumed", 0, "getPower"))
        if bool(field(g, "FuseTriggered", False, "getPower")):
            tripped += 1
        bcap = num(field(g, "BatteryCapacity", 0, "getPower"))
        bpct = num(field(g, "BatteryPercent", 0, "getPower"))
        bdiff = num(field(g, "BatteryDifferential", 0, "getPower"))
        batt_cap += bcap
        batt_weighted += bcap * bpct
        batt_diff += bdiff
        if bcap > biggest_battery and bcap > 0:
            biggest_battery = bcap
            key = "BatteryTimeEmpty" if bdiff < 0 else "BatteryTimeFull"
            batt_time = ascii_name(field(g, key, "--:--:--", "getPower"), 10)
    return {
        "prod": round(prod, 1),
        "cons": round(cons, 1),
        "cap": round(cap, 1),
        "maxc": round(maxc, 1),
        "hasBatt": batt_cap > 0,
        "batt": round(batt_weighted / batt_cap, 1) if batt_cap > 0 else 0.0,
        "battDiff": round(batt_diff, 1),
        "battTime": batt_time,
        "circuits": len(groups),
        "tripped": tripped,
    }


def summarise_elevator(payload):
    items = [e for e in as_list(payload) if isinstance(e, dict)]
    if not items:
        return {"present": False, "ready": False, "done": False, "parts": []}
    elev = items[0]
    parts = []
    for p in as_list(field(elev, "CurrentPhase", [], "getSpaceElevator")):
        if not isinstance(p, dict):
            continue
        total = int(num(field(p, "TotalCost", 0, "getSpaceElevator.CurrentPhase")))
        remaining = int(num(field(p, "RemainingCost", 0, "getSpaceElevator.CurrentPhase")))
        parts.append({
            "n": ascii_name(field(p, "Name", "?", "getSpaceElevator.CurrentPhase")),
            "have": max(0, total - remaining),
            "total": total,
        })
    return {
        "present": True,
        "ready": bool(field(elev, "UpgradeReady", False, "getSpaceElevator")),
        "done": bool(field(elev, "FullyUpgraded", False, "getSpaceElevator")),
        "parts": parts[:MAX_ELEVATOR_PARTS],
    }


def summarise_sink(payload):
    items = [s for s in as_list(payload) if isinstance(s, dict)]
    if not items:
        return {"present": False, "coupons": 0, "pct": 0.0, "toNext": 0,
                "total": 0, "rate": 0, "graph": []}
    sink = items[0]
    graph = []
    for point in as_list(sink.get("GraphPoints", [])):
        if isinstance(point, dict):
            # The mod's docs show both "Value" and "value"; accept either.
            graph.append(int(num(point.get("Value", point.get("value", 0)))))
    graph = graph[-MAX_GRAPH_POINTS:]
    return {
        "present": True,
        "coupons": int(num(field(sink, "NumCoupon", 0, "getResourceSink"))),
        "pct": round(num(field(sink, "Percent", 0, "getResourceSink")), 1),
        "toNext": int(num(field(sink, "PointsToCoupon", 0, "getResourceSink"))),
        "total": int(num(field(sink, "TotalPoints", 0, "getResourceSink"))),
        "rate": graph[-1] if graph else 0,
        "graph": graph,
    }


def train_problem(train, alert_no_timetable=False):
    """Return a short reason string if this train needs attention, else None."""
    if bool(field(train, "Derailed", False, "getTrains")):
        return "DERAILED"
    if bool(train.get("PendingDerail", False)):
        return "COLLISION RISK"
    power = train.get("PowerInfo")
    if isinstance(power, dict) and bool(power.get("FuseTriggered", False)):
        return "FUSE TRIPPED"
    code = str(field(train, "SelfDriving", "SDLE_NoError", "getTrains"))
    if code == "SDLE_NoTimeTable" and not alert_no_timetable:
        code = "SDLE_NoError"
    if code != "SDLE_NoError":
        return SELF_DRIVING_TEXT.get(code, ascii_name(code.replace("SDLE_", ""), 16).upper())
    path = str(train.get("Path", "PDE_NoError"))
    if path != "PDE_NoError":
        return PATH_TEXT.get(path, ascii_name(path.replace("PDE_", ""), 16).upper())
    return None


def summarise_trains(payload, alert_no_timetable=False):
    trains = [t for t in as_list(payload) if isinstance(t, dict)]
    alerts = []
    for t in trains:
        why = train_problem(t, alert_no_timetable)
        if why:
            alerts.append({"n": ascii_name(field(t, "Name", "Train", "getTrains"), 18),
                           "why": why})
    # Worst first: derailments at the top of the short list.
    alerts.sort(key=lambda a: 0 if a["why"] == "DERAILED" else 1)
    return {
        "total": len(trains),
        "ok": len(trains) - len(alerts),
        "alerts": alerts[:MAX_TRAIN_ALERTS],
        "more": max(0, len(alerts) - MAX_TRAIN_ALERTS),
    }


def summarise_drones(payload):
    """One entry per drone port. Ports without their own drone are not counted."""
    ports = [p for p in as_list(payload) if isinstance(p, dict)]
    total = flying = 0
    alerts = []
    for port in ports:
        status = str(field(port, "DroneStatus", DRONE_NONE, "getDroneStation"))
        if status == DRONE_NONE:
            continue
        total += 1
        if status in DRONE_FLYING:
            flying += 1
        if status in DRONE_ALERT_TEXT:
            alerts.append({"n": ascii_name(field(port, "Name", "Drone Port", "getDroneStation"), 18),
                           "why": DRONE_ALERT_TEXT[status]})
    alerts.sort(key=lambda a: 0 if a["why"] == "NO FUEL" else 1)
    return {
        "ports": len(ports),
        "total": total,
        "ok": total - len(alerts),
        "flying": flying,
        "alerts": alerts[:MAX_DRONE_ALERTS],
        "more": max(0, len(alerts) - MAX_DRONE_ALERTS),
    }


def build_summary(raw, alert_no_timetable=False):
    """raw: dict of endpoint name -> parsed JSON (or None if that fetch failed)."""
    reachable = any(v is not None for v in raw.values())
    return {
        "v": 1,
        "game": reachable,
        "power": summarise_power(raw.get("getPower") or []),
        "elev": summarise_elevator(raw.get("getSpaceElevator") or []),
        "sink": summarise_sink(raw.get("getResourceSink") or []),
        "trains": summarise_trains(raw.get("getTrains") or [], alert_no_timetable),
        "drones": summarise_drones(raw.get("getDroneStation") or []),
    }


# --------------------------------------------------------------------------
# Data sources
# --------------------------------------------------------------------------

ENDPOINTS = ("getPower", "getSpaceElevator", "getResourceSink", "getTrains",
             "getDroneStation")


class FrmSource:
    """Fetches the endpoints from the real mod."""

    def __init__(self, base_url, token=None, timeout=3.0):
        self.base_url = base_url.rstrip("/")
        self.token = token
        self.timeout = timeout
        self._was_up = None

    def fetch(self):
        raw = {}
        for name in ENDPOINTS:
            raw[name] = self._get(name)
        up = any(v is not None for v in raw.values())
        if up != self._was_up:
            if up:
                print(f"[info] Connected to the game at {self.base_url}", flush=True)
            else:
                print(f"[info] Game not reachable at {self.base_url}. Is Satisfactory "
                      f"running, and did you type  /frm http start  in chat?", flush=True)
            self._was_up = up
        return raw

    def _get(self, name):
        request = urllib.request.Request(f"{self.base_url}/{name}")
        if self.token:
            request.add_header("X-FRM-Authorization", self.token)
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                return json.loads(response.read().decode("utf-8", errors="replace"))
        except urllib.error.HTTPError as err:
            warn_once(f"http.{name}.{err.code}",
                      f"{name}: the mod answered HTTP {err.code}. If this is 401 or "
                      f"403, pass the mod's token with --token.")
        except (urllib.error.URLError, OSError, ValueError):
            pass  # game closed or web server not started; reported once in fetch()
        return None


class DemoSource:
    """Animated fake data in the same shape the mod sends, for testing without the game."""

    def __init__(self):
        self.start = time.time()

    def fetch(self):
        t = time.time() - self.start
        wave = math.sin(t / 8.0)
        cons = 1450 + 500 * wave
        cap = 1800.0
        tripped = cons > cap  # trips for a few seconds each cycle
        power = [{
            "CircuitGroupID": 0,
            "PowerProduction": 0.0 if tripped else cons,
            "PowerConsumed": 0.0 if tripped else cons,
            "PowerCapacity": cap,
            "PowerMaxConsumed": 2100.0,
            "BatteryPercent": 50 + 45 * math.sin(t / 20.0),
            "BatteryCapacity": 2000.0,
            "BatteryDifferential": 30 * math.cos(t / 20.0),
            "BatteryTimeEmpty": "00:42:10",
            "BatteryTimeFull": "01:15:30",
            "FuseTriggered": tripped,
        }]
        delivered = int(t * 3) % 1000
        elevator = [{
            "CurrentPhase": [
                {"Name": "Nuclear Pasta", "RemainingCost": 1000 - delivered, "TotalCost": 1000},
                {"Name": "Biochemical Sculptor", "RemainingCost": 250, "TotalCost": 1000},
                {"Name": "AI Expansion Server", "RemainingCost": 0, "TotalCost": 256},
                {"Name": "Ballistic Warp Drive", "RemainingCost": 180, "TotalCost": 200},
            ],
            "FullyUpgraded": False,
            "UpgradeReady": False,
        }]
        pct = (t * 2.5) % 100
        sink = [{
            "Name": "A.W.E.S.O.M.E.",
            "NumCoupon": 3 + int(t * 2.5 // 100),
            "Percent": pct,
            "GraphPoints": [{"Index": i, "value": int(4200 + 900 * math.sin((t / 6.0) + i))}
                            for i in range(10)],
            "PointsToCoupon": int((100 - pct) * 1830),
            "TotalPoints": 4812345 + int(t * 70),
        }]
        derailed = int(t / 15) % 2 == 1  # one train derails every other 15 s
        trains = [
            {"Name": "Iron Express", "Derailed": False, "PendingDerail": False,
             "SelfDriving": "SDLE_NoError", "Path": "PDE_NoError"},
            {"Name": "Coal Runner", "Derailed": derailed, "PendingDerail": False,
             "SelfDriving": "SDLE_NoError", "Path": "PDE_NoError"},
            {"Name": "Oil Line 2", "Derailed": False, "PendingDerail": False,
             "SelfDriving": "SDLE_LongWaitAtSignal" if derailed else "SDLE_NoError",
             "Path": "PDE_NoError"},
            {"Name": "Parked Spare", "Derailed": False, "PendingDerail": False,
             "SelfDriving": "SDLE_NoTimeTable", "Path": "PDE_NoError"},
        ]
        phase = int(t / 6) % 4
        cycle = ("Loading", "Taking Off", "En Route", "Docking")
        drones = [
            {"Name": "Oil Rig North", "PairedStation": "Main Base",
             "DroneStatus": cycle[phase]},
            {"Name": "Quartz Cave", "PairedStation": "Main Base",
             "DroneStatus": cycle[(phase + 2) % 4]},
            {"Name": "Sulfur Outpost", "PairedStation": "Main Base",
             "DroneStatus": "Not Enough Fuel" if derailed else "En Route"},
            {"Name": "Main Base", "PairedStation": "None", "DroneStatus": "No Drone"},
        ]
        return {"getPower": power, "getSpaceElevator": elevator,
                "getResourceSink": sink, "getTrains": trains,
                "getDroneStation": drones}


# --------------------------------------------------------------------------
# Poller + HTTP server
# --------------------------------------------------------------------------

class State:
    def __init__(self):
        self.lock = threading.Lock()
        self.summary = build_summary({})
        self.updated = 0.0

    def set(self, summary):
        with self.lock:
            self.summary = summary
            self.updated = time.time()

    def get(self):
        with self.lock:
            out = dict(self.summary)
            age = time.time() - self.updated if self.updated else 9999.0
        out["age"] = round(min(age, 9999.0), 1)
        if age > 10:  # poller stalled: do not present old numbers as live
            out["game"] = False
        return out


def poll_forever(source, state, interval, alert_no_timetable):
    while True:
        started = time.time()
        try:
            state.set(build_summary(source.fetch(), alert_no_timetable))
        except Exception as err:  # keep the relay alive whatever the mod sends
            warn_once(f"poll.{type(err).__name__}", f"Unexpected data from the mod: {err!r}")
        time.sleep(max(0.1, interval - (time.time() - started)))


def make_handler(state):
    class Handler(BaseHTTPRequestHandler):
        server_version = f"frm-relay/{VERSION}"

        def do_GET(self):
            path = self.path.split("?", 1)[0]
            if path == "/summary":
                body = json.dumps(state.get(), separators=(",", ":")).encode()
            elif path == "/":
                body = json.dumps(state.get(), indent=2).encode()
            else:
                self.send_error(404)
                return
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *_args):
            pass  # one request every 2 s would flood the console

    return Handler


def main(argv=None):
    parser = argparse.ArgumentParser(description="Relay Satisfactory FRM data to a CYD display.")
    parser.add_argument("--frm", default="http://localhost:8082",
                        help="address of the mod's web server (default: %(default)s)")
    parser.add_argument("--port", type=int, default=8090,
                        help="port the CYD connects to (default: %(default)s)")
    parser.add_argument("--interval", type=float, default=1.0,
                        help="seconds between polls of the game (default: %(default)s)")
    parser.add_argument("--token", default=None,
                        help="FRM token, only if the mod rejects requests without one")
    parser.add_argument("--demo", action="store_true",
                        help="serve animated fake data; the game is not needed")
    parser.add_argument("--alert-no-timetable", action="store_true",
                        help="also flag self-driving trains that have no timetable")
    args = parser.parse_args(argv)

    source = DemoSource() if args.demo else FrmSource(args.frm, args.token)
    state = State()
    threading.Thread(target=poll_forever,
                     args=(source, state, args.interval, args.alert_no_timetable),
                     daemon=True).start()

    try:
        server = ThreadingHTTPServer(("0.0.0.0", args.port), make_handler(state))
    except OSError as err:
        print(f"[error] Could not open port {args.port}: {err}. Is the relay already "
              f"running, or is another program using the port? Try --port 8091.")
        return 1
    mode = "DEMO data" if args.demo else f"game at {args.frm}"
    print(f"FRM relay {VERSION}: serving {mode} on port {args.port}")
    print(f"Check it in a browser on this PC:  http://localhost:{args.port}/")
    print("Press Ctrl+C to stop.")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nStopped.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
