"""Black-box checks against the same NDJSON bridge used to replay surveyed routes."""

import json
import sys
import unittest
from collections import Counter
from pathlib import Path

from common import HERE, MONDAY, MOTOR, TRUCK, Engine, at, request
from replay_vake import PROFILES, approach


class Georgia(unittest.TestCase):
    def use(self, district, *options):
        path = HERE / "fixtures" / f"{district}.json"
        self.data = json.loads(path.read_bytes())
        self.router = self.enterContext(Engine(EXE, path, *options))

    def ask(self, mode, *positions, error=None, **kwargs):
        r = self.router(request(self.data, mode, *positions, **kwargs))
        if error:
            self.assertEqual(r["error"], error, r)
            self.assertNotIn("steps", r)
        else:
            self.assertEqual(r.get("generation"), self.data["generation"], r)
            self.assertEqual(r["mode"], mode)
            self.assertEqual(r["time_ms"], sum(s["time_ms"] for s in r["steps"]))
            self.assertEqual(r["weight_ms"], sum(s["weight_ms"] for s in r["steps"]))
            self.assertGreaterEqual(r["weight_ms"], r["time_ms"])
            self.assertEqual(r["steps"][-1]["turn"], "arrive")
            self.assertEqual(r["steps"][-1]["end"], len(r["shape"]) - 1)
            for a, b in zip(r["steps"], r["steps"][1:]):
                self.assertEqual(a["end"], b["begin"])
        return r

    def test_planning_recommends_a_lane_without_claiming_an_observation(self):
        self.use("vake", "--taxi-through")
        dest = at("park", 1)
        plan = self.ask("taxi", at("avenue"), dest)
        self.assertEqual(plan["tile_binding"], "unbound")
        self.assertIsNone(plan["steps"][0]["entry_lane"])
        self.assertEqual(plan["steps"][0]["recommended_entry_lane"], 3)
        self.ask("taxi", at("avenue", 0.92), dest, error="lane_required")
        known = self.ask("taxi", at("avenue", 0.92, 2), dest)
        self.assertEqual(known["steps"][0]["entry_lane"], 2)
        self.assertNotIn("recommended_entry_lane", known["steps"][0])

    def test_entitlement_is_separate_from_the_survey_and_the_mode(self):
        for grant in [(), ("--taxi-through",), ("--two-wheels",)]:
            self.use("vake", *grant)
            for mode in MOTOR:
                allowed = (
                    mode == "bus"
                    or mode == "taxi"
                    and "--taxi-through" in grant
                    or mode in ("motorcycle", "moped")
                    and "--two-wheels" in grant
                )
                trip = self.ask(mode, at("avenue"), at("park", 1))
                expected = ["bus-turn"] if allowed else ["loop", "loop-south", "return"]
                self.assertEqual([s["road"] for s in trip["steps"]], ["avenue", *expected, "park"])
                first = trip["steps"][0]
                self.assertEqual(first["exit_lane"], 3 if allowed else 2)
                lanes = first["lanes"]
                self.assertEqual([x["lane"] for x in lanes if x["active"]], [first["exit_lane"]])
                self.assertEqual(lanes[2]["kind"], "bus")
                self.assertEqual((lanes[2]["left_cm"], lanes[2]["right_cm"]), (175, 525))
                self.assertEqual(lanes[2]["indications"], ["right"])
                self.assertEqual(lanes[2]["access"], allowed)
                self.assertTrue(all(not x["active"] or x["access"] for x in lanes))
                if allowed:
                    self.assertEqual(first["turn"], "right")
                    self.assertEqual(first["sign"]["bearing"], 180)
                    self.assertIn("პარკი", first["instruction"])
                self.ask(
                    mode, at("contra"), at("contra", 1), error=None if mode == "bus" else "no_route"
                )
        self.ask("taxi", at("avenue"), at("park", 1), taxi_through=True, error="invalid_request")

    def test_early_weave_missed_turn_detour_and_lane_continuity_at_via(self):
        self.use("vake", "--taxi-through")
        dest = at("park", 1)
        early = self.ask("taxi", at("avenue", 0, 1), dest, reroute=True, language="en")
        step = early["steps"][0]
        self.assertEqual([c["lane"] for c in step["changes"]], [2, 3])
        self.assertLessEqual(step["changes"][0]["by_m"], step["changes"][1]["after_m"])
        self.assertLessEqual(step["changes"][-1]["by_m"], step["distance_m"] * 0.74)
        self.assertIn("Park", step["instruction"])
        late = self.ask("taxi", at("avenue", 0.91, 2), dest, reroute=True)
        self.assertEqual(late["steps"][1]["road"], "loop")
        self.ask("taxi", at("avenue", 0.91, 1), dest, error="no_route", reroute=True)
        self.ask("taxi", at("avenue", 0.91), dest, error="lane_required", reroute=True)
        via = self.ask("taxi", at("feeder"), at("avenue", 0.94, 2), dest)
        self.assertEqual([s["leg"] for s in via["steps"]], [0, 0, 1, 1, 1, 1, 1])
        self.assertEqual(via["steps"][1]["exit_lane"], via["steps"][2]["entry_lane"])
        self.assertEqual(via["steps"][3]["road"], "loop")
        self.ask("auto", at("avenue", 0.1, 3), dest, error="no_route")

    def test_unobserved_lane_requires_one_reachable_exit_from_all_positions(self):
        self.use("vake", "--taxi-through")
        destination = at("park", 1)
        for mode, lanes in [("auto", 2), ("taxi", 3)]:
            route = self.ask(mode, at("avenue"), destination, reroute=True)
            first = route["steps"][0]
            self.assertFalse(route["origin_lane_known"])
            self.assertIsNone(first["entry_lane"])
            self.assertEqual(first["exit_lane"], lanes)
            self.assertEqual(len(first["lane_options"]), lanes)
            for i, option in enumerate(first["lane_options"], 1):
                self.assertEqual(option["entry_lane"], i)
                self.assertEqual(len(option["changes"]), lanes - i)
            self.ask(mode, at("avenue", 0.92), destination, reroute=True, error="lane_required")
        self.ask("auto", at("avenue", 0.59), destination, reroute=True, error="lane_required")

    def test_navigation_keeps_indications_and_marks_the_restricted_lane(self):
        self.use("vake", "--taxi-through")
        start, end = at("avenue", 0, 2), at("park", 1)
        for block in [[], [dict(road="avenue", lane=3)]]:
            q = request(self.data, "taxi", start, end, blocked=block)
            full = self.router(q)
            nav = self.router(dict(q, format="navigation"))
            self.assertEqual(full["weight_ms"], nav["weight_ms"])
            self.assertEqual(full["steps"][0]["lanes"], nav["steps"][0]["lanes"])
            lane = nav["steps"][0]["lanes"][2]
            self.assertEqual(lane["access"], not block)
            self.assertEqual(lane["active"], not block)
            self.assertEqual([s[0] for s in nav["sections"]], [s["road"] for s in full["steps"]])

    def test_closures_do_not_poison_or_reuse_the_wrong_tree(self):
        self.use("vake")
        for i in range(50):
            closed = [dict(road="avenue", lane=3, to="bus-turn", to_lane=1)] if i % 2 else []
            r = self.ask("bus", at("avenue", 0.01, 2), at("park", 0.7), blocked=closed, reroute=True)
            self.assertEqual(r["steps"][1]["road"], "loop" if closed else "bus-turn")
        for blocked in [[dict(road="avenue", lane=2)], [dict(road="return")]]:
            self.ask("auto", at("avenue"), at("park", 1), blocked=blocked, error="no_route")
        self.ask(
            "auto",
            at("avenue"),
            at("park", 1),
            blocked=[dict(road="tbd")],
            error="generation_mismatch",
        )

    def test_every_percent_of_the_vake_approach(self):
        totals = Counter()
        for _, mode, grants in PROFILES:
            permitted = mode == "bus" or bool(grants)
            # Each adjacent change needs 3 or 4 seconds at 50 km/h on a 249 m approach.
            seconds = 4 if mode in ("truck", "bus") else 3
            span = seconds * 50 / 3.6 / 249.03
            right = {1: 0.74 - 2 * span, 2: 0.74 - span, 3: 1}
            straight = {1: 0.68 - span, 2: 1, 3: 0.70 - span}
            for closed, lane, point, reply, prepared in approach(EXE, mode, grants):
                fraction = point / 100
                starts = [lane] if lane else ([1, 2, 3] if permitted else [1, 2])
                if lane == 3 and not permitted:
                    expected = "no_route"
                elif permitted and not closed and all(fraction <= right[i] for i in starts):
                    expected = "bus-turn"
                elif all(fraction <= straight[i] for i in starts):
                    expected = "loop"
                else:
                    # Lane 2 always leads straight, even when no single instruction works.
                    expected = "lane_required" if not lane else "no_route"
                case = mode, grants, closed, lane, point
                self.assertEqual(reply, prepared, case)
                actual = reply.get("error") or reply["steps"][1]["road"]
                self.assertEqual(actual, expected, case)
                totals[actual] += 1
                if "error" in reply:
                    self.assertNotIn("steps", reply)
                    continue
                first = reply["steps"][0]
                self.assertEqual(first["turn"], "right" if expected == "bus-turn" else "through")
                self.assertEqual(first["entry_lane"], lane)
                self.assertEqual(first["exit_lane"], 3 if expected == "bus-turn" else 2)
                self.assertEqual(first["lanes"][2]["access"], permitted)
                self.assertTrue(all(not x["active"] or x["access"] for x in first["lanes"]))
        self.assertEqual(totals, {"bus-turn": 932, "loop": 3302, "no_route": 2078, "lane_required": 888})

    def test_saburtalo(self):
        self.use("saburtalo")
        origin, dest = at("west"), at("east", 1)
        cases = [
            ("bicycle", "bike-a", {}),
            ("moped", "bridge", {}),
            ("motorcycle", "rapid", {}),
            ("motorcycle", "bridge", dict(blocked=[dict(road="rapid")])),
            ("auto", "bridge", dict(delays=[dict(road="rapid", seconds=40)])),
            ("truck", "service", {}),
            ("truck", "bridge", dict(departure=MONDAY + 10800)),
            ("truck", "service", dict(departure=MONDAY - 15)),
            ("truck", "bypass", dict(truck=dict(TRUCK, height_cm=420))),
            ("truck", "bypass", dict(truck=dict(TRUCK, mass_kg=20000))),
        ]
        for mode, expected, opts in cases:
            r = self.ask(mode, origin, dest, **opts)
            self.assertEqual(r["steps"][1]["road"], expected, (mode, opts))
        for name in ["toll", "unknown"]:
            for mode in MOTOR:
                self.ask(mode, at(name), dest, error="no_route", reroute=True)
                self.ask(mode, origin, at(name, 1), error="no_route")
        self.ask("truck", origin, dest, truck={}, error="invalid_request")

    def test_old_tbilisi(self):
        self.use("old-tbilisi")
        for mode in ["pedestrian", "bicycle", "hiking"]:
            r = self.ask(mode, at("square"), at("museum", 1))
            self.assertEqual(r["steps"][1]["road"], "zebra")
            if mode == "bicycle":
                self.assertIn("dismount", r["steps"][1]["warnings"])
            for name in ["boat", "quay"]:
                self.ask(mode, at(name), at(name, 1), error="no_route")
        self.ask("pedestrian", at("stairs"), at("stairs", 1), step_free=True, error="no_route")
        self.ask("moped", at("square"), at("museum", 1), error="no_route")

    def test_mountains(self):
        self.use("mountains")
        origin, dest = at("hut"), at("summit", 1)
        for max_grade, departure, route in [
            (1, 1783224000, "forest"),
            (2, MONDAY, "forest"),
            (2, 1783224000, "summer"),
        ]:
            r = self.ask("hiking", origin, dest, max_difficulty=max_grade, departure=departure)
            self.assertEqual(r["steps"][1]["road"], route)
            self.assertGreater(r["ascent_m"], 20)
        r = self.ask(
            "hiking", origin, dest, max_difficulty=3, exposed=True, blocked=[dict(road="forest")]
        )
        self.assertEqual(r["steps"][1]["road"], "ridge")
        for mode in ["pedestrian", "hiking"]:
            self.ask(mode, origin, dest, blocked=[dict(road="forest")], error="no_route")
        for name in ["climb", "ford"]:
            self.ask("hiking", at(name), at(name, 1), max_difficulty=3, exposed=True, error="no_route")

    def test_coordinates_are_direction_and_level_aware(self):
        self.use("vake")
        p = dict(lat=41.71, lon=44.750375)
        end = at("flyover", 0.9)
        self.ask("auto", p, end, error="ambiguous_location")
        self.ask("auto", dict(p, level=1), end)
        self.ask("auto", dict(p, heading=0, heading_accuracy=10), end)
        self.ask("auto", dict(p, heading=0, heading_accuracy=60), end, error="ambiguous_location")
        self.ask("auto", dict(p, heading=180, heading_accuracy=10, level=1), end, error="unsnappable")
        self.ask("auto", dict(p, level=-1), end, error="no_route")
        self.ask("auto", dict(lat=40.4, lon=44.2), end, error="outside_georgia")
        self.ask("auto", dict(lat=41.85, lon=44.78), end, error="outside_coverage")

    def test_pinned_inputs(self):
        self.use("vake")
        query = request(self.data, "auto", at("avenue"), at("park", 1))
        for field, value, code in [
            ("generation", "other", "generation_mismatch"),
            ("version", 2, "invalid_request"),
            ("mode", "hovercraft", "invalid_request"),
            ("departure", 1930000000, "stale_survey"),
            ("ignore_restrictions", True, "invalid_request"),
            ("departure", None, "invalid_request"),
            ("locations", [at("avenue", -0.05), at("park", 1)], "invalid_request"),
        ]:
            self.assertEqual(self.router({**query, field: value})["error"], code)
        for line in ["", "{", "{}", "[]", "[" * 50000, '{"version":1,' + json.dumps(query)[1:]]:
            self.assertEqual(self.router(line)["error"], "invalid_request")
        self.ask("auto", at("avenue"), at("park", 1))


if __name__ == "__main__":
    EXE = Path(sys.argv.pop(1)).resolve()
    unittest.main()
