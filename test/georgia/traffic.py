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
from dense import district, point
from limits import point as block_point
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


def parallel_avenues(reversal, blocks=4, missing=()):
    end = 1 + blocks
    ways = [
        ("start", (0, 1), (1, 1), 40),
        ("end", (end, 1), (end + 1, 1), 40),
        ("goal", (end + 1, 1), (end + 2, 1), 40),
    ]
    for i in range(blocks + 1):
        low, high = (1 + i, 1), (1 + i, 2)
        if i not in missing:
            ways.append((f"up{i}", low, high, 40))
        ways.append((f"down{i}", high, low, 40))
        if i < blocks:
            for name, start, limit in [("fast", low, 60), ("side", high, 2)]:
                stop = (start[0] + 1, start[1])
                ways.extend(
                    [(name + str(i), start, stop, limit), ("back" + name + str(i), stop, start, limit)]
                )
    return street_network(ways, reversal)


def street_network(ways, reversal=False, *, coordinate=point, access=MOTOR):
    roads = []
    for name, a, b, limit in ways:
        moves = []
        for target, c, d, _ in ways:
            if b != c or (not reversal and a == d):
                continue
            cross = (b[0] - a[0]) * (d[1] - c[1]) - (b[1] - a[1]) * (d[0] - c[0])
            direction = (
                "uturn" if a == d else "left" if cross > 0 else "right" if cross < 0 else "through"
            )
            moves.append(turn(target, direction))
        roads.append(
            road(name, [coordinate(*a), coordinate(*b)], [lane(access, *moves)], speed_kph=limit)
        )
    return survey(roads)


def winding_approach(kind, speed, closed_from, opening):
    bike = kind == "cycleway"
    mode = "bicycle" if bike else "auto"
    access = [mode] if bike else MOTOR
    unknown = kind == "unknown"
    first, last = (2, 5) if unknown else (1, 3)
    ways = [("start", (0, 0), (first, 0), 50 if unknown else speed)]
    for i in range(first, last):
        ways.append((f"main{i}", (i, 0), (i + 1, 0), speed))
    if not unknown:
        ways.extend(
            [
                ("south", (1, 0), (1, -1), speed),
                ("east", (1, -1), (3, -1), speed),
                ("north", (3, -1), (3, 0), speed),
            ]
        )
    ways.append(("goal", (last, 0), (last + 1, 0), speed))
    points = [(1, 0), (1, 1), (0, 1), (0, 2), (1, 2), (1, 3), (2, 3), (2, 2), (3, 2), (3, 1)]
    if unknown:
        points = [(x + 1, y) for x, y in points] + [(5, 1)]
    points.append((last, 0))
    for i, (a, b) in enumerate(zip(points, points[1:])):
        ways.append((f"side{i}", a, b, speed))
        if i in (2, 4, 7):
            ways.append((f"parallel{i}", a, b, speed - 2))
        extension = tuple(y + (y - x) * 0.3 for x, y in zip(a, b))
        if b != points[-1]:
            ways.append((f"stub{i}", b, extension, speed))
    graph = street_network(ways, coordinate=block_point, access=access)
    roads = {r["id"]: r for r in graph["roads"]}
    if bike:
        for r in graph["roads"]:
            if r["id"].startswith("main"):
                r["flags"] = ["uncontrolled", "stress"]
            else:
                r["type"] = "cycleway"

    def shut(name, start, end):
        roads[name]["closed"] = [
            dict(modes=access, days=[1], from_minute=480 + start, to_minute=480 + end)
        ]

    shut("goal", closed_from, opening)
    shut("side6" if kind == "queue" else "side5", 0, 1)
    if unknown:
        shut("main2", 0, 1)
        roads["start"]["lanes"] = [
            lane(access, speed_kph=50, change_right=[[0, 1]]),
            lane(
                access,
                turn("main2"),
                turn("side0", "left"),
                speed_kph=50,
                change_left=[[0, 1]],
                change_right=[[0, 1]],
            ),
            lane(access, speed_kph=10, change_left=[[0, 1]]),
        ]
    else:
        shut("south", 0, 5 if bike else 2)
    q = request(graph, mode, at("start", 0.01 if unknown else 0), at("goal", 1), reroute=unknown)
    packet = frame(graph, row("main1", 200000)) if kind == "queue" else frame(graph)
    return graph, packet, q, ["start", *(f"side{i}" for i in range(len(points) - 1)), "goal"]


