"""Revisit a missed lane or meet a delivery window without waiting out a ban."""

import json
import random
import sys
import tempfile
import unittest
from pathlib import Path

from cycles import grid, plans
from timed import MONTH
from common import MONDAY, MOTOR, Engine, at, lane, request, road, survey, turn

A, B, C, D, E = [[round(44.78 + i / 1000, 6), 41.75] for i in range(5)]
ban = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=481)]
back = road("back", [B, A], [lane(MOTOR, turn("in", "uturn"))])


class Windows(unittest.TestCase):
    def routers(self, roads):
        directory = self.enterContext(tempfile.TemporaryDirectory())
        file = Path(directory) / "roads.json"
        self.data = survey(roads)
        file.write_text(json.dumps(self.data))
        for flags in ((), ("--prepare",)):
            with Engine(EXE, file, *flags, "--stats") as router:
                yield router

    def test_earlier_openings_preserve_the_approach_to_a_pickup(self):
        for seed, mode, seconds, points, expected in [
            (2172, "auto", 119, [at("r5"), at("r15", 0.25), at("r5", 1)], (435444, 375444)),
            (
                7782,
                "pedestrian",
                -180,
                [at("r3", 0.5), at("r8", 0.25), at("r0", 0.5)],
                (1828379, 1588379),
            ),
            (8479, "bicycle", -180, [at("r8"), at("r16", 0.25), at("r7", 1)], (684698, 474698)),
        ]:
            data = grid(random.Random(seed))
            q = request(data, mode, *points, departure=MONTH + seconds, reroute=seed in (7782, 8479))
            with self.subTest(seed=seed):
                self.assertEqual(min(plans(data, q)), expected)
                for route in self.routers(data["roads"]):
                    result = route(q)
                    self.assertEqual((result["weight_ms"], result["time_ms"]), expected)

    def test_an_arrival_does_not_depend_on_streets_beyond_the_destination(self):
        data = grid(random.Random(82654), 3, 0.9)
        q = request(data, "auto", at("r1", 1), at("r17"), departure=MONDAY + 119)
        self.assertEqual(min(plans(data, q)), (398615, 368615))
        for route in self.routers(data["roads"]):
            self.assertEqual(route(dict(q, arrive_by=q["departure"] + 368)), {"error": "no_route"})
            for slack in [369, 400, 480, 1000]:
                result = route(dict(q, arrive_by=q["departure"] + slack))
                self.assertEqual((result["weight_ms"], result["time_ms"]), (398615, 368615))

    def test_multiple_pickups_on_a_cyclic_district(self):
        for seed, seconds, points, weight, duration, count in [
            (0, 14, [at("r850"), at("r693", 1), at("r63", 1)], 1538004, 1538004, 39),
            (3, 240, [at("r741", 0.5), at("r1729", 1), at("r1499", 1)], 2680886, 2590886, 70),
        ]:
            for route in self.routers(grid(random.Random(seed), 24)["roads"]):
                q = request(self.data, "auto", *points, departure=MONDAY + seconds, reroute=True)
                result = route(q)
                self.assertEqual((result["weight_ms"], result["time_ms"]), (weight, duration))
                self.assertEqual(len(result["steps"]), count)
                self.assertIn(points[1]["road"], [s["road"] for s in result["steps"]])

        for route in self.routers(grid(random.Random(9), 24)["roads"]):
            stops = [at("r1516"), at("r755", 1), at("r1491", 1), at("r771", 1)]
            for length in (2, 4):
                q = request(self.data, "auto", *stops[:length], departure=MONDAY - 180, reroute=True)
                self.assertEqual(route(q), {"error": "no_route"})

    def test_intersecting_calendars_can_seal_the_last_approach(self):
        for n, seed, start, end, when in [
            (6, 4, at("r77"), at("r65", 1), MONDAY),
            (8, 9, at("r78"), at("r93", 1), MONDAY - 180),
            (8, 1, at("r43", 0.5), at("r74", 1), MONTH - 1),
            (8, 12, at("r95", 0.5), at("r138", 1), MONTH - 75),
            (24, 1, at("r1090"), at("r1231", 1), MONTH - 180),
        ]:
            with self.subTest(seed=seed, n=n):
                for route in self.routers(grid(random.Random(seed), n)["roads"]):
                    for mode in ["auto", "bicycle"] if n == 24 else ["auto"]:
                        q = request(self.data, mode, start, end, departure=when, reroute=True)
                        self.assertEqual(route(q), {"error": "no_route"})

    def test_no_uturn_to_pass_up_an_open_street_to_the_same_lane(self):
        # The given street reaches the same lane sooner. Blocking it makes the return necessary.
        for seed, mode, offset, start, end, street, weight in [
            (2938, "auto", -180, at("r10", 0), at("r19", 1), "r3", 569178),
            (7241, "auto", 50, at("r2", 1), at("r3", 0.5), "r13", 360061),
            (8202, "pedestrian", 0, at("r4", 0.5), at("r10", 0.25), "r16", 850927),
            (9719, "auto", 59, at("r12", 0), at("r17", 0.25), "r8", 320526),
        ]:
            data = grid(random.Random(seed))
            q = request(data, mode, start, end, departure=MONTH + offset, reroute=seed == 9719)
            with self.subTest(seed=seed):
                self.assertEqual(plans(data, q), [])
                for route in self.routers(data["roads"]):
                    self.assertEqual(route(q), {"error": "no_route"})
                    if seed == 7241:
                        self.assertEqual(route(dict(q, departure=MONTH)), {"error": "no_route"})
                    control = route(dict(q, blocked=[dict(road=street)]))
                    self.assertEqual(control["weight_ms"], weight)
                    self.assertTrue(any(s["turn"] == "uturn" for s in control["steps"]))

    def test_a_slow_approach_must_fit_the_continuous_street_window(self):
        for route in self.routers(grid(random.Random(11046))["roads"]):
            q = request(
                self.data, "bicycle", at("r9", 0.5), at("r17", 1), departure=MONTH + 14, reroute=True
            )
            self.assertEqual(route(q), {"error": "no_route"})
            result = route(dict(q, departure=MONTH + 34))
            self.assertEqual(result["weight_ms"], 488157)
            self.assertEqual(
                [s["road"] for s in result["steps"]], "r9 r16 r19 r13 r6 r2 r10 r12 r20 r17".split()
            )

    def test_a_later_opening_cannot_send_a_walker_around_the_district_before_a_pickup(self):
        data = grid(random.Random(6114))
        start, pickup, end = at("r15", 1), at("r1", 0.25), at("r18", 1)
        q = request(data, "pedestrian", start, pickup, end, departure=MONDAY + 14)
        # The path enumerator admits an extra circuit before the pickup to reach the 08:20 opening.
        self.assertEqual(plans(data, q), [(1479846, 1269846)])
        visit = dict(q, locations=[start, at("r19", 1), pickup, end])
        self.assertEqual(min(plans(data, visit)), (1479846, 1269846))
        for route in self.routers(data["roads"]):
            direct = route(dict(q, locations=[start, pickup]))
            self.assertEqual(direct["time_ms"], 159825)
            self.assertEqual(route(q), {"error": "no_route"})
            required = route(visit)
            self.assertEqual((required["weight_ms"], required["time_ms"]), (1479846, 1269846))
            self.assertEqual(sum(s["time_ms"] for s in required["steps"] if s["leg"] < 2), 661939)

    def test_a_closed_unused_street_cannot_rule_out_a_parallel_block(self):
        for route in self.routers(grid(random.Random(5953))["roads"]):
            q = request(self.data, "auto", at("r5", 0), at("r15", 1), departure=MONDAY)
            result = route(q)
            self.assertEqual(result["weight_ms"], 338196)
            self.assertEqual([s["road"] for s in result["steps"]][1:4], ["r12", "r19", "r18"])
            self.assertEqual(result, route(dict(q, blocked=[dict(road="r0")])))

    def test_target_lane_matters_even_if_both_turns_temporarily_close(self):
        for gate in ("turn", "road"):
            first = road(
                "in",
                [A, B],
                [
                    lane(
                        MOTOR,
                        turn("side", lane=i, **(dict(closed=ban) if gate == "turn" else {})),
                        turn("back", "uturn", delay_s=60),
                    )
                    for i in (1, 2)
                ],
            )
            side = road(
                "side",
                [B, C],
                [lane(MOTOR, turn("end")), lane(MOTOR)],
                **(dict(closed=ban) if gate == "road" else {}),
            )
            for router in self.routers([first, back, side, road("end", [C, D], [lane(MOTOR)])]):
                for end in [at("side", 1, 1), at("end", 1)]:
                    q = request(self.data, "auto", at("in", 0.3, 2), end, reroute=True)
                    actual = router(q)
                    control = router(dict(q, departure=MONDAY - 300))
                    self.assertGreater(control["time_ms"], 60000)
                    self.assertEqual(actual.get("steps"), control["steps"])
                    self.assertEqual(
                        router(dict(q, locations=[at("in", 0.3, 1), end])), {"error": "no_route"}
                    )

    def test_a_closed_middle_lane_makes_the_return_necessary(self):
        all_day = [dict(modes=["auto"], days=[1], from_minute=0, to_minute=1440)]
        first = road(
            "in",
            [A, B],
            [
                lane(MOTOR, turn("back", "uturn", delay_s=60), change_right=[[0, 1]]),
                lane(MOTOR, closed=all_day, change_right=[[0, 1]]),
                lane(MOTOR, turn("side", closed=ban)),
            ],
        )
        returning = road("back", [B, A], [lane(MOTOR, turn("in", "uturn", 3))])
        for router in self.routers([first, returning, road("side", [B, C], [lane(MOTOR)])]):
            q = request(self.data, "auto", at("in", 0, 1), at("side", 1))
            self.assertEqual(router(q).get("steps"), router(dict(q, departure=MONDAY + 60))["steps"])

    def test_turn_closure_spans_the_entire_possible_crossing_window(self):
        def denied(start, end):
            return dict(modes=["auto"], days=[1], from_minute=start, to_minute=end)

        for bans in (
            [denied(480, 600)],
            [denied(481, 600), denied(480, 481)],
            [denied(481, 600), denied(480, 482)],
        ):
            first = road(
                "in",
                [A, B],
                [
                    lane(MOTOR, turn("side", closed=bans), turn("back", "uturn", delay_s=60)),
                    lane(MOTOR, turn("side")),
                ],
            )
            returning = road("back", [B, A], [lane(MOTOR, turn("in", "uturn", 2))])
            for router in self.routers([first, returning, road("side", [B, C], [lane(MOTOR)])]):
                for start in (MONDAY - 1, MONDAY):
                    q = request(self.data, "auto", at("in", 0, 1), at("side", 1), departure=start)
                    control = router(dict(q, blocked=[dict(road="in", lane=1, to="side", to_lane=1)]))
                    self.assertEqual([s["road"] for s in control["steps"]], ["in", "back", "in", "side"])
                    self.assertEqual(router(q), control)

    def test_lane_uncertainty_cannot_justify_a_waiting_loop(self):
        first = road(
            "in",
            [A, B],
            [
                lane(MOTOR, turn("side", lane=1, closed=ban), turn("back", "uturn", delay_s=60)),
                lane(MOTOR, turn("side", lane=2), turn("back", "uturn", delay_s=60)),
            ],
        )
        for router in self.routers([first, back, road("side", [B, C], [lane(MOTOR), lane(MOTOR)])]):
            for number, expected in [(1, "no_route"), (2, None), (None, "lane_required")]:
                q = request(self.data, "auto", at("in", 0.3, number), at("side", 1), reroute=True)
                r = router(q)
                self.assertEqual(r.get("error"), expected)
                if not expected:
                    self.assertLess(r["time_ms"], 20000)

    def test_loose_deadlines_and_unrelated_calendars_cannot_change_the_fast_route(self):
        first = road(
            "in",
            [A, D],
            [
                lane(MOTOR, turn("return", "uturn"), change_right=[[0, 1]]),
                lane(MOTOR, change_left=[[0, 1]], change_right=[[0, 1]], speed_kph=3),
                lane(MOTOR, turn("end"), change_left=[[0, 1]]),
            ],
            speed_kph=60,
        )
        returning = road("return", [D, A], [lane(MOTOR, turn("in", "uturn", 3))], speed_kph=60)
        for disconnected in ([], [road("far", [B, C], [lane(MOTOR)], closed=ban)]):
            for router in self.routers(
                [first, returning, road("end", [D, E], [lane(MOTOR)]), *disconnected]
            ):
                q = request(self.data, "auto", at("in", 0, 1), at("end", 1))
                clear = router(q)
                self.assertLess(clear["time_ms"], 60000)
                for seconds in (120, 3600):
                    self.assertEqual(router(dict(q, arrive_by=MONDAY + seconds)), clear)

    def test_unknown_approach_can_use_a_loop_to_synchronize(self):
        first = road(
            "in",
            [A, B],
            [
                lane(MOTOR, turn("end"), turn("back", "uturn", 1)),
                lane(MOTOR, turn("end", delay_s=60), turn("back", "uturn", 2), change_left=[[0.4, 1]]),
            ],
        )
        returning = road("back", [B, A], [lane(MOTOR, turn("in", "uturn", i)) for i in (1, 2)])
        for router in self.routers(
            [
                first,
                returning,
                road("end", [B, C], [lane(MOTOR)]),
                road("far", [D, E], [lane(MOTOR)], closed=ban),
            ]
        ):
            q = request(self.data, "auto", at("in", 0.9), at("end", 1), reroute=True)
            clear = router(q)
            self.assertIn("steps", clear)
            self.assertEqual(router(dict(q, arrive_by=MONDAY + 120)), clear)

    def test_longer_loop_still_synchronizes_all_lanes_when_the_short_return_closes(self):
        west = [round(A[0] - 0.001, 6), A[1]]
        for delay in (5, 60):
            first = road(
                "in",
                [A, B],
                [
                    lane(MOTOR, turn("end"), turn("back", "uturn")),
                    lane(
                        MOTOR,
                        turn("end", delay_s=delay),
                        turn("back", "uturn", 2),
                        change_left=[[0.4, 1]],
                    ),
                ],
            )
            returning = road(
                "back",
                [B, A],
                [lane(MOTOR, turn("in", "uturn", i, closed=ban), turn("west", lane=i)) for i in (1, 2)],
            )
            roads = [
                first,
                returning,
                road("west", [A, west], [lane(MOTOR, turn("east", "uturn", i)) for i in (1, 2)]),
                road("east", [west, A], [lane(MOTOR, turn("in", lane=i)) for i in (1, 2)]),
                road("end", [B, C], [lane(MOTOR)]),
            ]
            for router in self.routers(roads):
                q = request(self.data, "auto", at("in", 0.9), at("end", 1), reroute=True)
                for start, expected in [
                    (MONDAY, ["in", "back", "west", "east", "in", "end"]),
                    (MONDAY - 300, ["in", "back", "in", "end"]),
                ]:
                    reply = router(dict(q, departure=start))
                    self.assertEqual([s["road"] for s in reply.get("steps", [])], expected, reply)
                    self.assertLess(reply["time_ms"], 60000)
                    self.assertEqual(len(reply["steps"][0]["lane_options"]), 2)

    def test_closing_an_entry_lane_after_leaving_cannot_justify_a_waiting_loop(self):
        later = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=500)]
        for gates in ({}, {"closed": later}):
            first = road(
                "in",
                [A, B],
                [
                    lane(MOTOR, turn("back", "uturn"), change_right=[[0, 1]], **gates),
                    lane(MOTOR, turn("side", closed=ban)),
                ],
            )
            returning = road("back", [B, A], [lane(MOTOR, turn("in", "uturn", 2, delay_s=60))])
            for router in self.routers([first, returning, road("side", [B, C], [lane(MOTOR)])]):
                for options in ({}, {"arrive_by": MONDAY + 300}):
                    q = request(self.data, "auto", at("in", 0, 1), at("side", 1), **options)
                    self.assertEqual(router(q), {"error": "no_route"})

    def test_entering_the_same_junction_from_another_street_cannot_wait_out_a_ban(self):
        north = [B[0], B[1] + 0.001]
        south, corner = [B[0], B[1] - 0.001], [C[0], C[1] - 0.001]
        out = road("out", [B, north], [lane(MOTOR)], closed=ban)
        around = [
            road("a", [B, C], [lane(MOTOR, turn("b", "right", delay_s=60))]),
            road("b", [C, corner], [lane(MOTOR, turn("c", "right"))]),
            road("c", [corner, south], [lane(MOTOR, turn("d", "right"))]),
            road("d", [south, B], [lane(MOTOR, turn("out"))]),
        ]
        reverse = [
            road("a", [B, C], [lane(MOTOR, turn("back", "uturn", delay_s=60))]),
            road("back", [C, B], [lane(MOTOR, turn("out", "right"))]),
        ]
        first = road("in", [A, B], [lane(MOTOR, turn("a"), turn("out", "left"))])
        for detour in (around, reverse):
            for router in self.routers([first, *detour, out]):
                start, end = at("in", 0, 1), at("out", 1)
                q = request(self.data, "auto", start, end, reroute=True)
                self.assertEqual(router(q), {"error": "no_route"})
                block = [dict(road="in", lane=1, to="out", to_lane=1)]
                route = router(dict(q, blocked=block))
                required = ["in", *(r["id"] for r in detour), "out"]
                self.assertEqual([s["road"] for s in route["steps"]], required)
                via = router(request(self.data, "auto", start, at("a", 0.5), end))
                self.assertEqual([s["road"] for s in via["steps"]], ["in", "a", *required[1:]])

            restricted = road("in", [A, B], [lane(MOTOR, turn("a"), turn("out", "left", closed=ban))])
            for router in self.routers([restricted, *detour, out]):
                q = request(self.data, "auto", at("in", 0, 1), at("out", 1), reroute=True)
                self.assertEqual([s["road"] for s in router(q)["steps"]], required)

    def test_appointment_on_a_cycle_resets_visited_lanes_at_the_waypoint(self):
        # Nodes form a three-by-three grid. Each allowed movement has its own signal delay.
        links = {
            0: (0, 3, 36, []),
            1: (0, 1, 36, [(2, "right", 0), (3, "through", 0)]),
            2: (1, 4, 8, [(11, "right", 60)]),
            3: (1, 2, 36, [(5, "right", 0)]),
            4: (1, 0, 18, [(0, "left", 0)]),
            5: (2, 5, 8, [(13, "right", 0)]),
            6: (3, 6, 8, [(14, "left", 0)]),
            8: (3, 0, 18, [(1, "right", 0)]),
            9: (4, 7, 18, [(17, "uturn", 29), (18, "right", 7)]),
            10: (4, 1, 18, [(4, "left", 60)]),
            11: (4, 3, 36, [(6, "left", 7)]),
            13: (5, 4, 8, [(9, "left", 29), (11, "through", 0)]),
            14: (6, 7, 36, [(16, "through", 0), (17, "left", 0), (18, "uturn", 0)]),
            15: (6, 3, 36, [(8, "through", 7)]),
            16: (7, 8, 8, [(19, "left", 0)]),
            17: (7, 4, 18, [(9, "uturn", 0), (10, "through", 0), (11, "left", 0)]),
            18: (7, 6, 18, [(14, "uturn", 0), (15, "right", 29)]),
            19: (8, 5, 18, [(13, "left", 29)]),
        }
        points = [[round(44.74 + i // 3 / 1000, 6), round(41.73 + i % 3 / 1000, 6)] for i in range(9)]
        roads = []
        for index, (a, b, speed, exits) in links.items():
            moves = [turn(str(dest), kind, delay_s=delay) for dest, kind, delay in exits]
            roads.append(
                road(str(index), [points[a], points[b]], [lane(MOTOR, *moves)], speed_kph=speed)
            )
        roads[0]["lanes"][0]["closed"] = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=500)]
        for router in self.routers(roads):
            q = request(
                self.data,
                "auto",
                at("1", 0.5),
                at("8", 0.5),
                at("0", 0.25),
                reroute=True,
                departure=MONDAY + 240,
            )
            # Both visits to the junction could take the required exit immediately.
            self.assertEqual(router(q), {"error": "no_route"})
            q["blocked"] = [dict(road="14", lane=1, to=target, to_lane=1) for target in ("17", "18")]
            r = router(q)
            self.assertEqual(r.get("time_ms"), 963714)
            via = [1, 2, 11, 6, 14, 16, 19, 13, 9]
            expected = [*via, 18, 15, 8, 8, *via, 17, 10, 4, 0]
            self.assertEqual([int(step["road"]) for step in r["steps"]], expected)
            self.assertEqual(router(dict(q, arrive_by=MONDAY + 1203)), {"error": "no_route"})

    def test_clock_cannot_keep_circling_a_two_lane_road_until_the_next_window(self):
        direct = turn("side", delay_s=20)
        later = turn("side", delay_s=60, closed=ban)
        loop = turn("back", "uturn", delay_s=60)
        first = road("in", [A, B], [lane(MOTOR, direct, loop), lane(MOTOR, later, loop)])
        shut = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=500)]
        side = road("side", [B, C], [lane(MOTOR, speed_kph=10, closed=shut)])
        behind = [round(A[0] - 0.001, 6), A[1]]
        back_split = road("back", [B, A], [lane(MOTOR, turn("in", "uturn"), turn("west"))])
        west = road("west", [A, behind], [lane(MOTOR, turn("east", "uturn"))])
        east = road("east", [behind, A], [lane(MOTOR, turn("in"), turn("west", "uturn", delay_s=20))])
        for router in self.routers([first, back_split, west, east, side]):
            q = request(self.data, "auto", at("in"), at("side", 1), reroute=True)
            for settings in ({}, {"arrive_by": MONDAY + 100000}):
                self.assertEqual(router(dict(q, **settings)), {"error": "lane_required"})
            known = request(self.data, "auto", at("in", 0, 1), at("side", 1), reroute=True)
            self.assertEqual([s["road"] for s in router(known)["steps"]], ["in", "side"])

    def test_via_can_reach_a_lane_without_any_incoming_turn(self):
        first = road("in", [A, B], [lane(MOTOR, turn("wide"))])
        split = road(
            "wide", [B, D], [lane(MOTOR, change_right=[[0, 1]]), lane(MOTOR, turn("out", closed=ban))]
        )
        after = road("out", [D, E], [lane(MOTOR)])
        for router in self.routers([first, split, after]):
            q = request(self.data, "auto", at("in"), at("wide", 0.5, 2), at("out", 1))
            self.assertEqual(router(q), {"error": "no_route"})
            self.assertEqual(
                [s["road"] for s in router(dict(q, departure=MONDAY + 60))["steps"]],
                ["in", "wide", "wide", "out"],
            )

    def test_deadline_uses_the_best_crossing_combination(self):
        rng = random.Random(5)
        points = [44.7, 41.75]
        pts = [points]
        for _ in range(24):
            pts.append([round(pts[-1][0] + rng.randint(700, 1600) / 1e6, 6), 41.75])

        def pair(i):
            if i == 22:
                return [turn("end")]
            return [turn(f"quiet{i}"), turn(f"fast{i}")]

        def section(key, i, speed, **kw):
            return road(key, pts[i : i + 2], [lane(["pedestrian"], *pair(i))], speed_kph=speed, **kw)

        roads = [section("in", 0, 5), road("end", pts[23:], [lane(["pedestrian"])])]
        for i in range(22):
            roads.extend(
                [section(f"quiet{i}", i + 1, 4), section(f"fast{i}", i + 1, 5, flags=["uncontrolled"])]
            )
        for router in self.routers(roads):
            q = request(self.data, "pedestrian", at("in"), at("end", 1))
            slow = router(q)["time_ms"]
            savings = []
            for i in range(22):
                once = router(dict(q, blocked=[dict(road=f"quiet{i}")]))
                savings.append(slow - once["time_ms"])
            seconds = (2 * slow - sum(savings)) // 2000
            # Every fast branch costs the same risk premium. For k crossings choose the k longest.
            choices = [(slow - sum(sorted(savings, reverse=True)[:k]), k) for k in range(23)]
            best = min(
                (elapsed + k * 30000, elapsed) for elapsed, k in choices if elapsed <= seconds * 1000
            )
            result = router(dict(q, arrive_by=MONDAY + seconds))
            self.assertEqual((result.get("weight_ms"), result.get("time_ms")), best)
            self.assertLess(router.stats["settled"], 10000)


if __name__ == "__main__":
    EXE = Path(sys.argv.pop(1)).resolve()
    unittest.main()
