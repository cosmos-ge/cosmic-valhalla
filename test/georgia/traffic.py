"""An offline regional traffic replay. No network, database or wall clock."""

import hashlib
import json
import random
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from oracle import city, oracle, potential_lanes, prepared
from dense import district
from timed import diamond, enumerate_trips
from common import ALL, HERE, MONDAY, MOTOR, Engine, at, lane, request, road, survey, turn

NOW = MONDAY * 1000
A, B, C, D = [[44.78 + n / 1000, 41.75] for n in range(4)]
LAYOUT = "eyes1-0123456789abcdef"
EXTRACT = "1" * 64
PINS = ("--traffic-layout", LAYOUT, "--traffic-source-sha256", EXTRACT)


def file_bytes(data):
    return json.dumps(data, separators=(",", ":")).encode()


def sha(data):
    return hashlib.sha256(file_bytes(data)).hexdigest()


def row(name, penalty, start=0, end=1, stamp=NOW):
    return {"road": name, "from": start, "to": end, "penalty_ms": penalty, "observed_ms": stamp}


def frame(data, *rows, closures=(), now=NOW):
    return dict(
        version=1,
        generation=data["generation"],
        package_sha256=sha(data),
        source_sha256=EXTRACT,
        layout=LAYOUT,
        as_of_ms=now,
        penalties=rows,
        closures=closures,
    )


def line_map():
    return survey([road("east", [A, B, C, D], [lane(ALL)]), road("west", [D, C, B, A], [lane(ALL)])])


