"""Tests for frm_relay summarisers. Run:  python -m unittest -v  (from the relay folder)"""

import json
import threading
import unittest
import urllib.request
from http.server import ThreadingHTTPServer

import frm_relay as r


class PowerTests(unittest.TestCase):
    def test_sums_groups_and_counts_trips(self):
        out = r.summarise_power([
            {"PowerProduction": 100, "PowerConsumed": 80, "PowerCapacity": 200,
             "PowerMaxConsumed": 150, "FuseTriggered": False, "BatteryCapacity": 100,
             "BatteryPercent": 50, "BatteryDifferential": -5,
             "BatteryTimeEmpty": "00:10:00", "BatteryTimeFull": "00:00:00"},
            {"PowerProduction": 0, "PowerConsumed": 0, "PowerCapacity": 50,
             "PowerMaxConsumed": 90, "FuseTriggered": True, "BatteryCapacity": 300,
             "BatteryPercent": 100, "BatteryDifferential": 2,
             "BatteryTimeEmpty": "00:00:00", "BatteryTimeFull": "00:20:00"},
        ])
        self.assertEqual(out["prod"], 100)
        self.assertEqual(out["cap"], 250)
        self.assertEqual(out["circuits"], 2)
        self.assertEqual(out["tripped"], 1)
        self.assertTrue(out["hasBatt"])
        self.assertAlmostEqual(out["batt"], 87.5)       # capacity-weighted
        self.assertEqual(out["battTime"], "00:20:00")   # from the largest battery bank

    def test_empty_and_garbage(self):
        for payload in ([], None, {}, "nope", [1, 2]):
            out = r.summarise_power(payload if payload is not None else [])
            self.assertFalse(out["hasBatt"])
            self.assertEqual(out["tripped"], 0)

    def test_non_finite_numbers_do_not_break_json(self):
        out = r.summarise_power([{"PowerProduction": float("nan"), "PowerCapacity": "x"}])
        json.dumps(out, allow_nan=False)


class ElevatorTests(unittest.TestCase):
    def test_have_is_total_minus_remaining(self):
        out = r.summarise_elevator([{"CurrentPhase": [
            {"Name": "Nuclear Pasta", "RemainingCost": 999, "TotalCost": 1000}],
            "FullyUpgraded": False, "UpgradeReady": True}])
        self.assertTrue(out["present"])
        self.assertTrue(out["ready"])
        self.assertEqual(out["parts"], [{"n": "Nuclear Pasta", "have": 1, "total": 1000}])

    def test_limits_parts_and_handles_missing(self):
        parts = [{"Name": f"P{i}", "RemainingCost": 0, "TotalCost": 1} for i in range(9)]
        out = r.summarise_elevator([{"CurrentPhase": parts}])
        self.assertEqual(len(out["parts"]), r.MAX_ELEVATOR_PARTS)
        self.assertFalse(r.summarise_elevator([])["present"])


class SinkTests(unittest.TestCase):
    def test_accepts_both_value_spellings(self):
        out = r.summarise_sink([{"NumCoupon": 2, "Percent": 12.34, "PointsToCoupon": 5,
                                 "TotalPoints": 9,
                                 "GraphPoints": [{"Index": 0, "value": 10},
                                                 {"Index": 1, "Value": 20}]}])
        self.assertEqual(out["graph"], [10, 20])
        self.assertEqual(out["rate"], 20)
        self.assertEqual(out["coupons"], 2)


class TrainTests(unittest.TestCase):
    OK = {"Name": "A", "Derailed": False, "SelfDriving": "SDLE_NoError", "Path": "PDE_NoError"}

    def test_reasons(self):
        self.assertIsNone(r.train_problem(self.OK))
        self.assertEqual(r.train_problem({**self.OK, "Derailed": True}), "DERAILED")
        self.assertEqual(r.train_problem({**self.OK, "SelfDriving": "SDLE_NoPath"}), "NO PATH")
        self.assertEqual(r.train_problem({**self.OK, "Path": "PDE_StationUnreachable"}),
                         "UNREACHABLE")
        self.assertEqual(r.train_problem({**self.OK, "SelfDriving": "SDLE_Brand_New"}),
                         "BRAND_NEW")

    def test_no_timetable_is_opt_in(self):
        parked = {**self.OK, "SelfDriving": "SDLE_NoTimeTable"}
        self.assertIsNone(r.train_problem(parked))
        self.assertEqual(r.train_problem(parked, alert_no_timetable=True), "NO TIMETABLE")

    def test_caps_alerts_and_sorts_derailed_first(self):
        trains = [{**self.OK, "Name": f"T{i}", "SelfDriving": "SDLE_NoPower"} for i in range(7)]
        trains.append({**self.OK, "Name": "Wreck", "Derailed": True})
        out = r.summarise_trains(trains)
        self.assertEqual(out["total"], 8)
        self.assertEqual(out["ok"], 0)
        self.assertEqual(len(out["alerts"]), r.MAX_TRAIN_ALERTS)
        self.assertEqual(out["more"], 3)
        self.assertEqual(out["alerts"][0]["n"], "Wreck")

    def test_names_are_ascii_and_short(self):
        out = r.summarise_trains([{**self.OK, "Name": "Zug üö " + "x" * 50,
                                   "Derailed": True}])
        name = out["alerts"][0]["n"]
        self.assertTrue(name.isascii())
        self.assertLessEqual(len(name), 18)