def bridges(blocks):
    # The second crossing runs in both directions. A direct path over it visits no side streets.
    ways = [("start", (0, 0), (1, 0), 40), ("goal", (1, 3), (0, 3), 40)]

    def pair(name, start, end, speed=40):
        ways.extend([(name, start, end, speed), ("back" + name, end, start, speed)])

    for i in range(1, blocks + 2):
        for y in (-1, 0, 3, 4):
            if i <= blocks:
                pair(f"bank{i}.{y}", (i, y), (i + 1, y))
        pair(f"south{i}", (i, -1), (i, 0))
        pair(f"north{i}", (i, 3), (i, 4))
    pair("near", (1, 0), (1, 3), 60)
    pair("far", (1 + blocks, 0), (1 + blocks, 3), 3)
    return street_network(ways)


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

    def test_a_local_bypass_survives_a_pickup_on_the_queued_destination(self):
        graph = district(16, random.Random(3))
        roads = {r["id"]: r for r in graph["roads"]}
        roads["243"]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=510, to_minute=540)]
        roads["252"]["closed"] = [dict(modes=MOTOR, days=[2], from_minute=510, to_minute=540)]
        traffic = frame(graph, row("115", 1800000), row("252", 120000))
        for route in self.routers(graph, traffic):
            for entry in (1, None):
                for via in ([], [at("252", 0.25)]):
                    q = request(graph, "auto", at("115", 0, entry), *via, at("252", 1), reroute=True)
                    expected = route(dict(q, blocked=[dict(road="243")]))
                    actual = route(q)
                    self.assertEqual(actual, expected)
                    self.assertEqual(actual["traffic"]["penalty_ms"], 1920000)
                    self.assertTrue(route.stats["scheduled"])
                    self.assertLess(route.stats["settled"], 1000)

    def test_a_slow_open_bridge_is_as_good_as_explicitly_blocking_the_closed_one(self):
        graph = district(16, random.Random(3))
        roads = graph["roads"]
        crossings = [
            r
            for r in roads
            if r["shape"][0][0] == point(4, 0)[0] and r["shape"][-1][0] == point(5, 0)[0]
        ]
        near, far = crossings[0], crossings[-1]
        near["closed"] = [dict(modes=MOTOR, days=[1], from_minute=510, to_minute=540)]
        barrier = [dict(road=r["id"]) for r in crossings[1:-1]]
        q = request(graph, "auto", at("0", 0, 1), at(roads[-1]["id"], 1), blocked=barrier, reroute=True)
        for queue in (240_000, 5_400_000):
            packet = frame(graph, row("0", 1_800_000), row(far["id"], queue))
            for route in self.routers(graph, packet):
                control = route(dict(q, blocked=barrier + [dict(road=near["id"])]))
                self.assertIn(far["id"], [s["road"] for s in control["steps"]])
                self.assertEqual(route(q), control)
                self.assertLess(route.stats["settled"], 20_000)

    def test_all_approaches_close_even_with_unrelated_calendars(self):
        closure = [dict(modes=["auto"], days=[1], from_minute=510, to_minute=540)]
        tomorrow = [dict(modes=["auto"], days=[2], from_minute=510, to_minute=540)]
        for gate in ("turn", "approach", "lane", "waypoint"):
            graph = district(9, random.Random(3))
            roads = graph["roads"]
            goal = roads[-1]["id"]
            for r in roads:
                r["closed"] = tomorrow
                for channel in r["lanes"]:
                    for movement in channel["to"]:
                        if movement["road"] == goal:
                            if gate == "turn":
                                movement["closed"] = closure
                            elif gate == "approach":
                                r["closed"] = closure
            if gate == "lane":
                for channel in roads[-1]["lanes"]:
                    channel["closed"] = closure
            stops = [at("0", 0, 1), at(goal, 1)]
            if gate == "waypoint":
                stops.insert(1, at("10", 0.5))
                roads[10]["closed"] = closure
            q = request(graph, "auto", *stops, reroute=True)
            for route in self.routers(graph, frame(graph, row("0", 1_800_000))):
                with self.subTest(gate=gate):
                    self.assertEqual(route(q), {"error": "traffic_conflict"})
            for route in self.routers(graph, frame(graph)):
                self.assertIn("steps", route(q))

    def test_queue_sweeps_over_every_possible_destination_arrival(self):
        for size in (4, 6, 9, 16):
            graph = district(size, random.Random(3))
            goal = graph["roads"][-1]
            goal["closed"] = [dict(modes=["auto"], days=[1], from_minute=510, to_minute=540)]
            q = request(graph, "auto", at("0", 0, 1), at(goal["id"], 1))
            for route in self.routers(graph, frame(graph, row("0", 1800000))):
                self.assertEqual(route(dict(q, arrive_by=MONDAY + 3600)), {"error": "traffic_conflict"})
                self.assertEqual(route(q), {"error": "traffic_conflict"})
                moving = request(graph, "auto", at("0"), at(goal["id"], 1), reroute=True)
                self.assertEqual(route(moving), {"error": "traffic_conflict"})
            for route in self.routers(graph, frame(graph, row("0", 60000))):
                self.assertIn("steps", route(q))

    def test_turnarounds_at_every_junction_do_not_extend_the_arrival_window(self):
        data = district(9, random.Random(3))
        roads = data["roads"]
        opposite = {(tuple(r["shape"][1]), tuple(r["shape"][0])): r["id"] for r in roads}
        for r in roads:
            channel = r["lanes"][0]
            channel["to"].append(turn(opposite[tuple(map(tuple, r["shape"]))], "uturn"))
            channel["arrows"].append("uturn")
        q = request(data, "auto", at("0", 0, 1), at(roads[-1]["id"], 1), reroute=True)
        for start, penalties, error in [
            (480, [], "no_route"),
            (510, [row("0", 1800000)], "traffic_conflict"),
        ]:
            roads[-1]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=start, to_minute=540)]
            for route in self.routers(data, frame(data, *penalties)):
                self.assertEqual(route(q), {"error": error})

    def test_expiry_during_a_required_detour_is_reported_as_stale(self):
        data = parallel_avenues(True)
        data["valid_until"] = MONDAY + 180
        goal = next(r for r in data["roads"] if r["id"] == "goal")
        goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=491)]
        q = request(data, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
        for route in self.routers(data, frame(data)):
            self.assertEqual(route(q), {"error": "stale_survey"})

    def test_slow_avenue_is_a_distinct_approach_even_with_five_cross_streets(self):
        for reversal in (False, True):
            for jam in (False, True):
                graph = parallel_avenues(reversal)
                goal = next(r for r in graph["roads"] if r["id"] == "goal")
                goal["closed"] = [
                    dict(modes=MOTOR, days=[1], from_minute=490 if jam else 480, to_minute=491)
                ]
                q = request(graph, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
                packet = frame(graph, row("start", 600000)) if jam else frame(graph)
                for route in self.routers(graph, packet):
                    result = route(q)
                    self.assertEqual(
                        [s["road"] for s in result["steps"]],
                        ["start", "up0", "side0", "side1", "side2", "side3", "down4", "end", "goal"],
                    )
                    self.assertEqual(result["time_ms"], 797218)
                    self.assertEqual(result["traffic"]["penalty_ms"], 600000 if jam else 0)
                    earlier = route(dict(q, arrive_by=MONDAY + 650))
                    self.assertEqual(earlier, {"error": "traffic_conflict" if jam else "no_route"})

    def test_a_missing_side_street_does_not_break_a_continuous_avenue(self):
        for reverse in (False, True):
            for missing in ((1,), (2,), (1, 2, 3)):
                graph = parallel_avenues(reverse, missing=missing)
                goal = next(r for r in graph["roads"] if r["id"] == "goal")
                goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=491)]
                q = request(graph, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
                for route in self.routers(graph, frame(graph)):
                    with self.subTest(reverse=reverse, missing=missing):
                        result = route(q)
                        self.assertEqual(result["time_ms"], 797218)
                        self.assertEqual(result, route(dict(q, blocked=[dict(road="fast0")])))

    def test_a_road_closure_directs_approaches_like_a_ban_on_its_entry(self):
        for jam in (False, True):
            blocks, speed = (10, 1) if jam else (4, 2)
            end = blocks + 1
            ways = [
                ("start", (0, 1), (1, 1), 40),
                ("goal", (end + 2, 1), (end + 3, 1), 40),
            ]

            def pair(name, a, b, speed=40):
                ways.extend([(name, a, b, speed), ("back_" + name, b, a, speed)])

            pair("end", (end, 1), (end + 1, 1))
            pair("cut", (end + 1, 1), (end + 2, 1))
            pair("west", (end + 1, 1), (end + 1, 0))
            pair("south", (end + 1, 0), (end + 2, 0))
            pair("east", (end + 2, 0), (end + 2, 1))
            pair("up", (1, 1), (1, 2))
            pair("down", (end, 2), (end, 1))
            for i in range(1, end):
                pair(f"fast{i}", (i, 1), (i + 1, 1), 60)
                pair(f"side{i}", (i, 2), (i + 1, 2), speed)
            for place in ("turn", "lane", "road"):
                graph = street_network(ways)
                streets = {r["id"]: r for r in graph["roads"]}
                start, stop = (510, 540) if jam else (480, 491)
                streets["goal"]["closed"] = [
                    dict(modes=MOTOR, days=[1], from_minute=start, to_minute=stop)
                ]
                approach = streets["end"]["lanes"][0]
                entry = next(m for m in approach["to"] if m["road"] == "cut")
                cut = streets["cut"]
                target = {"turn": entry, "road": cut, "lane": cut["lanes"][0]}[place]
                q = request(graph, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
                for until in (1440,) if jam else (495, 1440):
                    target["closed"] = [dict(modes=MOTOR, days=[1], from_minute=0, to_minute=until)]
                    packet = frame(graph, row("start", 1800000)) if jam else frame(graph)
                    for route in self.routers(graph, packet):
                        with self.subTest(jam=jam, place=place, until=until):
                            expected = route(dict(q, blocked=[dict(road="cut")]))
                            self.assertEqual(expected["time_ms"], 3817297 if jam else 828577)
                            self.assertEqual(route(q), expected)

    def test_slow_avenue_survives_a_pickup_a_bend_or_a_required_lane_change(self):
        for case in ("pickup", "pickup_uturns", "bend", "change"):
            data = parallel_avenues(case in ("pickup_uturns", "change"))
            streets = {r["id"]: r for r in data["roads"]}
            streets["goal"]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=491)]
            via = []
            if case == "bend":
                junction = point(3, 2)
                bend = [junction[0], round(junction[1] + 0.00022, 6)]
                for street in streets.values():
                    street["shape"] = [bend if p == junction else p for p in street["shape"]]
                for start, end, arrow in [
                    ("side1", "side2", "slight_right"),
                    ("backside2", "backside1", "slight_left"),
                ]:
                    approach = streets[start]["lanes"][0]
                    next(m for m in approach["to"] if m["road"] == end)["turn"] = arrow
                    approach["arrows"] = sorted({m["turn"] for m in approach["to"]})
            elif case == "change":
                streets["side1"]["lanes"].insert(0, lane(MOTOR, change_right=[[0, 1]]))
            else:
                via = [at("side1", 0.5)]
            q = request(data, "auto", at("start", 0, 1), *via, at("goal", 1), reroute=True)
            for route in self.routers(data, frame(data)):
                with self.subTest(case=case):
                    control = route(dict(q, blocked=[dict(road=f"fast{i}") for i in range(4)]))
                    result = route(q)
                    self.assertEqual(result, control)
                    path = ["start", "up0", "side0", "side1", "side2", "side3", "down4", "end", "goal"]
                    if via:
                        path.insert(3, "side1")
                    self.assertEqual([s["road"] for s in result["steps"]], path)

    def test_far_bridge_is_an_approach_even_when_the_near_bridge_is_open(self):
        for blocks in (3, 5):
            data = bridges(blocks)
            goal = next(r for r in data["roads"] if r["id"] == "goal")
            goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=488)]
            q = request(data, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
            for route in self.routers(data, frame(data)):
                control = route(dict(q, blocked=[dict(road="near"), dict(road="backnear")]))
                result = route(q)
                self.assertEqual(result, control)
                self.assertIn("far", [s["road"] for s in result["steps"]])
                self.assertEqual(len(result["steps"]), 2 * blocks + 3)
                self.assertGreaterEqual(result["time_ms"] - result["steps"][-1]["time_ms"], 480_000)

    def test_cannot_switch_back_and_forth_to_delay_arrival(self):
        data = parallel_avenues(False, blocks=3)
        goal = next(r for r in data["roads"] if r["id"] == "end")
        goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=487)]
        q = request(data, "auto", at("start", 0, 1), at("end", 1), reroute=True)
        for route in self.routers(data, frame(data)):
            result = route(q)
            self.assertEqual(
                [s["road"] for s in result["steps"]],
                ["start", "up0", "side0", "side1", "side2", "down3", "end"],
            )

    def test_turnaround_recovers_access_only_when_the_direct_turn_is_unavailable(self):
        ways = [
            ("start", (0, 1), (1, 1), 40),
            ("main", (1, 1), (2, 1), 60),
            ("return", (2, 1), (1, 1), 60),
            ("fast", (2, 1), (3, 1), 60),
            ("goal", (3, 1), (4, 1), 40),
            ("south", (1, 1), (1, 0), 20),
            ("old", (1, 0), (3, 0), 2),
            ("north", (3, 0), (3, 1), 40),
        ]
        for case in ("absent", "sign", "blocked", "open"):
            data = street_network(ways, reversal=True)
            streets = {r["id"]: r for r in data["roads"]}
            streets["goal"]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=486)]
            start = streets["start"]["lanes"][0]
            link = next(m for m in start["to"] if m["road"] == "south")
            q = request(data, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
            if case == "absent":
                streets["start"]["lanes"] = [lane(MOTOR, turn("main"))]
            elif case == "blocked":
                q["blocked"] = [dict(road="start", lane=1, to="south", to_lane=1)]
            elif case == "sign":
                link["closed"] = [dict(modes=MOTOR, days=[1], from_minute=420, to_minute=600)]
            for route in self.routers(data, frame(data)):
                with self.subTest(case=case):
                    steps = route(q)["steps"]
                    recovery = [] if case == "open" else ["main", "return"]
                    self.assertEqual(
                        [s["road"] for s in steps], ["start", *recovery, "south", "old", "north", "goal"]
                    )

    def test_a_sign_elsewhere_cannot_authorize_a_waiting_tour(self):
        data = district(9, random.Random(3))
        roads = {r["id"]: r for r in data["roads"]}
        q = request(data, "auto", at("105", 0, 1), at("173", 1), reroute=True)
        with self.subTest(case="open"):
            for route in self.routers(data, frame(data)):
                self.assertEqual([s["road"] for s in route(q)["steps"]], ["105", "139", "173"])
        for end in (482, 483, 484):
            roads["173"]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=end)]
            for route in self.routers(data, frame(data)):
                self.assertEqual(route(q), {"error": "no_route"})
                turn_ban = dict(road="67", lane=1, to="100", to_lane=1)
                self.assertEqual(route(dict(q, blocked=[turn_ban])), {"error": "no_route"})

        del roads["173"]["closed"]
        roads["287"]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=510, to_minute=540)]
        q = request(data, "auto", at("0", 0, 1), at("287", 1), reroute=True)
        for source, dest in [("44", "51"), ("162", "195"), ("225", "190")]:
            moves = (m for channel in roads[source]["lanes"] for m in channel["to"])
            turn_sign = next(m for m in moves if m["road"] == dest)
            turn_sign["closed"] = [dict(modes=MOTOR, days=[1], from_minute=420, to_minute=600)]
        for route in self.routers(data, frame(data, row("0", 1_800_000))):
            self.assertEqual(route(q), {"error": "traffic_conflict"})

    def test_a_slow_lane_cannot_buy_time_for_a_faster_lane(self):
        data = district(9, random.Random(3))
        origin = data["roads"][0]["shape"][0]
        feeder = road(
            "feeder",
            [[origin[0], round(origin[1] - 0.005, 6)], origin],
            [lane(MOTOR, turn("0"), speed_kph=60), lane(MOTOR, change_left=[[0, 1]], speed_kph=1)],
            speed_kph=60,
        )
        for vertex in data["coverage"][0][:2]:
            vertex[1] -= 0.006
        goal = data["roads"][-1]
        data["roads"].append(feeder)
        goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=510)]
        for route in self.routers(data, frame(data)):

            def travel(number):
                return route(
                    request(data, "auto", at("feeder", 0, number), at(goal["id"], 1), reroute=True)
                )

            self.assertEqual(travel(1), {"error": "no_route"})
            self.assertGreater(travel(2)["time_ms"], 1_800_000)
            self.assertEqual(travel(None), {"error": "lane_required"})

    def test_reopening_does_not_justify_a_tour_across_the_grid(self):
        # The destination or its only approach is closed. Neither needs a tour after reopening.
        for seed, mode, start, end, gate, minute, elapsed in [
            (11049, "motorcycle", at("7", 0.3, 2), at("167", 1, 1), 163, 480, 43),
            (11224, "bus", at("41", 0.3), at("98", 0.4, 1), 98, 482, 47),
        ]:
            with self.subTest(mode=mode):
                data = district(7, random.Random(seed))
                if mode == "bus":
                    del data["roads"][41]["lanes"][1]["change_left"]
                data["roads"][gate]["closed"] = [
                    dict(modes=MOTOR, days=[1], from_minute=minute, to_minute=486)
                ]
                for offset in (elapsed, 360):
                    q = request(data, mode, start, end, departure=MONDAY + offset, reroute=True)
                    for route in self.routers(data, frame(data, now=NOW + offset * 1000)):
                        if offset < 360:
                            self.assertEqual(route(q), {"error": "no_route"})
                        else:
                            self.assertLess(route(q)["time_ms"], 200_000)

    def test_unavoidable_queue_on_the_last_road_preserves_the_legal_bypass(self):
        data = district(6, random.Random(11348))

        def lanes(i):
            return data["roads"][i]["lanes"]

        def ban(start, end):
            return [dict(modes=MOTOR, days=[1], from_minute=480 + start, to_minute=480 + end)]

        lanes(53)[0]["closed"] = ban(2, 6)
        lanes(73)[0]["closed"] = ban(0, 15)
        lanes(104)[1]["closed"] = ban(1, 15)
        lanes(64)[1]["to"][1]["closed"] = ban(0, 6)
        lanes(75)[0]["to"][0]["closed"] = ban(0, 4)
        lanes(89)[0]["to"][1]["closed"] = ban(0, 15)
        lanes(95)[1]["to"][1]["closed"] = ban(0, 3)
        lanes(61)[0]["speed_kph"] = lanes(92)[1]["speed_kph"] = 25
        lanes(97)[1]["speed_kph"] = 10
        q = request(data, "auto", at("61", 0, 2), at("15", 1), departure=MONDAY + 15, reroute=True)
        approach = [row("31", 140_000), row("59", 40_000), row("93", 140_000)]
        for penalty in (0, 140_000):
            charges = [row("15", penalty), *approach] if penalty else approach
            for route in self.routers(data, frame(data, *charges)):
                reply = route(q)
                self.assertEqual(reply["weight_ms"], 232_100 + penalty)
                self.assertEqual(reply["traffic"]["penalty_ms"], 40_000 + penalty)
                self.assertEqual(
                    [s["road"] for s in reply["steps"]],
                    "61 83 104 106 109 112 115 119 103 81 59 37 15".split(),
                )
                self.assertLess(route.stats["settled"], 20_000)

    def test_a_larger_map_cannot_buy_time_by_leaving_the_neighbourhood(self):
        graph = district(25, random.Random(3))
        roads = {(tuple(r["shape"][0]), tuple(r["shape"][-1])): r for r in graph["roads"]}
        first = roads[tuple(point(2, 2)), tuple(point(2, 3))]
        goal = roads[tuple(point(4, 5)), tuple(point(5, 5))]
        goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=488)]
        q = request(graph, "auto", at(first["id"], 0, 1), at(goal["id"], 1))
        for route in self.routers(graph, frame(graph)):
            self.assertEqual(route(q), {"error": "no_route"})
        for route in self.routers(graph, frame(graph, now=NOW + 480000)):
            reopened = route(dict(q, departure=MONDAY + 480))
            self.assertLess(reopened["time_ms"], 120000)

        # The first unavoidable queue can start beyond the origin.
        entrance = road("feeder", [point(2, 1), point(2, 2)], [lane(MOTOR, turn(first["id"]))])
        graph["roads"].append(entrance)
        goal["closed"][0]["from_minute"] = 485
        moving = request(graph, "auto", at("feeder", 0, 1), at(goal["id"], 1), reroute=True)
        for route in self.routers(graph, frame(graph, row(first["id"], 360_000))):
            self.assertEqual(route(moving), {"error": "traffic_conflict"})

    def test_parallel_exits_after_a_slow_approach_keep_both_cost_and_clock(self):
        for case in ("change", "scheduled", "traffic"):
            graph = parallel_avenues(True, blocks=2)
            streets = {r["id"]: r for r in graph["roads"]}
            goal = streets["goal"]
            a, b = goal["shape"]
            bend = point(4.5, 1.05)
            goal["shape"] = [b, point(6, 1)]
            goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=485)]
            end = streets["end"]
            end["lanes"] = (
                [lane(MOTOR, turn("wide"), change_right=[[0, 1]]), lane(MOTOR, turn("narrow"))]
                if case == "change"
                else [lane(MOTOR, turn("wide"), turn("narrow"))]
            )
            graph["roads"].append(road("return", [a, end["shape"][0]], [lane(MOTOR, turn("backfast1"))]))
            for name, shape, speed in [("wide", [a, bend, b], 55), ("narrow", [a, b], 60)]:
                arm = road(
                    name,
                    shape,
                    [lane(MOTOR, turn("goal"), turn("back" + name, "uturn"))],
                    speed_kph=speed,
                )
                if name == "narrow" and case != "change":
                    begin, end_min = (490, 495) if case == "traffic" else (483, 490)
                    arm["closed"] = [dict(modes=MOTOR, days=[1], from_minute=begin, to_minute=end_min)]
                graph["roads"].extend(
                    [arm, road("back" + name, shape[::-1], [lane(MOTOR, turn("return"))])]
                )
            graph = survey(graph["roads"])
            penalties = [row("side1", 300000)] if case == "traffic" else []
            q = request(graph, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
            for route in self.routers(graph, frame(graph, *penalties)):
                with self.subTest(case=case):
                    result = route(q)
                    self.assertEqual(result["steps"][-2]["road"], "wide")
                    self.assertEqual(
                        result["weight_ms"], route(dict(q, blocked=[dict(road="narrow")]))["weight_ms"]
                    )
                    self.assertEqual(result["traffic"]["penalty_ms"], 300000 if penalties else 0)
                    if case == "change":
                        other = route(dict(q, blocked=[dict(road="wide")]))
                        self.assertLess(other["time_ms"], result["time_ms"])
                        self.assertLess(result["weight_ms"], other["weight_ms"])

    def test_a_quick_arrival_before_closing_cannot_hide_a_better_route_after_reopening(self):
        for kind, speed, opening, expected in [
            ("queue", 30, 2, 143793),
            ("cycleway", 20, 3, 215682),
            ("unknown", 15, 4, 360091),
        ]:
            for closed_from in (0, opening - 1):
                graph, packet, q, path = winding_approach(kind, speed, closed_from, opening)
                for route in self.routers(graph, packet):
                    with self.subTest(kind=kind, closed_from=closed_from):
                        result = route(q)
                        self.assertIn("weight_ms", result)
                        self.assertEqual(result["weight_ms"], expected)
                        self.assertGreaterEqual(result["time_ms"], opening * 60000)
                        self.assertEqual([s["road"] for s in result["steps"]], path)

    def test_a_safer_walk_to_a_pickup_preserves_the_next_approach(self):
        ways = [("lead", (-2, 1), (-1, 1), 5), ("goal", (3, 1), (4, 1), 5)]
        for name, a, b in [
            ("cross", (-1, 1), (0, 1)),
            ("first", (-1, 1), (-1, 0.9)),
            ("middle", (-1, 0.9), (0, 0.9)),
            ("last", (0, 0.9), (0, 1)),
            ("pickup", (0, 1), (1, 1)),
            ("fast0", (1, 1), (2, 1)),
            ("fast1", (2, 1), (3, 1)),
            ("up0", (1, 1), (1, 2)),
            ("up1", (2, 1), (2, 2)),
            ("up2", (3, 1), (3, 2)),
            ("side0", (1, 2), (2, 2)),
            ("side1", (2, 2), (3, 2)),
        ]:
            speed = 1 if name.startswith("side") else 5
            ways.extend([(name, a, b, speed), ("back" + name, b, a, speed)])
        graph = street_network(ways, True)
        for r in graph["roads"]:
            r["lanes"][0]["access"] = ["pedestrian"]
            if r["id"] == "cross":
                r["flags"] = ["uncontrolled"]
            if r["id"] == "goal":
                r["closed"] = [dict(modes=["pedestrian"], days=[1], from_minute=480, to_minute=492)]
        q = request(
            graph, "pedestrian", at("lead", 0, 1), at("pickup", 0.5), at("goal", 1), reroute=True
        )
        for route in self.routers(graph, frame(graph)):
            result = route(q)
            self.assertEqual(
                result["weight_ms"], route(dict(q, blocked=[dict(road="cross")]))["weight_ms"]
            )
            self.assertEqual([s["road"] for s in result["steps"]][1:4], ["first", "middle", "last"])
            fast = route(dict(q, blocked=[dict(road="first")]))
            self.assertGreater(result["time_ms"], fast["time_ms"])
            self.assertLess(result["weight_ms"], fast["weight_ms"])

    def test_a_clear_lane_can_require_a_turnaround_under_traffic(self):
        turn_ban = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=481)]
        crossing_ban = [dict(modes=MOTOR, days=[1], from_minute=481, to_minute=485)]
        mid = [B[0], round(B[1] + 0.002, 6)]
        for detour in (False, True):
            options = [turn("back", "uturn", delay_s=60)]
            if detour:
                options.append(turn("slow", "left"))
            streets = [
                road(
                    "in",
                    [A, B],
                    [
                        lane(MOTOR, *options, change_right=[[0, 1]]),
                        lane(MOTOR, closed=crossing_ban, change_right=[[0, 1]]),
                        lane(MOTOR, turn("side", closed=turn_ban)),
                    ],
                ),
                road("back", [B, A], [lane(MOTOR, turn("in", "uturn", 3))]),
                road("side", [B, C], [lane(MOTOR, turn("end"))]),
                road("end", [C, D], [lane(MOTOR)]),
            ]
            if detour:
                streets.append(
                    road("slow", [B, mid, C], [lane(MOTOR, turn("end", "left"))], speed_kph=1)
                )
            graph = survey(streets)
            q = request(graph, "auto", at("in", 0, 1), at("end" if detour else "side", 1))
            for route in self.routers(graph, frame(graph, row("in", 60_000))):
                result = route(q)
                self.assertEqual(result["weight_ms"], 277335 if detour else 269868)
                self.assertEqual([s["road"] for s in result["steps"][:4]], ["in", "back", "in", "side"])
                other = route(dict(q, blocked=[dict(road="in", lane=2)]))
                self.assertEqual(result["weight_ms"], other["weight_ms"])
                self.assertEqual(result["traffic"]["penalty_ms"], 120000)

    def test_a_through_lane_can_lead_to_a_turn_pocket_one_block_ahead(self):
        data = parallel_avenues(False)
        streets = {r["id"]: r for r in data["roads"]}
        streets["goal"]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=491)]
        streets["side1"]["lanes"] = [
            lane(MOTOR, turn("side2"), turn("down2", "right"), change_right=[[0, 1]]),
            lane(MOTOR, turn("side2", lane=2), turn("down2", "right")),
        ]
        streets["side2"]["lanes"] = [
            lane(MOTOR, turn("down3", "right")),
            lane(MOTOR, turn("side3"), turn("down3", "right")),
        ]
        q = request(data, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
        for route in self.routers(data, frame(data)):
            result = route(q)
            self.assertEqual(result["weight_ms"], 798718)
            steps = {s["road"]: s for s in result["steps"]}
            self.assertEqual((steps["side1"]["entry_lane"], steps["side1"]["exit_lane"]), (1, 2))
            self.assertEqual(steps["side2"]["entry_lane"], 2)

    def test_unused_crossings_do_not_break_the_avenue(self):
        for side in ("up1", "down3", "signal", "one_way"):
            data = parallel_avenues(False, blocks=5 if side == "one_way" else 4)
            streets = {r["id"]: r for r in data["roads"]}
            penalties = []
            begin, end = 480, 491
            if side == "one_way":
                end = 495
                data["roads"].remove(streets["down3"])
                for r in data["roads"]:
                    for channel in r["lanes"]:
                        moves = [m for m in channel["to"] if m["road"] != "down3"]
                        channel.update(lane(MOTOR, *moves))
            elif side == "signal":
                for m in streets["down3"]["lanes"][0]["to"]:
                    m["delay_s"] = 30
            else:
                begin = 490
                penalties = [row("start", 600000), row(side, 30000)]
            streets["goal"]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=begin, to_minute=end)]
            q = request(data, "auto", at("start", 0, 1), at("goal", 1), reroute=True)
            for route in self.routers(data, frame(data, *penalties)):
                with self.subTest(side=side):
                    result = route(q)
                    self.assertEqual(result["time_ms"], 984013 if side == "one_way" else 797218)
                    self.assertEqual(result["traffic"]["penalty_ms"], 600000 if penalties else 0)
                    self.assertEqual(
                        result["weight_ms"], route(dict(q, blocked=[dict(road="fast0")]))["weight_ms"]
                    )

    def test_a_continuous_winding_two_way_bypass_survives_a_pickup(self):
        for pickup in (False, True):
            ways = [
                ("start", (0, 0), (1, 0), 40),
                ("fast", (1, 0), (2, 0), 60),
                ("reverse", (2, 0), (1, 0), 60),
                ("goal", (2, 0), (3, 0), 40),
            ]
            height = 2 if pickup else 3
            points = [(1, i) for i in range(height + 1)] + [(2, i) for i in reversed(range(height + 1))]
            for i, (a, b) in enumerate(zip(points, points[1:])):
                speed = 5 if pickup else 4
                ways.extend([(f"pass{i}", a, b, speed), (f"return{i}", b, a, speed)])
            if pickup:
                ways.append(("lead", (-4, 0), (0, 0), 10))
            data = street_network(ways, reversal=True)
            goal = next(r for r in data["roads"] if r["id"] == "goal")
            goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=488)]
            stops = [at("lead", 0, 1), at("start", 0.5)] if pickup else [at("start", 0, 1)]
            q = request(data, "auto", *stops, at("goal", 1), reroute=True)
            for route in self.routers(data, frame(data)):
                result = route(q)
                self.assertEqual(result["weight_ms"], 595110 if pickup else 772582)
                self.assertEqual(
                    result, route(dict(q, blocked=[dict(road="fast"), dict(road="reverse")]))
                )

    def test_traffic_can_block_the_lane_change_but_not_the_required_return(self):
        ban = [dict(modes=MOTOR, days=[1], from_minute=481, to_minute=485)]
        graph = survey(
            [
                road(
                    "in",
                    [A, B],
                    [
                        lane(MOTOR, turn("back", "uturn"), change_right=[[0, 1]]),
                        lane(MOTOR, closed=ban, change_right=[[0, 1]]),
                        lane(MOTOR, turn("side")),
                    ],
                ),
                road("back", [B, A], [lane(MOTOR, turn("in", "uturn", 3))]),
                road("side", [B, C], [lane(MOTOR)]),
            ]
        )
        q = request(graph, "auto", at("in", 0, 1), at("side", 1))
        for route in self.routers(graph, frame(graph, row("in", 60000))):
            answer = route(q)
            self.assertEqual([s["road"] for s in answer["steps"]], ["in", "back", "in", "side"])
            self.assertEqual(answer["traffic"]["penalty_ms"], 120000)

    def test_an_independent_approach_can_reach_the_destination_after_reopening(self):
        graph = district(9, random.Random(3))
        first, goal = graph["roads"][0], graph["roads"][-1]
        goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=510, to_minute=540)]
        # A slow pass connects the first junction to the final left turn.
        first["lanes"][0]["to"].append(turn("pass"))
        graph["roads"].append(
            road(
                "pass",
                [first["shape"][-1], point(0, 2), point(8, 7), goal["shape"][0]],
                [lane(MOTOR, turn(goal["id"], "left"))],
                speed_kph=1,
            )
        )
        q = request(graph, "auto", at("0", 0, 1), at(goal["id"], 1), reroute=True)
        for route in self.routers(graph, frame(graph, row("0", 1800000))):
            result = route(q)
            self.assertIn("steps", result)
            self.assertEqual([s["road"] for s in result["steps"]], ["0", "pass", goal["id"]])
            self.assertGreaterEqual(result["time_ms"], 3600000)
            self.assertEqual(result["traffic"]["penalty_ms"], 1800000)
            self.assertEqual(route(dict(q, blocked=[dict(road="pass")])), {"error": "traffic_conflict"})
            self.assertEqual(route(dict(q, arrive_by=MONDAY + 3600)), {"error": "traffic_conflict"})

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