class Traffic(unittest.TestCase):
    def setUp(self):
        self.dir = Path(self.enterContext(tempfile.TemporaryDirectory()))

    def files(self, data, packet):
        source = self.dir / "survey.json"
        source.write_bytes(file_bytes(data))
        snapshot = self.dir / "traffic.json"
        snapshot.write_bytes(file_bytes(packet))
        return source, (*PINS, "--package-sha256", sha(data), "--traffic", str(snapshot))

    def routers(self, data, packet, *grants):
        source, options = self.files(data, packet)
        for flag in ((), ("--prepare-once",)):
            with Engine(EXE, source, *options, *grants, *flag, "--stats") as worker:
                yield worker

    def test_from_collector_projection_to_taxi_reroute(self):
        demo = self.dir / "vake"
        stamp = subprocess.check_output(
            [sys.executable, "-B", HERE / "traffic_inputs.py", "--example", demo], text=True
        ).strip()
        source = demo / "lanes.json"
        self.assertEqual(hashlib.sha256(source.read_bytes()).hexdigest(), stamp)
        queries = (demo / "requests.ndjson").read_text().splitlines()
        for scenario in ["normal", "jam", "closed"]:
            packet = demo / (scenario + "-ready.json")
            project = [
                sys.executable,
                "-B",
                HERE.parents[1] / "scripts/georgia_traffic.py",
                source,
                demo / "sections.json",
                demo / (scenario + ".json"),
                packet,
            ]
            subprocess.run(project, check=True)
            original = packet.read_bytes()
            self.assertNotEqual(subprocess.run(project, capture_output=True).returncode, 0)
            self.assertEqual(packet.read_bytes(), original)
            if sys.platform != "win32":
                self.assertEqual(packet.stat().st_mode & 0o077, 0)
            flags = [*PINS, "--package-sha256", stamp, "--traffic", str(packet), "--prepare-once"]
            for grant in [[], ["--taxi-through"]]:
                with Engine(EXE, source, *flags, *grant) as worker:
                    early, middle, late = map(worker, queries)
                for answer in [early, middle]:
                    self.assertEqual(
                        "bus-turn" in [s["road"] for s in answer["steps"]],
                        bool(grant) and scenario == "normal",
                    )
                self.assertEqual(early["traffic"]["penalty_ms"], 80686)
                self.assertEqual(middle["traffic"]["penalty_ms"], 0)
                if not grant or scenario == "closed":
                    self.assertEqual(late, {"error": "no_route"})
                else:
                    self.assertEqual(late["traffic"]["penalty_ms"], 90069 if scenario == "jam" else 0)

    def test_directed_interval_costs_match_independent_lane_oracle(self):
        rng = random.Random(7681)
        routed = refusals = 0
        for _ in range(4):
            graph = city(rng, 4)
            model = prepared(graph)
            roads = [r["id"] for r in graph["roads"]]
            closures = [dict(road=name, observed_ms=NOW) for name in rng.sample(roads, 2)]
            intervals = [
                row(name, rng.randrange(90000), a, b)
                for name in roads
                if not any(c["road"] == name for c in closures)
                for a, b in [(0, 0.25), (0.35, 0.85), (0.85, 1)]
                if rng.random() < 0.4
            ]
            snapshot = frame(graph, *intervals, closures=closures)
            path, flags = self.files(graph, snapshot)

            def fix():
                return at(rng.choice(roads), rng.choice([0, 0.15, 0.55, 0.85, 1]))

            with (
                Engine(EXE, path, *flags, "--taxi-through") as plain,
                Engine(EXE, path, *flags, "--taxi-through", "--prepare") as fast,
            ):
                for mode in MOTOR:
                    for _ in range(4):
                        goal = fix()
                        for i in range(12):
                            start = fix()
                            if i % 3:
                                start["lane"] = rng.randrange(len(model[int(start["road"])][1])) + 1
                            via = [fix()] if i == 11 else []
                            q = request(
                                graph,
                                mode,
                                start,
                                *via,
                                goal,
                                reroute=bool(i % 2),
                                blocked=[dict(road=rng.choice(roads))] if i == 8 else [],
                            )
                            expected = oracle(model, q, traffic=snapshot)
                            answer = plain(q)
                            self.assertEqual(answer, fast(q))
                            if expected is None:
                                reason = "no_route"
                                if (
                                    potential_lanes(model, q)
                                    and oracle(model, q, True, snapshot) is not None
                                ):
                                    reason = "lane_required"
                                self.assertEqual(answer, {"error": reason})
                                refusals += 1
                            else:
                                self.assertEqual(answer["weight_ms"], expected)
                                self.assertGreaterEqual(expected, oracle(model, q))
                                routed += 1
        self.assertGreater(routed, 150)
        self.assertGreater(refusals, 150)

    def test_warm_tree_repairs_directed_traffic_from_a_moving_origin(self):
        d = district(9, random.Random(3928))
        data = prepared(d)
        target = str(len(data) - 1)
        goals = [at(target, 0.9)]
        # The last part of the destination is expensive on every approach.
        snapshot = frame(
            d,
            row(target, 12500, 0.4, 1),
            row("55", 70000, 0.2, 0.8),
            closures=[dict(road="121", observed_ms=NOW)],
        )
        source, flags = self.files(d, snapshot)
        with (
            Engine(EXE, source, *flags, "--prepare-once", "--stats") as fast,
            Engine(EXE, source, *flags) as plain,
        ):
            reused = 0
            for i in range(48):
                start = at(str(i % 6), 0.02 * (i % 10), 1 if i % 3 else None)
                via = [at("56", 0.7)] if i % 13 == 1 else []
                q = request(
                    d,
                    "auto",
                    start,
                    *via,
                    *goals,
                    reroute=True,
                    blocked=[dict(road=str(23 + i))] if i % 2 else [],
                )
                answer = fast(q)
                self.assertEqual(answer, plain(q))
                self.assertEqual(answer.get("weight_ms"), oracle(data, q, traffic=snapshot))
                if answer.get("steps") and not via:
                    self.assertTrue(fast.stats["indexed"] and fast.stats["overlay"])
                    reused += fast.stats["reused"] and fast.stats["repair"]
            self.assertGreaterEqual(reused, 16)

    def test_every_path_across_traffic_and_scheduled_windows(self):
        rng = random.Random(14596)
        decisions = set()
        for i in range(8):
            graph = diamond(rng)
            penalties = {r["id"]: rng.randint(0, 49000) for r in graph["roads"]}
            packet = frame(graph, *(row(name, ms) for name, ms in penalties.items()))
            path, args = self.files(graph, packet)
            with (
                Engine(EXE, path, *args) as plain,
                Engine(EXE, path, *args, "--prepare") as prepared_worker,
            ):
                for mode in MOTOR:
                    for delta in (0, 1, 8, 26, 48, 55):
                        for via in ([], [at("via", 0.5)]):
                            q = request(
                                graph,
                                mode,
                                at("in"),
                                *via,
                                at("out", 1),
                                departure=MONDAY + delta,
                                reroute=bool(i % 2),
                            )
                            nominal = enumerate_trips(graph, q)
                            possible = enumerate_trips(graph, q, penalties)
                            limit = (
                                (min(possible)[0] + (999 if i % 2 else -1)) // 1000 if possible else 360
                            )
                            for ceiling in (None, limit):
                                query = (
                                    q if ceiling is None else dict(q, arrive_by=q["departure"] + ceiling)
                                )
                                bound = ceiling * 1000 if ceiling is not None else float("inf")
                                usable = {item for item in possible if item[0] <= bound}
                                for engine in (plain, prepared_worker):
                                    reply = engine(query)
                                    case = i, mode, delta, via, ceiling
                                    if not usable:
                                        code = (
                                            "traffic_conflict"
                                            if any(t <= bound for t, _ in nominal)
                                            else "no_route"
                                        )
                                        self.assertEqual(reply, {"error": code}, case)
                                        decisions.add(code)
                                        continue
                                    decisions.add("routed")
                                    best = min(usable)[0]
                                    self.assertEqual(
                                        reply.get("weight_ms"), best, (case, reply.get("error"))
                                    )
                                    self.assertEqual(reply["traffic"]["reserved_time_ms"], best)
                                    self.assertIn(
                                        (best, tuple(s["road"] for s in reply["steps"])), usable
                                    )
        self.assertEqual(decisions, {"routed", "traffic_conflict", "no_route"})

    def test_free_and_delayed_clocks_must_allow_the_same_detour(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=485)]
        d = survey(
            [
                road("in", [A, B], [lane(MOTOR, turn("fast"), turn("slow"))]),
                road("fast", [B, C], [lane(MOTOR, turn("out"))], closed=ban),
                road("slow", [B, C], [lane(MOTOR, turn("out", delay_s=4))]),
                road("out", [C, D], [lane(MOTOR), lane(MOTOR, closed=ban)]),
            ]
        )
        q = request(d, "auto", at("in"), at("out", 1), reroute=True)
        for route in self.routers(d, frame(d, row("in", 60000))):
            for _ in range(3):
                result = route(q)
                self.assertEqual([s["road"] for s in result["steps"]], ["in", "slow", "out"])
                self.assertFalse(result["steps"][-1]["lanes"][1]["access"])
                self.assertEqual(result["traffic"]["reserved_time_ms"], result["time_ms"] + 60000)
                self.assertEqual(
                    route(dict(q, blocked=[dict(road="slow")])), {"error": "traffic_conflict"}
                )

    def test_reserve_can_choose_a_more_costly_but_on_time_turn(self):
        d = survey(
            [
                road(
                    "in",
                    [A, B],
                    [lane(MOTOR, turn("quick"), change_right=[[0, 1]]), lane(MOTOR, turn("steady"))],
                ),
                road("quick", [B, C], [lane(MOTOR, turn("out"))]),
                road("steady", [B, C], [lane(MOTOR, turn("out", delay_s=9))]),
                road("out", [C, D], [lane(MOTOR)]),
            ]
        )
        q = request(d, "auto", at("in", 0, 1), at("out", 1))
        for route in self.routers(d, frame(d, row("quick", 10000))):
            self.assertEqual(route(q)["steps"][1]["road"], "quick")
            self.assertEqual(route(dict(q, arrive_by=MONDAY + 32))["steps"][1]["road"], "steady")
            self.assertEqual(route(dict(q, arrive_by=MONDAY + 31)), {"error": "traffic_conflict"})

    def test_slow_approach_does_not_hide_a_legal_scheduled_detour(self):
        data = district(9, random.Random(3))
        roads = {r["id"]: r for r in data["roads"]}
        roads["203"]["closed"] = [dict(modes=["auto"], days=[1], from_minute=510, to_minute=540)]
        q = request(data, "auto", at("0", 0, 1), at("287", 1), reroute=True)
        for start, delay, end_delay, weight in [
            (510, 1_800_000, 120_000, 2_147_257),
            (481, 30_000, 320_000, 577_257),
        ]:
            roads["203"]["closed"][0]["from_minute"] = start
            packet = frame(data, row("0", delay), row("287", end_delay))
            for route in self.routers(data, packet):
                control = route(dict(q, blocked=[dict(road="203")]))
                self.assertEqual(control["weight_ms"], weight)
                for _ in range(2):
                    answer = route(q)
                    self.assertEqual(answer, control)
                    self.assertLess(route.stats["settled"], 10000)

    def test_queue_sweeps_over_every_possible_destination_arrival(self):
        for size in (4, 9):
            graph = district(size, random.Random(3))
            goal = graph["roads"][-1]
            goal["closed"] = [dict(modes=["auto"], days=[1], from_minute=510, to_minute=540)]
            q = request(graph, "auto", at("0", 0, 1), at(goal["id"], 1))
            if size == 9:
                q["arrive_by"] = MONDAY + 3600
            for route in self.routers(graph, frame(graph, row("0", 1800000))):
                self.assertEqual(route(q), {"error": "traffic_conflict"})
            for route in self.routers(graph, frame(graph, row("0", 60000))):
                self.assertIn("steps", route(q))

    def test_empty_traffic_does_not_hide_an_expired_survey(self):
        data = line_map()
        data["valid_until"] = MONDAY + 1
        q = request(data, "auto", at("east"), at("east", 1))
        for route in self.routers(data, frame(data)):
            self.assertEqual(route(q), {"error": "stale_survey"})

    def test_a_calendar_gap_between_possible_arrivals_is_not_a_conflict(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=482)]
        d = survey(
            [
                road(
                    "in",
                    [A, D],
                    [lane(MOTOR, speed_kph=5, change_right=[[0, 1]]), lane(MOTOR, turn("out"))],
                ),
                road("out", [D, [44.784, 41.75]], [lane(MOTOR)], closed=ban),
            ]
        )
        q = request(d, "auto", at("in", 0.01), at("out", 1), reroute=True)
        for packet in [frame(d), frame(d, row("in", 5000))]:
            for route in self.routers(d, packet):
                self.assertIn("steps", route(q))

    def test_road_end_is_exclusive_but_instantaneous_turn_is_inclusive(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=481, to_minute=482)]
        d = survey(
            [
                road("in", [A, B], [lane(MOTOR, turn("out", closed=ban))], closed=ban),
                road("out", [B, C], [lane(MOTOR)]),
            ]
        )
        q = request(d, "auto", at("in"), at("in", 1))
        for route in self.routers(d, frame(d)):
            travel = route(q)["time_ms"]
        for route in self.routers(d, frame(d, row("in", 60000 - travel))):
            self.assertIn("steps", route(q))
            self.assertEqual(
                route(request(d, "auto", at("in"), at("out", 1))), {"error": "traffic_conflict"}
            )

    def test_road_speed_never_slows_a_mode_capped_below_it(self):
        d = line_map()
        d["roads"][0]["speed_kph"] = 90
        value = dict(row("east", 6200), reference_kph=90)
        for engine in self.routers(d, frame(d, value)):
            delays = {}
            for mode in MOTOR:
                plan = engine(request(d, mode, at("east"), at("east", 1)))
                delays[mode] = plan["traffic"]["penalty_ms"]
            self.assertEqual(delays["moped"], 0)
            self.assertLess(delays["bus"], delays["truck"])
            self.assertLess(delays["truck"], delays["auto"])
            self.assertEqual(delays["taxi"], delays["auto"])
            self.assertEqual(delays["auto"], 6200)
        d["roads"][0]["lanes"][0]["speed_kph"] = 40
        for engine in self.routers(d, frame(d, value)):
            self.assertEqual(
                engine(request(d, "auto", at("east"), at("east", 1)))["traffic"]["penalty_ms"], 0
            )

    def test_only_intersected_directional_metres_count(self):
        d = line_map()
        views = [row("east", 7001, 0.25, 0.75), row("west", 3000)]
        for route in self.routers(d, frame(d, *views)):

            def ask(name, a, b):
                return route(request(d, "auto", at(name, a, 1), at(name, b), reroute=True))

            full = ask("east", 0, 1)
            self.assertEqual(full["weight_ms"] - full["time_ms"], 7001)
            self.assertEqual(full["traffic"]["penalty_ms"], 7001)
            self.assertAlmostEqual(full["traffic"]["covered_m"], full["distance_m"] / 2, places=2)
            self.assertEqual(ask("east", 0.75, 1)["traffic"]["penalty_ms"], 0)
            self.assertEqual(ask("east", 0, 0.25)["traffic"]["penalty_ms"], 0)
            self.assertEqual(ask("west", 0, 1)["traffic"]["penalty_ms"], 3000)
            self.assertEqual(
                sum(
                    ask("east", a, b)["traffic"]["penalty_ms"]
                    for a, b in [(0, 0.36), (0.36, 0.6), (0.6, 1)]
                ),
                7001,
            )
            self.assertEqual(
                route(request(d, "auto", at("east"), at("east", 1), traffic={}))["error"],
                "invalid_request",
            )

    def test_coverage_and_cost_are_motor_only_and_preserve_taxi_permission(self):
        d = line_map()
        a, b = at("east", 0, 1), at("east", 1)
        for route in self.routers(d, frame(d, row("east", 30000))):
            for mode in ALL:
                result = route(request(d, mode, a, b))
                self.assertIn("steps", result)
                if mode in MOTOR:
                    self.assertEqual(result["traffic"]["penalty_ms"], 30000)
                else:
                    self.assertNotIn("traffic", result)
        d = json.loads((HERE / "fixtures/vake.json").read_bytes())
        start, end = at("avenue", 0.9, 3), at("park", 1)
        for grant in ((), ("--taxi-through",), ("--two-wheels",)):
            for route in self.routers(d, frame(d, row("avenue", 20000)), *grant):
                for mode in MOTOR:
                    r = route(request(d, mode, start, end, reroute=True))
                    if (
                        mode == "bus"
                        or mode == "taxi"
                        and "--taxi-through" in grant
                        or mode in ("motorcycle", "moped")
                        and "--two-wheels" in grant
                    ):
                        self.assertAlmostEqual(r["traffic"]["penalty_ms"], 2000, delta=1)
                        self.assertEqual(r["steps"][0]["exit_lane"], 3)
                    else:
                        self.assertEqual(r, {"error": "no_route"})
        for route in self.routers(
            d, frame(d, closures=[dict(road="bus-turn", observed_ms=NOW)]), "--taxi-through"
        ):
            self.assertEqual(route(request(d, "taxi", start, end, reroute=True)), {"error": "no_route"})

    def test_penalty_cannot_wait_out_a_ban_or_hide_a_late_arrival(self):
        d = line_map()
        q = request(d, "auto", at("east"), at("east", 1), arrive_by=MONDAY + 40)
        for route in self.routers(d, frame(d, row("east", 60000))):
            self.assertEqual(route(q), {"error": "traffic_conflict"})
        d = json.loads((HERE / "fixtures/vake.json").read_bytes())
        park = next(r for r in d["roads"] if r["id"] == "park")
        for start, end, error in [(480, 485, "no_route"), (483, 485, "traffic_conflict")]:
            park["closed"] = [dict(modes=MOTOR, days=[1], from_minute=start, to_minute=end)]
            for route in self.routers(d, frame(d, row("feeder", 400000))):
                result = route(request(d, "auto", at("feeder"), at("park", 1)))
                self.assertEqual(result, {"error": error})

    def test_freshness_is_explicit_and_never_falls_back_to_green(self):
        d = line_map()
        q = request(d, "auto", at("east"), at("east", 1))
        for route in self.routers(d, frame(d, row("east", 0), now=NOW + 1)):
            self.assertEqual(route(q), {"error": "stale_traffic"})
            self.assertIn("traffic", route(dict(q, departure=MONDAY + 1)))
        for age in (0, 55799):
            for route in self.routers(d, frame(d, row("east", 0, stamp=NOW - age))):
                t = route(q)["traffic"]
                self.assertEqual(t["expires_ms"], NOW - age + 55800)
                self.assertEqual(t["oldest_ms"], NOW - age)
                self.assertEqual(route(dict(q, departure=MONDAY - 1)), {"error": "stale_traffic"})
                self.assertEqual(route(dict(q, departure=MONDAY + 56)), {"error": "stale_traffic"})
                self.assertEqual(route(q)["traffic"], t)

    def test_rejected_snapshots(self):
        d = line_map()
        pkt = frame(d, row("east", 1))
        source, flags = self.files(d, pkt)
        for cmd, error in [
            (flags[4:], "traffic_release_required"),
            ([*flags[:-1], self.dir / "absent.json"], "invalid_traffic"),
        ]:
            test = subprocess.run(
                [EXE, "--allow-synthetic", "--check", *cmd, source], capture_output=True, text=True
            )
            self.assertEqual((test.returncode, test.stderr.strip()), (1, error))
        bad = [
            (dict(pkt, generation="old"), "traffic_mismatch"),
            (dict(pkt, layout="eyes1-0123456789abcde0"), "traffic_mismatch"),
            (dict(pkt, source_sha256="a" * 64), "traffic_mismatch"),
            (dict(pkt, layout="stream-0123456789abcdef"), "invalid_traffic"),
            (dict(pkt, layout="eyes1-not_a_layout"), "invalid_traffic"),
            (dict(pkt, layout="eyes1-0123456789abcdeG"), "invalid_traffic"),
            (dict(pkt, package_sha256="0" * 64), "traffic_mismatch"),
            (frame(d, row("absent", 1)), "generation_mismatch"),
            (frame(d, row("east", -1)), "invalid_traffic"),
            (frame(d, row("east", 1, 0.7, 0.7)), "invalid_traffic"),
            (frame(d, row("east", 1, 0, 0.7), row("east", 1, 0.6, 0.8)), "invalid_traffic"),
            (frame(d, row("east", 1, 0, 0.8), row("east", 7200000, 0.8, 1)), "invalid_traffic"),
            (frame(d, row("east", 1, stamp=NOW - 54900), now=NOW + 200), "stale_traffic"),
            (frame(d, row("east", 1, stamp=NOW - 55800)), "stale_traffic"),
            (frame(d, row("east", 1, stamp=NOW + 1)), "stale_traffic"),
            (dict(pkt, closures=[dict(road="east", observed_ms=NOW)]), "invalid_traffic"),
            (dict(pkt, closures=[dict(road="west", observed_ms=NOW - 55800)]), "stale_traffic"),
        ]
        for payload, reason in bad:
            source, flags = self.files(d, payload)
            test = subprocess.run(
                [EXE, "--allow-synthetic", "--check", *flags, source], capture_output=True, text=True
            )
            self.assertEqual(test.returncode, 1)
            self.assertEqual(test.stderr.strip(), reason)

    def test_prepared_repair_avoids_expensive_exit_and_respects_existing_blocks(self):
        d = json.loads((HERE / "fixtures/vake.json").read_bytes())
        a, b = at("feeder"), at("park", 1)
        for route in self.routers(d, frame(d, row("bus-turn", 300000)), "--taxi-through"):
            for i in range(12):
                q = request(
                    d, "taxi", a, b, reroute=bool(i % 2), format="navigation" if i % 3 == 1 else "detail"
                )
                detour = route(q)
                names = (
                    [s[0] for s in detour["sections"]]
                    if "sections" in detour
                    else [s["road"] for s in detour["steps"]]
                )
                self.assertIn("loop", names)
                self.assertNotIn("bus-turn", names)
                self.assertEqual(detour["traffic"]["covered_m"], 0)
                only = route(dict(q, blocked=[dict(road="loop")]))
                self.assertEqual(only["traffic"]["penalty_ms"], 300000)
                self.assertEqual(
                    route(dict(q, blocked=[dict(road="loop"), dict(road="bus-turn")])),
                    {"error": "no_route"},
                )


if __name__ == "__main__":
    EXE = sys.argv.pop(1)
    unittest.main()