class SummaryTests(unittest.TestCase):
    def test_game_false_when_nothing_fetched(self):
        self.assertFalse(r.build_summary({})["game"])
        self.assertFalse(r.build_summary({k: None for k in r.ENDPOINTS})["game"])

    def test_demo_summary_stays_small_for_the_cyd(self):
        summary = r.build_summary(r.DemoSource().fetch())
        self.assertTrue(summary["game"])
        size = len(json.dumps(summary, separators=(",", ":"), allow_nan=False))
        self.assertLess(size, 1500)

    def test_worst_case_summary_size(self):
        long = "W" * 80
        raw = {
            "getPower": [{"PowerProduction": 1e9, "BatteryCapacity": 1, "BatteryPercent": 99.9,
                          "BatteryTimeFull": long}] * 40,
            "getSpaceElevator": [{"CurrentPhase": [
                {"Name": long, "RemainingCost": 1, "TotalCost": 10**9}] * 10}],
            "getResourceSink": [{"NumCoupon": 10**6, "TotalPoints": 10**15,
                                 "GraphPoints": [{"value": 10**9}] * 50}],
            "getTrains": [{"Name": long, "Derailed": True}] * 300,
            "getDroneStation": [{"Name": long, "DroneStatus": "Cannot Unload"}] * 300,
        }
        size = len(json.dumps(r.build_summary(raw), separators=(",", ":")))
        self.assertLess(size, 2000)  # firmware reserves well above this


class DroneTests(unittest.TestCase):
    def test_counts_and_alerts(self):
        out = r.summarise_drones([
            {"Name": "A", "DroneStatus": "En Route"},
            {"Name": "B", "DroneStatus": "Docked"},
            {"Name": "C", "DroneStatus": "Cannot Unload"},
            {"Name": "D", "DroneStatus": "Not Enough Fuel"},
            {"Name": "Hub", "DroneStatus": "No Drone"},
            {"Name": "E", "DroneStatus": "Taking Off"},
        ])
        self.assertEqual(out["ports"], 6)
        self.assertEqual(out["total"], 5)      # the port without a drone is not counted
        self.assertEqual(out["flying"], 2)
        self.assertEqual(out["ok"], 3)
        self.assertEqual(out["alerts"], [{"n": "D", "why": "NO FUEL"},
                                         {"n": "C", "why": "CANNOT UNLOAD"}])

    def test_caps_alerts_and_handles_empty(self):
        out = r.summarise_drones([{"Name": f"P{i}", "DroneStatus": "Not Enough Fuel"}
                                  for i in range(9)])
        self.assertEqual(len(out["alerts"]), r.MAX_DRONE_ALERTS)
        self.assertEqual(out["more"], 9 - r.MAX_DRONE_ALERTS)
        for payload in ([], {}, "nope", [1, 2]):
            self.assertEqual(r.summarise_drones(payload)["total"], 0)


class ServerTests(unittest.TestCase):
    def test_summary_endpoint_serves_compact_json(self):
        state = r.State()
        state.set(r.build_summary(r.DemoSource().fetch()))
        server = ThreadingHTTPServer(("127.0.0.1", 0), r.make_handler(state))
        threading.Thread(target=server.serve_forever, daemon=True).start()
        try:
            port = server.server_address[1]
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/summary", timeout=3) as resp:
                self.assertEqual(resp.status, 200)
                self.assertIsNotNone(resp.headers.get("Content-Length"))
                data = json.loads(resp.read())
            self.assertTrue(data["game"])
            self.assertIn("age", data)
            for key in ("power", "elev", "sink", "trains"):
                self.assertIn(key, data)
        finally:
            server.shutdown()
            server.server_close()

    def test_stale_data_reports_game_false(self):
        state = r.State()
        state.set(r.build_summary(r.DemoSource().fetch()))
        state.updated -= 60
        self.assertFalse(state.get()["game"])


if __name__ == "__main__":
    unittest.main()
