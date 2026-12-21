"""Adversarial street topology and time-dependent routing checks."""

import json
import random
import sys
import tempfile
import unittest
from pathlib import Path

from dense import district
from common import MONDAY, MOTOR, TRUCK, Engine, at, lane, request, road, survey, turn

A, B, C, D = [[44.78 + i / 1000, 41.75] for i in range(4)]
SOUTH = [B[0], B[1] - 0.001]


def fix(lon, lat=41.75, **kw):
    return dict(lon=lon, lat=lat, **kw)


class Network(unittest.TestCase):
    def start(self, roads, *options):
        path = Path(self.enterContext(tempfile.TemporaryDirectory())) / "graph.json"
        self.data = survey(roads)
        path.write_text(json.dumps(self.data))
        self.engine = self.enterContext(Engine(EXE, path, *options))

    def ask(self, mode, *locations, result=None, **options):
        reply = self.engine(request(self.data, mode, *locations, **options))
        if isinstance(result, str):
            self.assertEqual(reply, {"error": result})
        else:
            self.assertIn("steps", reply)
            if result is not None:
                self.assertEqual([s["road"] for s in reply["steps"]], result)
        return reply

    def test_dense_snap_cell_still_checks_the_last_plausible_road(self):
        side = [
            road(
                f"survey{i}",
                [
                    [round(44.781 + (j % 150 - 75) / 1e6, 6), round(41.75017 + (i + j // 150) / 1e6, 6)]
                    for j in range(18000)
                ],
                [lane(MOTOR)],
            )
            for i in range(3)
        ]
        main = road("main", [A, C], [lane(MOTOR)])
        self.start([*side, main])
        self.ask("auto", fix(*B, accuracy=1), at("main", 1), result=["main"])
        parallel = road("parallel", [[x, y + 0.00001] for x, y in [A, C]], [lane(MOTOR)])
        self.start([main, *side, parallel])
        self.ask("auto", fix(*B, accuracy=1), at("main", 1), result="ambiguous_location")

    def test_change_deadline_never_spans_a_solid_line(self):
        self.start(
            [
                road(
                    "in",
                    [A, D],
                    [lane(MOTOR, change_right=[[0.05, 0.25], [0.65, 0.92]]), lane(MOTOR)],
                )
            ]
        )
        for mode in ["auto", "bus", "truck", "taxi", "moped", "motorcycle"]:
            for offset, lo, hi in [(0, 0.05, 0.25), (0.2, 0.65, 0.92)]:
                r = self.ask(mode, at("in", offset, 1), at("in", 1, 2), reroute=True)
                step = r["steps"][0]
                length = step["distance_m"] / (1 - offset)
                (change,) = step["changes"]
                duration = change["by_m"] - change["after_m"]
                self.assertGreaterEqual(change["after_m"], (lo - offset) * length - 0.001)
                self.assertGreaterEqual(change["latest_start_m"], change["after_m"])
                self.assertAlmostEqual(
                    change["latest_start_m"] + duration, (hi - offset) * length, delta=0.002
                )

    def test_closures_do_not_measure_a_drivers_lane(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=500)]
        self.start(
            [
                road(
                    "in",
                    [A, B],
                    [lane(MOTOR, turn("straight"), closed=ban), lane(MOTOR, turn("side", "right"))],
                ),
                road("straight", [B, C], [lane(MOTOR)]),
                road("side", [B, SOUTH], [lane(MOTOR)]),
            ]
        )
        dest = at("side", 1)
        for mode, blocked in [("auto", []), ("taxi", [dict(road="in", lane=1)])]:
            self.ask(mode, at("in"), dest, blocked=blocked, reroute=True, result="lane_required")
            self.ask(mode, at("in", 0, 1), dest, blocked=blocked, reroute=True, result="no_route")
            self.ask(mode, at("in", 0, 2), dest, blocked=blocked, reroute=True)

    def test_parallel_lanes_without_weaving_do_not_require_a_lane_fix(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=500)]
        corridor = [
            road("first", [A, B], [lane(MOTOR, turn("second", lane=i)) for i in (1, 2)]),
            road(
                "second",
                [B, C],
                [
                    lane(MOTOR, turn("last")),
                    lane(MOTOR, turn("last", closed=ban)),
                ],
            ),
            road("last", [C, D], [lane(MOTOR)]),
        ]
        self.start(corridor, "--prepare")
        start = at("first", 0.96)
        end = at("last", 1)
        for options in ({}, {"blocked": [dict(road="second", lane=1)]}):
            self.ask(
                "auto",
                start,
                end,
                reroute=True,
                result="lane_required" if not options else "no_route",
                **options,
            )
        for output in ("detail", "navigation"):
            r = self.ask("taxi", start, end, reroute=True, format=output)
            first, second, last = r["steps"]
            for s in (first, second):
                self.assertIsNone(s["entry_lane"])
                self.assertIsNone(s["exit_lane"])
                self.assertEqual([v["active"] for v in s["lanes"]], [True, True])
                self.assertEqual([v["changes"] for v in s["lane_options"]], [[], []])
                self.assertEqual([v["exit_lane"] for v in s["lane_options"]], [1, 2])
            self.assertIsNone(first["next_lane"])
            self.assertEqual([v["next_lane"] for v in first["lane_options"]], [1, 2])
            self.assertEqual(second["next_lane"], 1)
            self.assertEqual(last["entry_lane"], 1)
        self.ask("taxi", start, at("second", 0.5, 1), reroute=True, result="lane_required")
        self.ask("taxi", start, at("second", 0.5), end, reroute=True)
        self.ask(
            "taxi",
            start,
            end,
            reroute=True,
            blocked=[dict(road="first", lane=2)],
            result="lane_required",
        )
        corridor[0]["lanes"][1]["to"][0]["sign"] = dict(ka="განშტოება", en="Branch", bearing=90)
        self.start(corridor)
        self.ask("taxi", start, end, reroute=True, result="lane_required")

    def test_roundabout_keeps_lane_until_second_signed_exit(self):
        north = [C[0], C[1] + 0.001]
        outlet = [C[0] + 0.001, north[1]]
        second = dict(ka="უნივერსიტეტი", en="University", bearing=90)
        first = turn("first", "exit_roundabout")
        stay = "stay_roundabout"
        self.start(
            [
                road(
                    "approach",
                    [A, B],
                    [lane(MOTOR, turn("arc-a", "enter_roundabout", i)) for i in (1, 2)],
                ),
                road(
                    "arc-a",
                    [B, C],
                    [
                        lane(MOTOR, turn("arc-b", stay, 1)),
                        lane(MOTOR, turn("arc-b", stay, 2), first),
                    ],
                    type="roundabout",
                ),
                road(
                    "arc-b",
                    [C, north],
                    [
                        lane(MOTOR, turn("back", stay, 1)),
                        lane(MOTOR, turn("second", "exit_roundabout", sign=second)),
                    ],
                    type="roundabout",
                ),
                road("back", [north, B], [lane(MOTOR)], type="roundabout"),
                road("first", [C, D], [lane(MOTOR)]),
                road("second", [north, outlet], [lane(MOTOR)]),
            ],
            "--prepare",
        )
        end = at("second", 1)
        for output in ("navigation", "detail"):
            r = self.ask("auto", at("approach", 0, 2), end, format=output, language="en")
            entry, circle, leave, arrived = r["steps"]
            self.assertEqual(entry["turn"], "enter_roundabout")
            self.assertEqual(entry["exit_number"], 2)
            self.assertIn("2", entry["instruction"])
            self.assertEqual(circle["next_lane"], 2)
            self.assertEqual(leave["exit_number"], 2)
            self.assertEqual(leave["sign"], second)
            self.assertEqual(arrived["turn"], "arrive")
        self.ask("auto", at("approach", 0.9, 1), end, reroute=True, result="no_route")
        inside = self.ask("auto", at("arc-a", 0.5, 2), end, reroute=True)
        self.assertNotIn("exit_number", inside["steps"][1])
        self.assertEqual(self.ask("auto", at("approach"), at("first", 1))["steps"][0]["exit_number"], 1)

    def test_nearby_stop_cannot_turn_into_a_trip_around_the_block(self):
        roads = [
            road(
                "in",
                [A, C],
                [
                    lane(MOTOR, turn("next"), change_right=[[0, 1]]),
                    lane(MOTOR, turn("next", lane=2), turn("back", "uturn")),
                ],
            ),
            road("back", [C, A], [lane(MOTOR, turn("in", "uturn"))]),
            road("next", [C, D], [lane(MOTOR), lane(MOTOR)]),
        ]
        for options in [(), ("--prepare",)]:
            self.start(roads, *options)
            for reroute in [True, False]:
                for start in (at("in", 0.3), fix(44.78060, heading=90, heading_accuracy=5)):
                    trip = self.ask("auto", start, at("in", 0.45), reroute=reroute, result=["in"])
                    self.assertLess(trip["time_ms"], 2300)
                    self.assertEqual([v["changes"] for v in trip["steps"][0]["lane_options"]], [[], []])
                    stopped = self.ask(
                        "auto",
                        start,
                        at("in", 0.45),
                        at("next", 0.5),
                        reroute=reroute,
                        result=["in", "in", "next"],
                    )
                    self.assertEqual(stopped["steps"][0]["turn"], "stop")
                    self.assertEqual(
                        stopped["steps"][0]["lane_options"], trip["steps"][0]["lane_options"]
                    )

    def test_prepared_unknown_origin_reuses_only_the_common_suffix(self):
        exit_point = [D[0], D[1] - 0.001]
        roads = [
            road("a", [A, B], [lane(MOTOR, turn("b", lane=i)) for i in [1, 2]]),
            road(
                "b",
                [B, C],
                [
                    lane(MOTOR, turn("c", lane=1), change_right=[[0, 1]]),
                    lane(MOTOR, turn("c", lane=2)),
                ],
            ),
            road("c", [C, D], [lane(MOTOR), lane(MOTOR, turn("side", "right"))]),
            road("side", [D, exit_point], [lane(MOTOR)]),
        ]
        self.start(roads, "--prepare-once", "--stats")
        for offset in [0.9, 0.95, 0.96]:
            result = self.ask(
                "auto", at("a", offset), at("side", 1), reroute=True, result=["a", "b", "c", "side"]
            )
            self.assertTrue(self.engine.stats["indexed"])
            options = result["steps"][1]["lane_options"]
            self.assertEqual([v["exit_lane"] for v in options], [2, 2])
            self.assertEqual([len(v["changes"]) for v in options], [1, 0])
        self.assertTrue(self.engine.stats["reused"])
        blocked = [dict(road="b", lane=1)]
        self.ask(
            "auto",
            at("a", 0.95),
            at("side", 1),
            reroute=True,
            blocked=blocked,
            result="lane_required",
        )
        self.ask("auto", at("a", 0.96), at("side", 1), reroute=True, result=["a", "b", "c", "side"])

    def test_a_warm_index_does_not_postpone_a_tied_lane_change(self):
        segments = []
        for i in range(8):
            ends = [[44.78 + j * 0.001, 41.75] for j in (i, i + 1)]
            links = [] if i == 7 else [turn(str(i + 1))]
            other = [] if i == 7 else [turn(str(i + 1), lane=2)]
            segments.append(
                road(str(i), ends, [lane(MOTOR, *links), lane(MOTOR, *other, change_left=[[0, 0.9]])])
            )
        self.start(segments)
        start, end = at("0", 0.9), at("7", 1, 1)
        ordinary = self.ask("auto", start, end, reroute=True, format="navigation")
        self.start(segments, "--prepare-once", "--stats")
        for _ in range(4):
            self.assertEqual(self.ask("auto", start, end, reroute=True, format="navigation"), ordinary)
        self.assertTrue(self.engine.stats["reused"])
        self.assertEqual(ordinary["steps"][1]["exit_lane"], 1)
        self.assertEqual(ordinary["steps"][1]["lane_options"][1]["changes"][0]["lane"], 1)

    def test_equal_weight_change_is_settled_early_for_either_target_lane(self):
        segments = []
        for i in range(90):
            ends = [[44.78 + j * 0.001, 41.75] for j in (i, i + 1)]
            links = [[turn(str(i + 1), lane=k)] if i < 89 else [] for k in (1, 2)]
            segments.append(
                road(
                    str(i),
                    ends,
                    [
                        lane(MOTOR, *links[0], change_right=[[0, 1]]),
                        lane(MOTOR, *links[1], change_left=[[0, 1]]),
                    ],
                )
            )
        for target in (1, 2):
            start, end = at("0", 0.85), at("89", 1, target)
            self.start(segments)
            expected = self.ask("auto", start, end, reroute=True)
            self.assertEqual(expected["steps"][1]["exit_lane"], target)
            self.assertNotIn("lane_options", expected["steps"][2])
            self.start(segments, "--prepare-once", "--stats")
            for run in range(6):
                self.assertEqual(self.ask("auto", start, end, reroute=True), expected)
                if run == 0:
                    self.assertLess(self.engine.stats["settled"], 2 * len(segments))
            self.assertTrue(self.engine.stats["reused"])
            self.assertLess(self.engine.stats["settled"], 12)

    def test_known_destination_limits_work_on_a_long_ambiguous_corridor(self):
        roads = []
        for i in range(100):
            a, b = [[44.78 + j * 0.001, 41.75] for j in (i, i + 1)]
            options = [turn("exit", "right")] if i == 1 else []
            roads.append(
                road(
                    str(i),
                    [a, b],
                    [
                        lane(MOTOR, *([turn(str(i + 1))] if i < 99 else []), change_right=[[0, 1]]),
                        lane(
                            MOTOR,
                            *([turn(str(i + 1), lane=2)] if i < 99 else []),
                            *options,
                            change_left=[[0, 1]],
                        ),
                    ],
                )
            )
        roads.append(road("exit", [C, [C[0], 41.749]], [lane(MOTOR)]))
        self.start(roads, "--prepare-once", "--stats")
        expected = None
        for _ in range(4):
            r = self.ask("auto", at("0", 0.9), at("exit", 0.9), result=["0", "1", "exit"], reroute=True)
            if expected is None:
                expected = r
            self.assertEqual(r, expected)
        self.assertTrue(self.engine.stats["reused"])
        self.assertLess(self.engine.stats["settled"], len(roads) // 3)

    def test_all_possible_lanes_participate_in_the_gps_fork_check(self):
        for branching in (1, 2):
            channels = []
            for i in (1, 2):
                option = [turn("side", "right")] if i == branching else []
                channels.append(lane(MOTOR, turn("b", lane=i), *option))
            self.start(
                [
                    road("a", [A, B], channels),
                    road("b", [B, C], [lane(MOTOR, turn("c")), lane(MOTOR, turn("c"))]),
                    road("c", [C, D], [lane(MOTOR)]),
                    road("side", [B, SOUTH], [lane(MOTOR)]),
                ]
            )
            start = fix(B[0] - 0.00006, heading=90, heading_accuracy=5, accuracy=10)
            for fmt in ("detail", "navigation"):
                for origin in (start, dict(start, lane=branching)):
                    self.ask(
                        "auto",
                        origin,
                        at("c", 1),
                        format=fmt,
                        reroute=True,
                        result="ambiguous_location",
                    )
                self.ask("auto", dict(start, lane=3 - branching), at("c", 1), format=fmt, reroute=True)

    def test_missed_change_needs_a_loop_even_with_a_calendar(self):
        closed = [dict(modes=["auto"], days=[1], from_minute=0, to_minute=1440)]
        for args in [(), ("--prepare",)]:
            self.start(
                [
                    road(
                        "x",
                        [A, C],
                        [
                            lane(
                                MOTOR,
                                turn("side", closed=closed),
                                turn("loop", "uturn"),
                                change_right=[[0, 0.25]],
                            ),
                            lane(MOTOR, turn("side")),
                        ],
                    ),
                    road("loop", [C, A], [lane(MOTOR, turn("x", "uturn"))]),
                    road("side", [C, D], [lane(MOTOR)]),
                ],
                *args,
            )
            end = at("side", 1)
            self.ask("auto", at("x", 0, 1), end, result=["x", "side"])
            for origin in [
                at("x", 0.3, 1),
                fix(A[0] + 0.00003, heading=90, heading_accuracy=4, accuracy=10, lane=1),
            ]:
                for block in [[], [dict(road="x", lane=1, to="side", to_lane=1)]]:
                    self.ask(
                        "auto",
                        origin,
                        end,
                        result=["x", "loop", "x", "side"],
                        reroute=True,
                        blocked=block,
                    )

    def test_waiting_loops_do_not_become_legal_by_switching_parallel_lanes(self):
        closed = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=481)]
        for args in [(), ("--prepare",)]:
            for gate in ("turn", "road"):
                for switch in [False, True]:
                    with self.subTest(args=args, gate=gate, switch=switch):
                        self.start(
                            [
                                road(
                                    "x",
                                    [A, B],
                                    [
                                        lane(
                                            MOTOR,
                                            turn(
                                                "y",
                                                lane=i,
                                                **(dict(closed=closed) if gate == "turn" else {}),
                                            ),
                                            turn("loop", "uturn", i, delay_s=60),
                                        )
                                        for i in (1, 2)
                                    ],
                                ),
                                road(
                                    "loop",
                                    [B, A],
                                    [
                                        lane(MOTOR, turn("x", "uturn", 3 - i if switch else i))
                                        for i in (1, 2)
                                    ],
                                ),
                                road(
                                    "y",
                                    [B, C],
                                    [lane(MOTOR), lane(MOTOR)],
                                    **(dict(closed=closed) if gate == "road" else {}),
                                ),
                            ],
                            *args,
                        )
                        for i in (1, 2, None):
                            start, end = at("x", 0.3, i), at("y", 1)
                            self.ask("auto", start, end, result="no_route", reroute=True)
                            self.ask(
                                "auto",
                                start,
                                end,
                                departure=MONDAY + 60,
                                result=["x", "y"],
                                reroute=True,
                            )

    def test_unusable_moves_do_not_hide_a_parallel_route(self):
        for args in [(), ("--prepare",)]:
            for restriction in ["mode", "blocked"]:
                with self.subTest(args=args, restriction=restriction):
                    extra = turn("b", lane=2, access=["bus"] if restriction == "mode" else MOTOR)
                    blocked = (
                        [dict(road="a", lane=1, to="b", to_lane=2)] if restriction == "blocked" else []
                    )
                    self.start(
                        [
                            road(
                                "a",
                                [A, B],
                                [lane(MOTOR, turn("b"), extra), lane(MOTOR, turn("b", lane=2))],
                            ),
                            road("b", [B, C], [lane(MOTOR, turn("c")), lane(MOTOR, turn("c"))]),
                            road("c", [C, D], [lane(MOTOR)]),
                        ],
                        *args,
                    )
                    for i in (1, 2, None):
                        self.ask(
                            "auto",
                            at("a", 0.95, i),
                            at("c", 1),
                            blocked=blocked,
                            result=["a", "b", "c"],
                            reroute=True,
                        )
                    self.ask("bus", at("a", 0.95), at("c", 1), result="lane_required", reroute=True)

    def test_parallel_district_nearby_goal_stops_a_cold_prefix_search(self):
        roads = []
        for i in range(100):
            steps = []
            for j in (1, 2):
                choices = [turn(str(i + 1), lane=j)] if i < 99 else []
                steps.append(lane(MOTOR, *choices))
            roads.append(road(str(i), [[round(44.7 + t * 0.001, 6), 41.75] for t in (i, i + 1)], steps))
        self.start(roads, "--prepare-once", "--stats")
        self.ask("auto", at("0", 0.2), at("0", 0.6), result=["0"], reroute=True)
        self.assertTrue(self.engine.stats["indexed"])
        self.assertLess(self.engine.stats["settled"], 5)

    def test_calendar_repair_merges_equivalent_paths_after_a_loop(self):
        # A cheap lap opens a closed bridge but violates the no-wait rule.
        # There are over two million equivalent paths through the detour.
        closed = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=481)]
        for args in [(), ("--prepare",)]:
            for via_bridge in (True, False):
                with self.subTest(args=args, via_bridge=via_bridge):

                    def at_x(i):
                        return [round(B[0] + i * 0.001, 6), B[1]]

                    end = at_x(22)
                    onward = [round(end[0] + 0.001, 6), B[1]]
                    last = [round(end[0] + 0.002, 6), B[1]]
                    choices = [
                        turn("shortcut"),
                        turn("loop", "uturn", delay_s=60),
                        turn("0.0"),
                        turn("0.1"),
                    ]
                    roads = [
                        road("x", [A, B], [lane(MOTOR, *choices)]),
                        road("loop", [B, A], [lane(MOTOR, turn("x", "uturn"))]),
                        road("shortcut", [B, end], [lane(MOTOR, turn("bridge"))], speed_kph=130),
                        road("bridge", [end, onward], [lane(MOTOR, turn("goal"))], closed=closed),
                        road("goal", [onward, last], [lane(MOTOR)]),
                    ]
                    if not via_bridge:
                        roads.append(road("open", [end, onward], [lane(MOTOR, turn("goal"))]))
                    for i in range(22):
                        turns = (
                            [turn(f"{i + 1}.{k}") for k in (0, 1)]
                            if i < 21
                            else [turn("bridge" if via_bridge else "open")]
                        )
                        for j in (0, 1):
                            roads.append(
                                road(
                                    f"{i}.{j}",
                                    [at_x(i), at_x(i + 1)],
                                    [lane(MOTOR, *turns)],
                                    speed_kph=30,
                                )
                            )
                    self.start(roads, *args, "--stats")
                    result = self.ask("auto", at("x", 0.3, 1), at("goal", 1), reroute=True)
                    ids = [s["road"] for s in result["steps"]]
                    self.assertNotIn("loop", ids)
                    self.assertEqual(len(ids), 25)
                    self.assertLess(self.engine.stats["settled"], 1500)

    def test_loop_to_change_lanes_is_possible_after_an_uncertain_prefix(self):
        e, f = [D[0] + 0.001, D[1]], [D[0] + 0.002, D[1]]
        closing = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=720)]
        for options in [(), ("--prepare",)]:
            self.start(
                [
                    road("a", [A, B], [lane(MOTOR, turn("x", lane=i)) for i in (1, 2)]),
                    road(
                        "x",
                        [B, C],
                        [
                            lane(MOTOR, turn("side"), turn("loop", "uturn")),
                            lane(MOTOR, turn("loop", "uturn")),
                        ],
                    ),
                    road("loop", [C, B], [lane(MOTOR, turn("x", "uturn"))]),
                    road("side", [C, D], [lane(MOTOR, turn("fast"), turn("slow", delay_s=20))]),
                    road("fast", [D, e], [lane(MOTOR, turn("out"))], closed=closing),
                    road("slow", [D, e], [lane(MOTOR, turn("out"))]),
                    road("out", [e, f], [lane(MOTOR)]),
                ],
                *options,
            )
            self.ask(
                "auto",
                at("a", 0.3),
                at("out", 1),
                reroute=True,
                departure=MONDAY + 40,
                result=["a", "x", "loop", "x", "side", "slow", "out"],
            )

    def test_a_parallel_turn_cannot_be_delayed_by_taking_a_lap(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=481)]
        exits = [turn("side", closed=ban), turn("loop", "uturn", delay_s=60)]
        for options in [(), ("--prepare",)]:
            self.start(
                [
                    road(
                        "x",
                        [A, B],
                        [lane(MOTOR, *exits, turn("detour", "right")), lane(MOTOR, *exits)],
                    ),
                    road("loop", [B, A], [lane(MOTOR, turn("x", "uturn"))]),
                    road("side", [B, C], [lane(MOTOR, turn("out"))]),
                    road(
                        "detour",
                        [B, [B[0], B[1] - 0.012], [C[0], C[1] - 0.012], C],
                        [lane(MOTOR, turn("out", "right"))],
                    ),
                    road("out", [C, D], [lane(MOTOR)]),
                ],
                *options,
            )
            for entry in (1, 2, None):
                r = self.ask("auto", at("x", 0.3, entry), at("out", 1), reroute=True)
                self.assertIn("detour", [s["road"] for s in r["steps"]])
                self.assertGreater(r["time_ms"], 200000)

    def test_time_ban_cannot_be_waited_out_by_circling_back_in_another_lane(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=481)]
        self.start(
            [
                road(
                    "approach",
                    [A, B],
                    [
                        lane(MOTOR, turn("side", closed=ban), turn("loop", "uturn", delay_s=60)),
                        lane(MOTOR, turn("side", closed=ban)),
                    ],
                ),
                road("loop", [B, A], [lane(MOTOR, turn("approach", "uturn", 2))]),
                road("side", [B, C], [lane(MOTOR)]),
            ]
        )
        start, end = at("approach", 0, 1), at("side", 1)
        self.ask("auto", start, end, result="no_route")
        self.ask("auto", at("approach", 0.4, 1), end, reroute=True, result="no_route")
        self.ask("auto", start, end, departure=MONDAY + 60, result=["approach", "side"])

    def test_loop_needed_to_reach_a_different_lane_survives_clock_search(self):
        for minute in (481, 720):
            ban = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=minute)]
            roads = [
                road(
                    "approach",
                    [A, B],
                    [lane(MOTOR, turn("loop", "uturn")), lane(MOTOR, turn("side"))],
                ),
                road("loop", [B, A], [lane(MOTOR, turn("approach", "uturn", 2))]),
                road("side", [B, C], [lane(MOTOR, turn("fast"), turn("slow", delay_s=20))]),
                road("fast", [C, D], [lane(MOTOR, turn("out"))], closed=ban),
                road("slow", [C, D], [lane(MOTOR, turn("out"))]),
                road("out", [D, [D[0] + 0.001, D[1]]], [lane(MOTOR)]),
            ]
            for args in [(), ("--prepare",)]:
                self.start(roads, *args)
                expected = ["approach", "loop", "approach", "side", "slow", "out"]
                self.ask("auto", at("approach", 0, 1), at("out", 1), result=expected)

    def test_arrival_limit_preserves_constraints_and_uses_travel_time(self):
        modes = ["hiking", "pedestrian", "bicycle"]
        roads = [
            road("in", [A, B], [lane(modes, turn("quiet", delay_s=15), turn("short"), turn("paid"))]),
            road("quiet", [B, C], [lane(modes, turn("out"))]),
            road("short", [B, C], [lane(modes, turn("out"))], flags=["uncontrolled"]),
            road("paid", [B, C], [lane(modes, turn("out"))], charge="paid"),
            road("out", [C, D], [lane(modes)]),
        ]
        for args in [(), ("--prepare",)]:
            self.start(roads, *args)
            for mode in modes:
                with self.subTest(args=args, mode=mode):
                    a, b = at("in", 0.2), at("out", 0.7)
                    slow = self.ask(mode, a, b, result=["in", "quiet", "out"])
                    quick = self.ask(
                        mode, a, b, blocked=[dict(road="quiet")], result=["in", "short", "out"]
                    )
                    self.assertLess(quick["time_ms"], slow["time_ms"])
                    self.assertGreater(quick["weight_ms"], slow["weight_ms"])
                    limit = MONDAY + (quick["time_ms"] + 999) // 1000
                    self.ask(mode, a, b, arrive_by=limit, reroute=True, result=["in", "short", "out"])
                    self.ask(mode, a, b, arrive_by=limit - 1, reroute=True, result="no_route")
                    self.ask(mode, a, b, arrive_by=limit + 15, result=["in", "quiet", "out"])
                    self.ask(
                        mode, a, b, arrive_by=limit, blocked=[dict(road="short")], result="no_route"
                    )
                    self.ask(mode, a, b, arrive_by=MONDAY - 1, result="invalid_request")

    def test_deadline_is_inclusive_and_bounds_every_possible_lane(self):
        self.start(
            [
                road(
                    "x", [A, B], [lane(MOTOR, turn("y", delay_s=5)), lane(MOTOR, turn("y", delay_s=5))]
                ),
                road("y", [B, C], [lane(MOTOR), lane(MOTOR, speed_kph=20)]),
            ],
            "--prepare-once",
        )
        end = at("y", 0)
        self.ask("taxi", at("x", 1), end, arrive_by=MONDAY + 5, reroute=True, result=["x", "y"])
        self.ask("taxi", at("x", 1), end, arrive_by=MONDAY + 4, reroute=True, result="no_route")
        self.ask("taxi", at("y", 0.1, 1), at("y", 1), arrive_by=MONDAY + 10)
        self.ask("taxi", at("y", 0.1, 2), at("y", 1), arrive_by=MONDAY + 10, result="no_route")
        self.ask("taxi", at("y", 0.1), at("y", 1), arrive_by=MONDAY + 10, result="lane_required")
        self.ask("taxi", at("y", 0.1), at("y", 1), arrive_by=MONDAY + 15)

    def test_sealed_delivery_entrance_cannot_open_inside_arrival_window(self):
        roads = district(14, random.Random(319))["roads"]
        roads[-1]["closed"] = [dict(modes=["auto", "truck"], days=[1], from_minute=480, to_minute=600)]
        origin, end = at("0", 0, 1), at(roads[-1]["id"], 0.8)
        for args in [(), ("--prepare",)]:
            self.start(roads, *args)
            for mode in ["auto", "truck"]:
                self.ask(mode, origin, end, arrive_by=MONDAY + 3600, result="no_route")
                self.ask(mode, origin, end, departure=MONDAY + 7200, arrive_by=MONDAY + 10800)
            self.ask("taxi", origin, end, arrive_by=MONDAY + 3600)

    def test_continuous_bans_across_month_and_day_boundaries(self):
        import datetime

        winter = dict(months=[12, 1, 2])
        every_day = dict(days=list(range(1, 8)), from_minute=0, to_minute=1440)
        monday = dict(days=[1], from_minute=480, to_minute=1200)
        zone = datetime.timezone(datetime.timedelta(hours=4))
        january = int(datetime.datetime(2026, 1, 31, 23, tzinfo=zone).timestamp())
        march = int(datetime.datetime(2026, 3, 1, tzinfo=zone).timestamp())
        for rule, depart in ((winter, january), (monday, MONDAY), (every_day, MONDAY)):
            roads = district(14, random.Random(319))["roads"]
            roads[-1]["closed"] = [dict(modes=["auto"], **rule)]
            self.start(roads, "--prepare")
            origin, goal = at("0", 0, 1), at(roads[-1]["id"], 0.8)
            self.ask("auto", origin, goal, departure=depart, result="no_route")
            self.ask("taxi", origin, goal, departure=depart)
            if rule is winter:
                self.ask("auto", origin, goal, departure=march)

    def test_open_lane_accessed_by_loop_while_other_turn_is_closed(self):
        all_day = [dict(modes=["auto"], days=[1], from_minute=0, to_minute=1440)]
        closing = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=720)]
        e = [D[0] + 0.001, D[1]]
        self.start(
            [
                road(
                    "x",
                    [A, B],
                    [
                        lane(MOTOR, turn("side", closed=all_day), turn("loop", "uturn")),
                        lane(MOTOR, turn("side")),
                    ],
                ),
                road("loop", [B, A], [lane(MOTOR, turn("x", "uturn", 2))]),
                road("side", [B, C], [lane(MOTOR, turn("fast"), turn("slow", delay_s=20))]),
                road("fast", [C, D], [lane(MOTOR, turn("out"))], closed=closing),
                road("slow", [C, D], [lane(MOTOR, turn("out"))]),
                road("out", [D, e], [lane(MOTOR)]),
            ]
        )
        for closed in ([], [dict(road="x", lane=1, to="side", to_lane=1)]):
            self.ask(
                "auto",
                at("x", 0.3, 1),
                at("out", 1),
                reroute=True,
                departure=MONDAY + 40,
                blocked=closed,
                result=["x", "loop", "x", "side", "slow", "out"],
            )

    def test_short_bridge_closure_on_a_city_grid(self):
        def grid(point):
            return round((point[0] - 44.64) / 0.00125), round((point[1] - 41.7) / 0.0011)

        for seed in (1, 2):
            roads = district(14, random.Random(seed))["roads"]
            near = []
            blocked = []
            for r in roads:
                start, end = map(grid, r["shape"])
                if (start, end) == ((3, 2), (4, 2)):
                    origin = at(r["id"], 0, 1)
                if (start, end) == ((9, 2), (10, 2)):
                    goal = at(r["id"], 1)
                if {start[0], end[0]} == {6, 7}:
                    if start[1] == 2:
                        r["closed"] = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=485)]
                        near.append(dict(road=r["id"]))
                    elif start[1] != 10:
                        blocked.append(dict(road=r["id"]))
            for args in [(), ("--prepare",)]:
                self.start(roads, *args)
                detour = self.ask("auto", origin, goal, blocked=blocked + near)
                self.assertEqual(len(detour["steps"]), 23)
                r = self.ask("auto", origin, goal, blocked=blocked)
                self.assertEqual(r["weight_ms"], detour["weight_ms"])
                reopened = self.ask("auto", origin, goal, blocked=blocked, departure=MONDAY + 300)
                self.assertLess(reopened["weight_ms"], r["weight_ms"])

    def test_georgia_coastal_coverage(self):
        self.start([road("sea", [[41.635, 41.651], [41.6366, 41.6509]], [lane(MOTOR)])])
        self.ask("auto", at("sea"), at("sea", 1))

    def test_no_heading_needed_on_a_two_way_seam(self):
        roads = [
            road("e1", [A, B], [lane(MOTOR, turn("e2"))]),
            road("e2", [B, C], [lane(MOTOR)]),
            road("w2", [C, B], [lane(MOTOR, turn("w1"))]),
            road("w1", [B, A], [lane(MOTOR)]),
        ]
        for order in [roads, roads[::-1], roads[1:] + roads[:1]]:
            self.start(order, "--prepare")
            for offset in [-0.00006, 0, 0.00006]:
                start = fix(B[0] + offset, B[1] + 0.000018, accuracy=5)
                self.ask("auto", start, at("e2", 1))
                self.ask("auto", start, at("w1", 1))
                self.ask("auto", at("e1"), start)
                self.ask("auto", start, at("w1", 1), reroute=True, result="ambiguous_location")

    def test_outer_lanes_on_a_shared_centreline(self):
        for width in [2, 3, 4]:
            lanes = [lane(MOTOR) for _ in range(width)]
            east = road("e", [A, C], lanes)
            west = road("w", [C, A], lanes)
            self.start([east, west])
            distance = (width - 0.5) * 3.5
            for direction, dest, side in [(90, "e", -1), (270, "w", 1)]:
                start = fix(
                    B[0],
                    round(B[1] + side * distance / 111195, 6),
                    accuracy=1,
                    heading=direction,
                    heading_accuracy=5,
                    lane=width,
                )
                self.ask("auto", start, at(dest, 1), reroute=True, result=[dest])
                far = dict(start, lat=round(B[1] + side * 30 / 111195, 6))
                self.ask("auto", far, at(dest, 1), reroute=True, result="unsnappable")
            self.start([east])
            self.ask(
                "auto",
                fix(B[0], B[1] - 0.0001, accuracy=1),
                at("e", 1),
                reroute=True,
                result="unsnappable",
            )

    def test_approaches_can_converge_after_a_short_block(self):
        roads = [
            road("a", [A, B], [lane(MOTOR, turn("b", lane=i)) for i in (1, 2)]),
            road(
                "b",
                [B, D],
                [lane(MOTOR, change_right=[[0, 0.9]]), lane(MOTOR, turn("side", "right"))],
            ),
            road("side", [D, [D[0], D[1] - 0.001]], [lane(MOTOR)]),
        ]
        start, end = at("a", 0.7), at("side", 1)
        for settings in [(), ("--prepare",)]:
            self.start(roads, *settings)
            for reroute in [True, False]:
                for style in ["detail", "navigation"]:
                    first, second, third = self.ask("auto", start, end, reroute=reroute, format=style)[
                        "steps"
                    ]
                    self.assertIsNone(first["next_lane"])
                    self.assertIsNone(second["entry_lane"])
                    self.assertEqual([v["exit_lane"] for v in second["lane_options"]], [2, 2])
                    self.assertEqual([len(v["changes"]) for v in second["lane_options"]], [1, 0])
                    self.assertEqual(second["weight_ms"], second["time_ms"] + 1500)
                    self.assertEqual(third["entry_lane"], 1)
            self.ask("auto", start, at("b", 0.1, 2), end, reroute=True, result="lane_required")
            self.ask("auto", start, at("b", 0.8, 2), end, reroute=True)
            self.ask("auto", start, end, blocked=[dict(road="b", lane=1)], result="lane_required")
        roads[1]["lanes"][0]["change_right"] = [[0.2, 0.25]]
        self.start(roads)
        self.ask("auto", start, end, reroute=True, result="lane_required")

    def test_missing_lane_does_not_silently_select_a_long_loop(self):
        east, west, target = "east", "west", "south"
        roads = [
            road(east, [A, C], [lane(MOTOR), lane(MOTOR, turn(target, "right"))]),
            road(west, [C, A], [lane(MOTOR, turn("loop", "left"))]),
            road(
                "loop",
                [A, [A[0], A[1] - 0.015], [C[0] + 0.001, A[1] - 0.015], [C[0] + 0.001, A[1]], C],
                [lane(MOTOR, turn(target, "left"))],
            ),
            road(target, [C, [C[0], C[1] - 0.001]], [lane(MOTOR)]),
        ]
        for settings in [(), ("--prepare",)]:
            self.start(roads, *settings)
            start = fix(C[0] - 0.0002)
            end = at(target, 1)
            self.ask("auto", start, end, result="lane_required")
            self.ask(
                "auto",
                dict(start, heading=90, heading_accuracy=5, lane=2),
                end,
                result=[east, target],
            )
            self.ask(
                "auto",
                dict(start, heading=270, heading_accuracy=5),
                end,
                result=[west, "loop", target],
            )
            self.ask("auto", start, at(west, 0.5), result=[west])

    def test_lane_speeds_use_the_clock_on_the_selected_suffix(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=479, to_minute=480)]
        roads = [
            road(
                "origin",
                [A, C],
                [lane(MOTOR, change_right=[[0, 1]], speed_kph=20), lane(MOTOR, turn("dest"))],
            ),
            road("dest", [C, D], [lane(MOTOR)]),
            road("remote", [[44.79, 41.75], [44.791, 41.75]], [lane(MOTOR)], closed=ban),
        ]
        start, end = at("origin", 0.1), at("dest", 1)
        for settings in [(), ("--prepare",)]:
            self.start(roads, *settings)
            reply = self.ask("auto", start, end, departure=MONDAY - 20)
            self.assertEqual(len(reply["steps"][0]["lane_options"]), 2)
            self.assertGreater(reply["steps"][0]["time_ms"], 20000)
        roads[1]["closed"] = ban
        self.start(roads)
        self.ask("auto", dict(start, lane=1), end, departure=MONDAY - 20)
        self.ask("auto", dict(start, lane=2), end, departure=MONDAY - 20, result="no_route")
        self.ask("auto", start, end, departure=MONDAY - 20, result="lane_required")
        self.ask("auto", start, end, departure=MONDAY)

    def test_cyclic_grid_with_no_open_winter_exit(self):
        for n in [3, 8]:
            roads = district(n, random.Random(319))["roads"]
            goal = roads[-1]
            ban = [dict(modes=["auto"], months=[1])]
            goal["closed"] = ban
            for settings in [(), ("--prepare",)]:
                self.start(roads, *settings)
                start, end = at("0", 0, 1), at(goal["id"], 0.8)
                self.ask("auto", start, end, result="no_route")
                self.ask("auto", start, end, departure=MONDAY + 31 * 86400)
            del goal["closed"]
            # The destination stays open, but every possible incoming movement is closed.
            for r in roads:
                for channel in r["lanes"]:
                    for move in channel["to"]:
                        if move["road"] == goal["id"]:
                            move["closed"] = ban
            self.start(roads)
            self.ask("auto", start, end, result="no_route")
            self.ask("auto", start, end, departure=MONDAY + 31 * 86400)

    def test_two_way_is_one_physical_street(self):
        self.start(
            [
                road("east", [A, B, C], [lane(MOTOR)]),
                road("west", [C, B, A], [lane(MOTOR)]),
            ]
        )
        left, right = fix(44.78025), fix(44.7815)
        self.ask("auto", left, right, result=["east"])
        self.ask("auto", right, left, result=["west"])
        self.ask("auto", left, right, reroute=True, result="ambiguous_location")
        self.ask(
            "auto", dict(left, heading=90, heading_accuracy=8), right, reroute=True, result=["east"]
        )
        self.ask(
            "auto",
            dict(left, heading=270, heading_accuracy=8),
            right,
            reroute=True,
            result="no_route",
        )
        self.ask("auto", at("east"), right, left, result="no_route")

    def test_direction_uncertainty_does_not_imply_lane_certainty(self):
        roads = [
            road("in", [A, C], [lane(MOTOR, turn("left", "left")), lane(MOTOR, turn("straight"))]),
            road("straight", [C, D], [lane(MOTOR)]),
            road("left", [C, [C[0], C[1] + 0.001]], [lane(MOTOR)]),
            road("back", [C, A], [lane(MOTOR, turn("out")), lane(MOTOR)]),
            road("out", [A, [A[0] - 0.001, A[1]]], [lane(MOTOR)]),
        ]
        for args in [(), ("--prepare",)]:
            self.start(roads, *args)
            for heading in [
                {},
                dict(heading=90, heading_accuracy=10),
                dict(heading=90, heading_accuracy=40),
            ]:
                self.ask("auto", fix(44.7818, **heading), at("left", 1), result="lane_required")
            self.ask("auto", fix(44.7802), at("out", 1), result="lane_required")
            self.ask("auto", fix(44.7818), at("back", 1), result=["back"])
            self.ask("auto", fix(44.7818), at("out", 1), result="lane_required")
            known = fix(44.7818, heading=90, heading_accuracy=10, lane=1)
            self.ask("auto", known, at("left", 1), result=["in", "left"])

    def test_position_error_covers_both_carriageways_and_rules_out_far_fixes(self):
        west = [[lon, lat + 0.000108] for lon, lat in [C, A]]
        self.start([road("east", [A, C], [lane(MOTOR)]), road("west", west, [lane(MOTOR)])])
        for margin in [5, 10]:
            self.ask(
                "auto",
                fix(B[0], B[1] + 0.000027, accuracy=margin),
                at("east", 1),
                reroute=True,
                result="ambiguous_location",
            )
        self.ask(
            "auto",
            fix(B[0], B[1] + 0.000027, accuracy=1),
            at("east", 1),
            reroute=True,
            result=["east"],
        )
        self.ask(
            "auto",
            fix(B[0], B[1] - 0.00027, accuracy=0.5),
            at("east", 1),
            reroute=True,
            result="unsnappable",
        )

    def test_heading_uncertainty_does_not_choose_a_flyover(self):
        fly = [[A[0], A[1] + 0.00013], [C[0], C[1] - 0.00013]]
        self.start([road("surface", [A, C], [lane(MOTOR)]), road("bridge", fly, [lane(MOTOR)], level=1)])
        p = fix(B[0], heading=90, heading_accuracy=25, accuracy=1)
        self.ask("auto", p, at("surface", 1), reroute=True, result="ambiguous_location")
        self.ask("auto", dict(p, level=0), at("surface", 1), reroute=True, result=["surface"])

    def test_nearest_centreline_is_not_unique_within_a_wide_junction(self):
        approach = [lane(MOTOR) for _ in range(4)]
        roads = [
            road("east", [A, C], approach),
            road("west", [C, A], approach),
            road("cross", [[C[0], C[1] - 0.001], C], [lane(MOTOR)]),
        ]
        for order in (roads, roads[::-1]):
            self.start(order)
            # The outer driver is on the eastbound road about three metres
            # before its end. The cross street axis is closer by nine metres.
            p = fix(C[0] - 0.000036, C[1] - 0.00011, accuracy=1)
            self.ask("auto", p, at("cross", 1), result="ambiguous_location")
            self.ask("auto", dict(p, heading=90, heading_accuracy=5), at("east", 1), result=["east"])
            self.ask("auto", dict(p, heading=0, heading_accuracy=5), at("cross", 1), result=["cross"])

    def test_lane_width_does_not_extend_past_a_dead_end(self):
        # Disconnected sections lie on the same axis.
        approach = [lane(MOTOR) for _ in range(4)]
        roads = [
            road("east", [A, B], approach),
            road("west", [B, A], approach),
            road("service", [[B[0] + 0.00008, B[1]], C], [lane(MOTOR)]),
        ]
        for order in (roads, roads[::-1]):
            self.start(order)
            p = fix(B[0] + 0.00010, accuracy=1)
            self.ask("auto", p, at("service", 1), result=["service"])

    def test_a_fix_just_after_a_fork_does_not_skip_an_unresolved_decision(self):
        p = fix(B[0] + 0.00002, accuracy=5, heading=90, heading_accuracy=5)
        end = at("out", 1)
        for branch in (True, False):
            moves = [turn("out")]
            if branch:
                moves.append(turn("side", "right"))
            roads = [
                road("in", [A, B], [lane(MOTOR, *moves)]),
                road("out", [B, C], [lane(MOTOR)]),
                road("side", [B, SOUTH], [lane(MOTOR)]),
            ]
            for order in (roads, roads[::-1]):
                self.start(order)
                self.ask(
                    "auto", p, end, reroute=True, result="ambiguous_location" if branch else ["out"]
                )
                self.ask("auto", dict(p, accuracy=1), end, reroute=True, result=["out"])
                self.ask(
                    "auto",
                    p,
                    end,
                    reroute=True,
                    blocked=[dict(road="in")],
                    result="ambiguous_location",
                )

    def test_heading_cannot_separate_parallel_roads_with_unknown_widths(self):
        parallel = [[lon, lat - 0.000126] for lon, lat in [A, C]]
        self.start(
            [
                road("arterial", [A, C], [lane(MOTOR)] * 3),
                road("back", [C, A], [lane(MOTOR)]),
                road("frontage", parallel, [lane(MOTOR)]),
            ]
        )
        p = fix(B[0], B[1] - 0.00008, accuracy=0.8, heading=90, heading_accuracy=5)
        self.ask("auto", p, at("frontage", 1), result="ambiguous_location")

    def test_bend_covers_its_outer_lane_up_to_the_mitred_corner(self):
        def point(x, y):
            return [round(B[0] + x / 82960, 6), round(B[1] + y / 111195, 6)]

        for sign in (1, -1):
            offsets = [0, 350, 700] if sign == 1 else [-700, -350, 0]
            roads = [
                road(
                    "main",
                    [point(-100, 0), B, point(0, 100 * sign)],
                    [lane(MOTOR), lane(MOTOR)],
                    lane_edges_cm=offsets,
                ),
                road(
                    "alley",
                    [point(x, -8 * sign) for x in (-60, 60)],
                    [lane(MOTOR)],
                    lane_edges_cm=[-150, 150],
                ),
            ]
            for order in [roads, roads[::-1]]:
                self.start(order)
                for acc in (0.5, 1.2, 1.5):
                    p = fix(*point(5.2, -5.2 * sign), accuracy=acc)
                    for reroute in (False, True):
                        self.ask(
                            "auto",
                            p,
                            at("alley", 1),
                            reroute=reroute,
                            result="no_route" if acc == 0.5 else "ambiguous_location",
                        )
                    if acc == 0.5:
                        self.ask(
                            "auto",
                            dict(p, lane=2 if sign == 1 else 1),
                            at("main", 1),
                            reroute=True,
                            result=["main"],
                        )

    def test_lane_observation_cannot_cross_a_renumbered_seam(self):
        for measured in (True, False):
            roads = [
                road("before", [A, B], [lane(MOTOR, turn("after", lane=i)) for i in (2, 3)]),
                road(
                    "after",
                    [B, C],
                    [lane(MOTOR), lane(MOTOR, turn("straight")), lane(MOTOR, turn("side", "right"))],
                ),
                road("straight", [C, D], [lane(MOTOR)]),
                road("side", [C, [C[0], 41.749]], [lane(MOTOR)]),
            ]
            if measured:
                roads[0]["lane_edges_cm"] = [0, 350, 700]
                roads[1]["lane_edges_cm"] = [-350, 0, 350, 700]
            for order in (roads, roads[::-1]):
                self.start(order)
                for delta in (-0.000005, 0.000005):
                    p = fix(
                        B[0] + delta, B[1] - 0.000016, accuracy=2, heading=90, heading_accuracy=5, lane=2
                    )
                    for goal in ["straight", "side"]:
                        self.ask("auto", p, at(goal, 1), reroute=True, result="ambiguous_location")

                        for width in (2, 3):
                            self.ask(
                                "auto",
                                dict(p, lane_count=width),
                                at(goal, 1),
                                reroute=True,
                                result="ambiguous_location",
                            )

    def test_close_through_branches_require_another_fix(self):
        offsets = [-525, -175, 175]
        self.start(
            [
                road(
                    "main",
                    [A, B],
                    [lane(MOTOR, turn("a")), lane(MOTOR, turn("a", lane=2), turn("b"))],
                    lane_edges_cm=offsets,
                ),
                road("a", [B, C], [lane(MOTOR), lane(MOTOR)], lane_edges_cm=offsets),
                road("b", [B, [C[0], 41.7498]], [lane(MOTOR)], lane_edges_cm=offsets[1:]),
            ]
        )
        p = fix(B[0] - 0.000016, B[1] + 0.000003, accuracy=2, lane=1, heading=101, heading_accuracy=5)
        for goal in ("a", "b"):
            self.ask("auto", p, at(goal, 1), reroute=True, result="ambiguous_location")

    def test_off_axis_approach_does_not_move_a_fix_past_a_fork(self):
        def point(x, y):
            return [round(B[0] + x / 82960, 6), round(B[1] + y / 111195, 6)]

        offsets = [350, 700]
        self.start(
            [
                road(
                    "main",
                    [A, B],
                    [lane(MOTOR, turn("a", "slight_left"), turn("b"))],
                    lane_edges_cm=offsets,
                ),
                road("a", [B, point(100, 27)], [lane(MOTOR)], lane_edges_cm=offsets),
                road("b", [B, point(100, -84)], [lane(MOTOR)], lane_edges_cm=offsets),
            ]
        )
        for reroute in (False, True):
            self.ask(
                "auto",
                fix(*point(-1.5, -5.25), accuracy=0.5),
                at("b", 1),
                reroute=reroute,
                result="ambiguous_location",
            )

    def test_split_switchback_is_not_a_plain_seam(self):
        self.start(
            [
                road("low", [A, B], [lane(MOTOR, turn("high"))], lane_edges_cm=[-175, 175]),
                road(
                    "high",
                    [
                        B,
                        [B[0] + 0.000024, B[1] + 0.00002],
                        [B[0], B[1] + 0.000045],
                        [A[0], A[1] + 0.000045],
                    ],
                    [lane(MOTOR)],
                    lane_edges_cm=[-175, 175],
                ),
            ]
        )
        for y in [0.000021, 0.000023, 0.000025]:
            for reroute in (False, True):
                self.ask(
                    "auto",
                    fix(B[0] - 0.00018, B[1] + y, accuracy=3),
                    at("high", 1),
                    reroute=reroute,
                    result="ambiguous_location",
                )

    def test_parallel_road_uncertainty_uses_physical_distance_for_all_riders(self):
        modes = MOTOR + ["bicycle"]
        self.start(
            [
                road("main", [A, C], [lane(MOTOR), lane(MOTOR), lane(modes)]),
                road("side", [[x, y - 0.000108] for x, y in (A, C)], [lane(modes)]),
            ]
        )
        for heading in [90, 108, 115]:
            for mode in ["auto", "bicycle", "moped", "motorcycle"]:
                p = fix(B[0], B[1] - 0.000079, accuracy=0.8, heading=heading, heading_accuracy=5)
                self.ask(mode, p, at("side", 1), reroute=True, result="ambiguous_location")

    def test_measured_edges_keep_outer_lane_on_the_right_street(self):
        # The service street's axis is nearer. Only the arterial contains the fix.
        parallel = [[lon, lat - 0.000126] for lon, lat in [A, C]]
        roads = [
            road(
                "arterial",
                [A, C],
                [lane(MOTOR) for _ in range(3)],
                lane_edges_cm=[0, 350, 700, 1050],
            ),
            road("back", [C, A], [lane(MOTOR)], lane_edges_cm=[0, 350]),
            road("frontage", parallel, [lane(MOTOR)], lane_edges_cm=[-150, 150]),
        ]
        for order in (roads, roads[::-1]):
            self.start(order)
            p = fix(B[0], B[1] - 0.00008, accuracy=0.8)
            end = at("arterial", 1)
            self.ask("auto", p, end, result=["arterial"])
            self.ask("auto", p, end, reroute=True, result="ambiguous_location")
            headed = dict(p, heading=90, heading_accuracy=5)
            r = self.ask("auto", headed, end, reroute=True, result=["arterial"])
            self.assertIsNone(r["steps"][0]["entry_lane"])
            self.assertEqual([x["left_cm"] for x in r["steps"][0]["lanes"]], [0, 350, 700])
            self.assertEqual([x["right_cm"] for x in r["steps"][0]["lanes"]], [350, 700, 1050])
            self.ask("auto", dict(headed, lane=3), end, reroute=True, result=["arterial"])
            for reroute in (False, True):
                self.ask("auto", dict(headed, lane=1), end, reroute=reroute, result="ambiguous_location")
            self.ask("auto", dict(headed, accuracy=5), end, reroute=True, result="ambiguous_location")
            self.ask(
                "auto",
                dict(headed, lat=parallel[0][1]),
                at("frontage", 1),
                reroute=True,
                result=["frontage"],
            )

    def test_observed_lane_count_requires_independent_agreement(self):
        arterial = road("in", [A, C], [lane(MOTOR), lane(MOTOR)], lane_edges_cm=[0, 350, 700])
        parallel = [[lon, lat - 0.000089] for lon, lat in (A, C)]
        side = road("alley", parallel, [lane(MOTOR)], lane_edges_cm=[-150, 150])
        end = at("in", 1)
        p = fix(B[0], B[1] - 0.000047, heading=90, heading_accuracy=5, accuracy=3, lane=2)
        seen = dict(p, lane_count=2)
        for order in ([arterial, side], [side, arterial]):
            self.start(order)
            for reroute in (False, True):
                self.ask("auto", p, end, reroute=reroute, result="ambiguous_location")
                self.ask("auto", seen, end, reroute=reroute, result=["in"])
                self.ask("auto", seen, at("alley", 1), reroute=reroute, result="no_route")
            for kw in (
                dict(lane=1),
                dict(lane_count=3),
                dict(heading_accuracy=35),
                dict(lat=parallel[0][1]),
                dict(lon=A[0] + 0.000005),
            ):
                self.ask("auto", dict(seen, **kw), end, reroute=True, result="ambiguous_location")
            for bad in (
                dict(seen, lane_count=1),
                dict(seen, lane_count=False),
                {k: v for k, v in seen.items() if k != "lane"},
                {k: v for k, v in seen.items() if k not in ("heading", "heading_accuracy")},
            ):
                self.ask("auto", bad, end, result="invalid_request")
            self.ask("auto", seen, end, blocked=[dict(road="in")], result="no_route")
        for other in (
            dict(side, level=1),
            dict(side, lanes=[lane(MOTOR), lane(MOTOR)], lane_edges_cm=[-150, 0, 150]),
            {k: v for k, v in side.items() if k != "lane_edges_cm"},
        ):
            self.start([arterial, other])
            self.ask("auto", seen, end, result="ambiguous_location")

    def test_surveyed_bus_lane_never_grants_access_from_a_fix(self):
        self.start(
            [
                road(
                    "out",
                    [A, C],
                    [lane(MOTOR), lane(["taxi", "bus"], kind="bus")],
                    lane_edges_cm=[-350, 0, 350],
                ),
            ]
        )
        p = fix(B[0], B[1] - 0.000018, heading=90, heading_accuracy=10, accuracy=0.5)
        for mode in ("auto", "taxi", "moped"):
            self.ask(mode, p, at("out", 1), reroute=True, result="no_route")
        self.ask("bus", p, at("out", 1), reroute=True, result=["out"])
        self.ask("auto", dict(p, lat=B[1] - 0.00007), at("out", 1), reroute=True, result="unsnappable")

    def test_measured_offsets_are_relative_to_travel_on_vertical_streets(self):
        for meters, bearing, points in [(-2, 180, [B, SOUTH]), (2, 0, [SOUTH, B])]:
            self.start([road("n", points, [lane(MOTOR), lane(MOTOR)], lane_edges_cm=[-340, 0, 340])])
            p = fix(
                round(B[0] + meters / 83000, 6),
                B[1] - 0.0005,
                heading=bearing,
                heading_accuracy=2,
                accuracy=0.5,
            )
            self.ask("auto", dict(p, lane=2), at("n", 1), reroute=True, result=["n"])
            self.ask("auto", dict(p, lane=1), at("n", 1), reroute=True, result="ambiguous_location")

    def test_navigation_deltas_reproduce_every_detail_point(self):
        from benchmark import decode

        roads = []
        for n in range(7):
            p = 44.78 + n * 0.001
            shape = [
                [round(p + i * 0.00025, 6), 41.75 + [0, 0.00003, -0.00012, 0.000015, 0][i]]
                for i in range(5)
            ]
            links = [turn(str(n + 1))] if n < 6 else []
            roads.append(road(str(n), shape, [lane(MOTOR, *links)]))
        for opt in [(), ("--prepare",)]:
            self.start(roads, *opt)
            for stops in ([], [at("3", 0.6)], [at("0", 0.71), at("3", 1), at("4", 0)]):
                for begin, end in [(0, 1), (0.01, 0.8), (0.68, 0.01)]:
                    points = [at("0", begin), *stops, at("6", end)]
                    full = self.ask("auto", *points)
                    compact = self.ask("auto", *points, format="navigation")
                    self.assertEqual(list(decode(compact["polyline6"])), full["shape"])
                    self.assertEqual(compact["sections"], [[s["road"], s["end"]] for s in full["steps"]])
                    for field in ("time_ms", "weight_ms", "distance_m"):
                        self.assertEqual(compact[field], full[field])

    def test_gps_margin_shrinks_a_change_window_and_defers_a_passed_turn(self):
        stop = [C[0], C[1] - 0.001]
        self.start(
            [
                road(
                    "in",
                    [A, C],
                    [
                        lane(MOTOR, turn("straight"), change_right=[[0, 0.6]]),
                        lane(MOTOR, turn("side", "right")),
                    ],
                ),
                road("straight", [C, D], [lane(MOTOR)]),
                road("side", [C, stop], [lane(MOTOR)]),
            ],
            "--prepare",
        )
        p = fix(44.78072, heading=90, heading_accuracy=5, lane=1)
        for accuracy in [1, 4]:
            r = self.ask("auto", dict(p, accuracy=accuracy), at("side", 1), reroute=True)
            self.assertEqual(r["origin_accuracy_m"], accuracy)
            window = r["steps"][0]["changes"][0]
            self.assertAlmostEqual(window["latest_start_m"], 6.49 - accuracy, delta=0.15)
        for accuracy in (10, 20):
            for via in ([], [at("in", 0.3665)], [at("in", 0.365), at("in", 0.3665)]):
                self.ask(
                    "auto",
                    dict(p, accuracy=accuracy),
                    *via,
                    at("side", 1),
                    reroute=True,
                    result="no_route",
                )
        self.ask(
            "auto",
            dict(p, lon=C[0] - 0.000024, accuracy=20, lane=2),
            at("side", 1),
            reroute=True,
            result="ambiguous_location",
        )

    def test_navigation_keeps_a_restricted_section_visible(self):
        name = dict(en="Main", ka="მთავარი")
        limits = dict(height_cm=360, mass_kg=12000, hazmat=False)
        self.start(
            [
                road("in", [A, B], [lane(MOTOR, turn("bridge"))], name_text=name),
                road("bridge", [B, C], [lane(MOTOR, turn("out"))], limits=limits, name_text=name),
                road(
                    "out",
                    [C, D],
                    [lane(MOTOR)],
                    name_text=name,
                    closed=[dict(modes=["truck"], months=[8])],
                ),
            ]
        )
        steps = self.ask("truck", at("in"), at("out", 1), format="navigation")["steps"]
        self.assertEqual([step["begin"] for step in steps], [0, 1, 2])
        self.assertEqual(steps[1]["limits"], limits)
        self.assertNotIn("limits", steps[0])
        self.assertIn("time_restriction", steps[2]["warnings"])
        car = self.ask("auto", at("in"), at("out", 1), format="navigation")
        self.assertNotIn("time_restriction", car["steps"][-1]["warnings"])

    def test_navigation_corridor_rechecks_closures_on_parallel_lanes(self):
        name = dict(en="Main", ka="მთავარი")
        self.start(
            [
                road("in", [A, B], [lane(MOTOR, turn("out", lane=i)) for i in [1, 2]], name_text=name),
                road("out", [B, C], [lane(MOTOR), lane(MOTOR)], name_text=name),
            ]
        )
        for blocked, count in [
            ([], 1),
            ([dict(road="in", lane=2, to="out", to_lane=2)], 2),
            ([dict(road="out", lane=2)], 2),
            ([], 1),
        ]:
            reply = self.ask("auto", at("in", 0, 1), at("out", 1), blocked=blocked, format="navigation")
            self.assertEqual(len(reply["steps"]), count)

    def test_navigation_keeps_a_same_name_fork(self):
        name = dict(ka="მთავარი", en="Main")
        self.start(
            [
                road(
                    "in",
                    [A, B],
                    [lane(MOTOR, turn("left"), turn("right", "slight_right"))],
                    name_text=name,
                ),
                road("left", [B, [C[0], C[1] + 0.00025]], [lane(MOTOR)], name_text=name),
                road("right", [B, [C[0], C[1] - 0.00025]], [lane(MOTOR)], name_text=name),
            ]
        )
        for fmt in ["navigation", "detail"]:
            r = self.ask("auto", at("in"), at("left", 1), format=fmt)
            self.assertEqual([s["turn"] for s in r["steps"]], ["through", "arrive"])

    def test_cycle_path_is_not_a_car_roundabout_exit(self):
        ring = "stay_roundabout"
        self.start(
            [
                road("in", [A, B], [lane(MOTOR, turn("first", "enter_roundabout"))]),
                road(
                    "first",
                    [B, C],
                    [
                        lane(MOTOR, turn("second", ring)),
                        lane(["bicycle"], turn("path", "exit_roundabout"), kind="cycle"),
                    ],
                    type="roundabout",
                ),
                road(
                    "path",
                    [C, [C[0], C[1] + 0.001]],
                    [lane(["bicycle"], kind="cycle")],
                    type="cycleway",
                ),
                road(
                    "second",
                    [C, D],
                    [lane(MOTOR, turn("out", "exit_roundabout"))],
                    type="roundabout",
                ),
                road(
                    "out",
                    [D, [D[0] + 0.001, D[1]]],
                    [lane(MOTOR)],
                    name_text=dict(ka="პარკი", en="Park"),
                ),
            ]
        )
        for fmt in ["navigation", "detail"]:
            r = self.ask("auto", at("in"), at("out", 1), format=fmt, language="en")
            self.assertEqual([s.get("exit_number") for s in r["steps"]], [1, None, 1, None])
            self.assertIn("Park", r["steps"][0]["instruction"])

    def test_adjacent_footway_and_shape_vertices_are_not_parallel_motor_roads(self):
        self.start(
            [
                road("east", [A, B, C], [lane(MOTOR)]),
                road(
                    "walk",
                    [[a, b + 0.00003] for a, b in [A, B, C]],
                    [lane(["pedestrian"], kind="foot")],
                    type="footway",
                ),
            ]
        )
        p = fix(44.78115, accuracy=15)
        self.ask("auto", p, at("east", 1), result=["east"])
        self.ask("pedestrian", p, at("walk", 1), result=["walk"])

    def test_parallel_paid_road_cannot_snap_to_a_free_road(self):
        self.start(
            [
                road("paid", [A, C], [lane(MOTOR)], charge="paid"),
                road("side", [[a, b + 0.00015] for a, b in [A, C]], [lane(MOTOR)]),
            ]
        )
        self.ask("auto", fix(44.78025), at("paid", 1), result="no_route", reroute=True)

    def test_bus_and_vehicle_clearance(self):
        self.start([road("bridge", [A, B], [lane(MOTOR)], limits={"height_cm": 360, "mass_kg": 12000})])
        for mode in ["bus", "auto", "taxi", "motorcycle", "moped"]:
            for delta in [0, 1]:
                self.ask(
                    mode,
                    at("bridge"),
                    at("bridge", 1),
                    vehicle=dict(TRUCK, height_cm=360 + delta),
                    result="no_route" if delta else ["bridge"],
                )
        self.ask("bus", at("bridge"), at("bridge", 1), result="no_route")
        self.ask("bus", at("bridge"), at("bridge", 1), vehicle={}, result="invalid_request")
        self.ask("truck", at("bridge"), at("bridge", 1), vehicle=TRUCK, result="invalid_request")

    def test_ramp_connects_to_deck_and_back(self):
        self.start(
            [
                road("up", [A, B], [lane(MOTOR, turn("deck"))], end_level=1),
                road("deck", [B, C], [lane(MOTOR, turn("down"))], level=1),
                road("down", [C, D], [lane(MOTOR)], level=1, end_level=0),
            ]
        )
        start = fix(44.7807, level=1)
        self.ask("auto", start, at("down", 1), result=["up", "deck", "down"])
        self.ask("auto", fix(44.78025, level=2), at("deck", 1), result="unsnappable")

    def test_weave_out_of_bus_lane_still_warns(self):
        self.start(
            [
                road(
                    "avenue",
                    [A, C],
                    [
                        lane(["bus", "taxi"], kind="bus", change_right=[[0, 1]]),
                        lane(MOTOR),
                    ],
                )
            ],
            "--taxi-through",
        )
        r = self.ask("taxi", at("avenue", 0, 1), at("avenue", 1, 2), reroute=True)
        self.assertIn("yield_to_bus", r["steps"][0]["warnings"])

    def test_seam_is_a_continuation_across_adjacent_districts(self):
        self.start(
            [
                road("first", [A, B], [lane(MOTOR, turn("second"))]),
                road("second", [B, C], [lane(MOTOR)]),
            ]
        )
        for options in [{}, {"heading": 90, "heading_accuracy": 7}]:
            r = self.ask(
                "auto", fix(B[0] - 0.00002, **options), at("second", 1), result=["first", "second"]
            )
            self.assertLess(r["steps"][0]["distance_m"], 2)
        self.ask("auto", fix(B[0] + 0.00002), at("second", 1), result=["second"])

    def test_indications_use_the_time_in_each_lane(self):
        starts = dict(modes=["auto"], days=[1], from_minute=481, to_minute=482)
        ends = dict(modes=["auto"], days=[1], from_minute=480, to_minute=481)
        for opts in ((), ("--prepare",)):
            self.start(
                [road("last", [A, B], [lane(MOTOR, closed=[starts]), lane(MOTOR, speed_kph=20)])], *opts
            )
            for fmt in ("detail", "navigation"):
                for origin, expected in (
                    (at("last", 0.1), [True, True]),
                    (at("last", 0.1, 2), [True, True]),
                ):
                    plan = self.ask(
                        "auto", origin, at("last", 1), departure=MONDAY + 50, format=fmt, reroute=True
                    )
                    lanes = plan["steps"][0]["lanes"]
                    self.assertEqual([row["access"] for row in lanes], expected)
                    self.assertTrue(all(row["access"] for row in lanes if row["active"]))
            self.start(
                [
                    road(
                        "first",
                        [A, C],
                        [lane(MOTOR, change_right=[[0, 1]], speed_kph=20), lane(MOTOR, turn("out"))],
                    ),
                    road("out", [C, D], [lane(MOTOR), lane(MOTOR, closed=[ends])]),
                ],
                *opts,
            )
            for origin, accessible in (
                (at("first", 0.1), False),
                (at("first", 0.1, 1), True),
                (at("first", 0.1, 2), False),
            ):
                plan = self.ask("auto", origin, at("out", 1), departure=MONDAY + 40, reroute=True)
                out = plan["steps"][-1]["lanes"]
                self.assertTrue(out[0]["active"] and out[0]["access"])
                self.assertEqual(out[1]["access"], accessible)

    def test_different_lane_speeds_do_not_invent_a_lane(self):
        self.start(
            [
                road(
                    "start",
                    [A, C],
                    [lane(MOTOR, change_right=[[0, 1]], speed_kph=25), lane(MOTOR, turn("out"))],
                ),
                road("out", [C, D], [lane(MOTOR)]),
            ]
        )
        for reroute in [False, True]:
            r = self.ask("auto", at("start", 0.1), at("out", 1), reroute=reroute)
            self.assertIsNone(r["steps"][0]["entry_lane"])
            self.assertEqual(len(r["steps"][0]["lane_options"]), 2)
            self.ask("auto", at("start", 0.99), at("out", 1), reroute=reroute, result="lane_required")
            self.ask(
                "auto",
                at("start", 0.99),
                at("out", 1),
                reroute=reroute,
                blocked=[dict(road="out")],
                result="no_route",
            )

    def test_busy_corridor_with_overnight_restriction(self):
        # 2^23 equal paths to the last signal. One unrelated calendar must not enumerate all prefixes.
        roads = []
        size = 24
        for i in range(size):
            for k in range(2):
                p = [round(44.78 + j * 0.001, 6) for j in (i, i + 1)]
                turns = [turn(f"{i + 1}.{m}") for m in range(2)] if i < size - 1 else []
                roads.append(road(f"{i}.{k}", [[lon, 41.75] for lon in p], [lane(MOTOR, *turns)]))
        roads[-4]["closed"] = [dict(modes=["truck"], days=[1], from_minute=420, to_minute=900)]
        for i in [-5, -6]:
            roads[i]["lanes"][0]["to"][1]["delay_s"] = 1
        for minute in [420, 482]:
            roads[-4]["closed"][0]["from_minute"] = minute
            self.start(roads)
            for mode in ["auto", "truck"]:
                for mid in [(), (at("4.1", 0.3),)]:
                    result = self.ask(mode, at("0.0"), *mid, at("23.1", 1), departure=MONDAY)
                    self.assertEqual(result["steps"][-2]["road"], "22.1" if mode == "truck" else "22.0")


if __name__ == "__main__":
    EXE = Path(sys.argv.pop(1)).resolve()
    unittest.main()
