"""Search on busy grids with an opening before the goal or a binding deadline."""

import json
import random
import sys
import tempfile
import unittest
from pathlib import Path

from common import ALL, MONDAY, MOTOR, Engine, at, lane, request, road, survey, turn
from cycles import exits, grid, streets
from dense import district


def closure(minutes):
    return [dict(modes=MOTOR, days=[1], from_minute=480, to_minute=480 + minutes)]


def point(x, y):
    return [round(44.70 + x * 0.0012, 6), round(41.70 + y * 0.0009, 6)]


def block(name, start, end, *moves, speed=36, **kw):
    return road(name, [point(*start), point(*end)], [lane(MOTOR, *moves)], speed_kph=speed, **kw)


def bridge(size, tail, minutes, turn_only, *, deck_units=1, return_lane=False, last_units=1):
    # Only the outbound bridge leads to the destination. A longer tail cannot help reach it.
    def point(x, y):
        return [round(44.74 + x * 0.001, 6), round(41.73 + y * 0.001, 6)]

    links = [
        ((x, y), (x + dx, y + dy))
        for x in range(size)
        for y in range(size)
        for dx, dy in ((1, 0), (0, 1), (-1, 0), (0, -1))
        if 0 <= x + dx < size and 0 <= y + dy < size
    ]
    stops = [0, -deck_units]
    for i in range(1, tail):
        stops.append(stops[-1] - (last_units if i == tail - 1 else 1))
    crossing = [((1, start), (1, end)) for start, end in zip(stops, stops[1:])]
    links.extend(crossing)
    if return_lane:
        links.extend((end, start) for start, end in crossing)
    names = {edge: f"r{i}" for i, edge in enumerate(links)}
    outgoing = {}
    for u, v in links:
        outgoing.setdefault(u, []).append(v)
    speeds = (36, 30, 24, 18, 27, 33, 21)
    delays = (0, 7, 3, 11, 5, 2, 13, 17)
    deck, goal = crossing[0], crossing[-1]
    roads = []
    for i, (u, v) in enumerate(links):
        dx, dy = v[0] - u[0], v[1] - u[1]
        exits = []
        for j, w in enumerate(outgoing.get(v, [])):
            ex, ey = w[0] - v[0], w[1] - v[1]
            dot = dx * ex + dy * ey
            if dot < 0:
                if (u, v) == goal and w == u:
                    exits.append(turn(names[v, w], "uturn"))
                continue
            kind = "through" if dot else "left" if dx * ey > dy * ex else "right"
            crossing = turn(names[v, w], kind, delay_s=delays[(i * 5 + j * 3) % len(delays)])
            if turn_only and (v, w) == deck:
                if u != (0, 0):
                    continue
                crossing["closed"] = closure(minutes)
            exits.append(crossing)
        approach = road(
            names[u, v], [point(*u), point(*v)], [lane(ALL, *exits)], speed_kph=speeds[i % len(speeds)]
        )
        if not turn_only and (u, v) == deck:
            approach["closed"] = closure(minutes)
        roads.append(approach)
    return survey(roads), names, names[goal]


def parallel(size):
    data = district(size, random.Random(3))
    for r in data["roads"]:
        exits = {(m["road"], m["turn"]) for ln in r["lanes"] for m in ln["to"]}
        for i, ln in enumerate(r["lanes"], 1):
            ln["to"] = [turn(dst, kind, lane=i) for dst, kind in sorted(exits)]
            ln["arrows"] = sorted({m["turn"] for m in ln["to"]})
    return data


def crossings(size):
    rng = random.Random(7)
    data = district(size, rng)
    for r in data["roads"]:
        r["flags"] = sorted(
            name
            for name, chance in [("stress", 0.5), ("protected", 0.4), ("uncontrolled", 0.3)]
            if rng.random() < chance
        )
        r["speed_kph"] = rng.choice([15, 20, 25, 36, 42])
    return data


def timed_pickups(seed):
    rng = random.Random(seed)
    data = district(rng.randrange(3, 10), rng)
    for r in data["roads"]:
        r["speed_kph"] = rng.choice([20, 30, 36, 45, 50])
        if rng.random() < 0.2:
            r["lanes"][1]["speed_kph"] = rng.randrange(3, 19)
        r["flags"] = [
            name
            for name, chance in [("uncontrolled", 0.35), ("stress", 0.4), ("protected", 0.3)]
            if rng.random() < chance
        ]
        if rng.random() < 0.035:
            r["closed"] = [dict(modes=ALL, days=[1], from_minute=481, to_minute=482)]
    return data


def signal_grid(seed, *, small=False):
    """Staggered lights, lane transfers and independent road, lane and turn closures."""
    rng = random.Random(seed)
    chance = rng.choice([0.06, 0.12] if small else [0.06, 0.12, 0.25])
    edges = streets(rng, rng.choice([3, 3, 4] if small else [3, 4, 5]), 0.85)
    widths = [rng.choice([1, 2, 2, 3]) for _ in edges]

    def point(x, y):
        return [round(44.74 + x * 0.0012, 6), round(41.73 + y * 0.0012, 6)]

    def schedule(item, probability):
        if rng.random() < probability:
            start = 480 + rng.randint(0, 5)
            item["closed"] = [
                dict(modes=ALL, days=[1], from_minute=start, to_minute=start + rng.choice([1, 1, 2, 3]))
            ]

    roads = []
    for i, (u, v) in enumerate(edges):
        signals, lanes = {}, []
        for k in range(1, widths[i] + 1):
            movements = []
            for j, kind in exits(edges, u, v):
                if rng.random() >= (0.4 if kind == "uturn" else 0.75):
                    continue
                if rng.random() < 0.8:
                    delay = signals.setdefault(j, rng.choice([0, 0, 7, 30, 60]))
                else:
                    delay = rng.choice([0, 5, 40])
                target = min(widths[j], k) if rng.random() < 0.7 else rng.randint(1, widths[j])
                movements.append(turn(f"r{j}", kind, lane=target, delay_s=delay))
            path = lane(ALL, *movements)
            for side, present in [("left", k > 1), ("right", k < widths[i])]:
                if present and rng.random() < 0.8:
                    path[f"change_{side}"] = [rng.choice([[0, 1], [0.4, 1], [0, 0.55]])]
            if rng.random() < 0.25:
                path["speed_kph"] = rng.choice([4, 9, 20])
            lanes.append(path)
        speed = rng.choice([20, 36])
        flags = ["protected"] + (["uncontrolled"] if rng.random() < 0.45 else [])
        roads.append(road(f"r{i}", [point(*u), point(*v)], lanes, speed_kph=speed, flags=flags))
    for segment in roads:
        schedule(segment, chance)
        for path in segment["lanes"]:
            schedule(path, chance / 2)
            for move in path["to"]:
                schedule(move, chance / 2)
    return survey(roads)


class Limits(unittest.TestCase):
    def routers(self, data):
        with tempfile.TemporaryDirectory() as tmp:
            file = Path(tmp) / "roads.json"
            file.write_text(json.dumps(data, separators=(",", ":")))
            for flags in ((), ("--prepare-once",)):
                with Engine(EXE, file, *flags, "--stats") as route:
                    yield route

    def test_long_roads_after_a_bridge_never_license_a_waiting_tour(self):
        for turn_only, minutes in [(True, 6), (True, 8), (False, 7), (False, 10)]:
            for tail in (2, 40):
                with self.subTest(turn_only=turn_only, minutes=minutes, tail=tail):
                    data, names, goal = bridge(8, tail, minutes, turn_only)
                    for route in self.routers(data):
                        for origin in [((0, 0), (1, 0)), ((4, 4), (3, 4))]:
                            q = request(data, "auto", at(names[origin]), at(goal, 1))
                            self.assertEqual(route(q), {"error": "no_route"})
                            opened = route(dict(q, departure=MONDAY + minutes * 60))
                            self.assertEqual(opened["steps"][-1]["road"], goal)

    def test_a_closed_deck_and_its_return_lane_cannot_extend_the_approach(self):
        for options in [dict(deck_units=24), dict(last_units=12, return_lane=True)]:
            data, names, goal = bridge(8, 3, 10, False, **options)
            for route in self.routers(data):
                q = request(data, "auto", at(names[(0, 0), (1, 0)]), at(goal, 1))
                self.assertEqual(route(q), {"error": "no_route"})
                self.assertEqual(route(dict(q, departure=MONDAY + 600))["steps"][-1]["road"], goal)

    def test_a_closed_destination_cannot_extend_the_last_pickup_leg(self):
        data = district(8, random.Random(3))
        roads = data["roads"]
        roads[-1]["closed"] = closure(12)
        stops = [at(roads[len(roads) // 3]["id"], 0.3), at(roads[len(roads) // 2]["id"], 0.5)]
        for route in self.routers(data):
            for origin in (1, None):
                q = request(
                    data,
                    "auto",
                    at("0", 0, origin),
                    *stops,
                    at(roads[-1]["id"], 1),
                    departure=MONDAY + 48,
                    reroute=True,
                )
                self.assertEqual(route(q), {"error": "no_route"})
                self.assertEqual(route(dict(q, departure=MONDAY + 720))["time_ms"], 372723)

    def test_a_sealed_pickup_lane_cannot_shorten_the_open_approach(self):
        points = [(0, 0), (0, 1), (1, 1), (1, 2), (2, 2), (2, 1), (3, 1), (3, 0)]
        turns = ["right", "left", "right", "right", "left", "right", "left"]
        roads = [
            block("origin", (-1, 0), (0, 0), turn("fast"), turn("s0", "left")),
            block("fast", (0, 0), (3, 0), turn("stop"), speed=90),
            road(
                "stop",
                [point(3, 0), point(4, 0)],
                [lane(MOTOR, turn("out1"), closed=closure(6)), lane(MOTOR, turn("out1"))],
                speed_kph=36,
            ),
            block("out1", (4, 0), (5, 0), turn("out2"), speed=12),
            block("out2", (5, 0), (6, 0), turn("out3"), speed=12),
            block("out3", (6, 0), (7, 0), turn("goal"), speed=12),
            block("goal", (7, 0), (8, 0), closed=closure(3)),
        ]
        for i, (a, b, kind) in enumerate(zip(points, points[1:], turns)):
            side = f"side{i}"
            roads.append(block(side, b, (2 * b[0] - a[0], 2 * b[1] - a[1])))
            onward = turn(f"s{i + 1}", kind) if i < 6 else turn("stop", kind, lane=2)
            roads.append(block(f"s{i}", a, b, onward, turn(side), speed=18))
        data = survey(roads)
        for route in self.routers(data):
            results = [
                route(request(data, "auto", at("origin"), at("stop", 0.5, ln), at("goal", 1)))
                for ln in (None, 2)
            ]
            self.assertEqual(results[0], results[1])
            self.assertEqual(results[0]["weight_ms"], 259398)

    def test_two_through_lanes_on_one_street_can_reach_a_gate_at_different_times(self):
        lanes = [lane(MOTOR, turn("mid"), turn("loop", "right"), speed_kph=k) for k in (36, 12)]
        data = survey(
            [
                block("origin", (-1, 0), (0, 0), turn("fast"), turn("up", "left")),
                block("fast", (0, 0), (1, 0), turn("approach"), speed=55),
                block("up", (0, 0), (0, 0.7), turn("across", "right"), speed=18),
                block("across", (0, 0.7), (1, 0.7), turn("down", "right"), speed=18),
                block("down", (1, 0.7), (1, 0), turn("approach", "left"), turn("side"), speed=18),
                block("side", (1, 0), (1, -0.5)),
                block("approach", (1, 0), (2, 0), turn("split"), turn("split", lane=2), speed=8),
                road("split", [point(2, 0), point(3, 0)], lanes, speed_kph=36),
                road(
                    "loop",
                    [point(3, 0), point(3, -1), point(0, -1), point(0, 0)],
                    [lane(MOTOR, turn("up"))],
                ),
                block("mid", (3, 0), (4, 0), turn("gate")),
                block("gate", (4, 0), (5, 0), turn("end"), closed=closure(2)),
                block("end", (5, 0), (6, 0)),
            ]
        )
        q = request(data, "auto", at("origin"), at("end", 1), departure=MONDAY - 10)
        for route in self.routers(data):
            for blocked in ([], [dict(road="split", lane=1)]):
                plan = route(dict(q, blocked=blocked))
                self.assertEqual(plan["weight_ms"], 162522)
                split = plan["steps"][5]
                self.assertEqual((split["road"], split["entry_lane"]), ("split", 2))

    def test_two_lane_changes_can_cost_more_than_the_signal_saves(self):
        # The express road reaches the gate too soon. Both lanes of the avenue reach it in time.
        data = survey(
            [
                block("start", (-1, 0), (0, 0), turn("express"), turn("avenue")),
                block("express", (0, 0), (2, 0), turn("gate"), speed=72),
                road(
                    "avenue",
                    [point(0, 0), point(1, 0)],
                    [
                        lane(MOTOR, turn("exit", delay_s=2), change_right=[[0, 1]]),
                        lane(MOTOR, turn("exit", lane=2)),
                    ],
                    speed_kph=12,
                ),
                road(
                    "exit",
                    [point(1, 0), point(2, 0)],
                    [lane(MOTOR, turn("gate")), lane(MOTOR, change_left=[[0, 1]])],
                    speed_kph=12,
                ),
                block("gate", (2, 0), (3, 0), closed=closure(1)),
            ]
        )
        q = request(data, "auto", at("start", 0, 1), at("gate", 1), reroute=True)
        block_signal = dict(road="avenue", lane=1, to="exit", to_lane=1)
        for route in self.routers(data):
            best = route(q)
            self.assertTrue(route.stats["scheduled"])
            forced = route(dict(q, blocked=[block_signal]))
            for plan in (best, forced):
                self.assertEqual([s["road"] for s in plan["steps"]], ["start", "avenue", "exit", "gate"])
            self.assertEqual(best["weight_ms"], best["time_ms"])
            self.assertEqual(forced["time_ms"] + 2000, best["time_ms"])
            self.assertEqual(forced["weight_ms"], best["weight_ms"] + 1000)
            self.assertEqual([s["exit_lane"] for s in forced["steps"]], [1, 2, 1, 1])

    def test_a_slow_lane_and_an_equivalent_signal_keep_the_same_approach(self):
        a, b, c, d, e = [point(x, 2) for x in range(5)]
        start = point(0, 0)
        for signal, expected in [(0, 109906), (20, 109891)]:
            turns = [turn("link", "right", delay_s=signal), turn("left", "left")]
            inbound = [turn("avenue", lane=2), turn("shortcut", "slight_right")]
            entry = lane(MOTOR, *turns, change_left=[[0, 1]], speed_kph=36 if signal else 18)
            gate = [dict(modes=MOTOR, days=[1], from_minute=470, to_minute=481)]
            roads = [
                road("start", [point(0, -1), start], [lane(MOTOR, *inbound)]),
                road("avenue", [start, a], [lane(MOTOR, *turns, change_right=[[0, 1]]), entry]),
                road(
                    "shortcut",
                    [start, point(0.6, 1), a],
                    [lane(MOTOR, turn("link", "right"), turn("left", "left"))],
                ),
                road("left", [a, point(-1, 2)], [lane(MOTOR)]),
                road("link", [a, b], [lane(MOTOR, turn("direct"), turn("up", "left"))]),
                road("direct", [b, c], [lane(MOTOR, turn("gate"), turn("back", "right"))]),
                road("up", [b, point(1, 3)], [lane(MOTOR, turn("down", "right"))]),
                road(
                    "down",
                    [point(1, 3), point(2, 3), c],
                    [lane(MOTOR, turn("gate", "left"), turn("back"))],
                ),
                road(
                    "back",
                    [c, point(2, 0), start],
                    [lane(MOTOR, turn("avenue", "right", lane=2), turn("shortcut", "right"))],
                ),
                road("gate", [c, d], [lane(MOTOR, turn("goal"))], closed=gate),
                road("goal", [d, e], [lane(MOTOR)]),
            ]
            data = survey([dict(r, speed_kph=36) for r in roads])
            for route in self.routers(data):
                for seconds in (28, 24, 16):
                    q = request(
                        data, "auto", at("start", 0, 1), at("goal", 1), departure=MONDAY - seconds
                    )
                    result = route(q)
                    self.assertEqual(result["time_ms"], expected)
                    self.assertEqual(
                        [step["road"] for step in result["steps"]],
                        ["start", "avenue", "link", "up", "down", "gate", "goal"],
                    )

    def test_parallel_street_can_reach_two_staggered_reopenings(self):
        a, b, c, d, e = [[x, 41.73] for x in (44.74, 44.742411, 44.771338, 44.772784, 44.774231)]
        f, g = [d[0], 41.728921], [d[0], 41.726763]
        for minute in range(10):
            entrance = lane(MOTOR, turn("main"), turn("parallel"))
            data = survey(
                [
                    road("in", [a, b], [entrance, entrance], speed_kph=36),
                    road("main", [b, c], [lane(MOTOR, turn("A"))], speed_kph=36),
                    road("parallel", [b, c], [lane(MOTOR, turn("A"))], speed_kph=16),
                    road(
                        "A",
                        [c, d],
                        [lane(MOTOR, turn("B", "right"), turn("other"))],
                        speed_kph=36,
                        **({"closed": closure(minute)} if minute else {}),
                    ),
                    road("other", [d, e], [lane(MOTOR)]),
                    road("B", [d, f], [lane(MOTOR, turn("end"))], speed_kph=36, closed=closure(8)),
                    road("end", [f, g], [lane(MOTOR)], speed_kph=36),
                ]
            )
            for route in self.routers(data):
                for entry in (1, None):
                    q = request(data, "auto", at("in", 0, entry), at("end", 1), reroute=True)
                    result = route(q)
                    self.assertEqual(result["time_ms"], 608108)
                    self.assertEqual(
                        [s["road"] for s in result["steps"]], ["in", "parallel", "A", "B", "end"]
                    )
                    self.assertEqual(route(dict(q, arrive_by=MONDAY + 609))["time_ms"], 608108)
                    self.assertEqual(route(dict(q, arrive_by=MONDAY + 608)), {"error": "no_route"})

    def test_staggered_reopenings_with_multiple_entrances(self):
        for seed, after, start, end, weight in [
            (70080, 23, "r11", "r7", 433283),
            (70094, 50, "r29", "r8", 389878),
            (70178, 42, "r41", "r39", 511835),
            (70282, 0, "r13", "r14", 309305),
        ]:
            rng = random.Random(seed)
            data = grid(rng, 4, 0.9)
            for r in data["roads"]:
                r.pop("closed", None)
                for channel in r["lanes"]:
                    channel.pop("closed", None)
                    for movement in channel["to"]:
                        movement.pop("closed", None)
                if rng.random() < 0.3:
                    r["closed"] = closure(rng.randint(1, 7))
            for route in self.routers(data):
                q = request(data, "auto", at(start), at(end, 1), departure=MONDAY + after)
                result = route(q)
                self.assertEqual(result["weight_ms"], weight)
                if seed == 70094:
                    self.assertEqual(route(dict(q, blocked=[dict(road="r40")])), result)

    def test_resolving_a_lane_cannot_reset_the_approach(self):
        for size, minutes, expected in [(8, 4, 255366), (10, 5, None), (12, 6, None)]:
            data = parallel(size)
            end = data["roads"][-1]
            end["closed"] = closure(minutes)
            for route in self.routers(data):
                for origin in (None, 1, 2):
                    q = request(data, "auto", at("0", 0, origin), at(end["id"], 1), reroute=True)
                    result = route(q)
                    if expected:
                        self.assertIn("weight_ms", result)
                        self.assertEqual(result["weight_ms"], expected)
                    else:
                        self.assertEqual(result, {"error": "no_route"})

    def test_the_index_keeps_stop_lanes_and_rechecks_the_whole_prefix(self):
        data = district(10, random.Random(12))
        end = data["roads"][-1]["id"]
        baseline = []
        for indexed, route in enumerate(self.routers(data)):
            replies = []
            fix = dict(lon=44.64, lat=41.70033, heading=0, heading_accuracy=5, accuracy=2)
            for origin in [at("0", 0, 1), at("0"), fix, dict(fix, lane=1)]:
                q = request(
                    data, "auto", origin, at(end, 0.5), at("5", 0.75), at("110", 1), reroute=True
                )
                first = route(q)
                self.assertEqual(bool(route.stats["indexed"]), bool(indexed))
                replies.append(first)
                steps = first["steps"]
                for i, step in enumerate(steps[:-1]):
                    if step["turn"] == "stop":
                        self.assertEqual(step["exit_lane"], steps[i + 1]["entry_lane"])
                        self.assertEqual(step["leg"] + 1, steps[i + 1]["leg"])
                for leg in (0, 1, 2):
                    middle = [s for s in steps if s["leg"] == leg]
                    block = middle[len(middle) // 2]["road"]
                    changed = route(dict(q, blocked=[dict(road=block)]))
                    self.assertIn("steps", changed)
                    self.assertNotIn(block, [s["road"] for s in changed["steps"]])
                    if indexed:
                        self.assertTrue(route.stats["overlay"] and route.stats["repair"])
                    replies.append(changed)
                self.assertEqual(route(q), first)
            if indexed:
                self.assertEqual(replies, baseline)
            else:
                baseline = replies

    def test_the_only_legal_approach_may_start_on_the_slower_lane(self):
        def point(x, y):
            return [round(44.70 + x * 0.001, 6), round(41.70 + y * 0.001, 6)]

        data = [
            road(
                "start",
                [point(0, 0), point(0, 1)],
                [lane(ALL, turn("p0", "left")), lane(ALL, turn("direct"))],
                speed_kph=36,
            ),
            road("direct", [point(0, 1), point(0, 3)], [lane(ALL, turn("gate"))], speed_kph=36),
            road(
                "gate",
                [point(0, 3), point(0, 5)],
                [lane(ALL, turn("goal"))],
                speed_kph=36,
                closed=closure(5),
            ),
            road("goal", [point(0, 5), point(0, 35)], [lane(ALL)], speed_kph=36),
        ]
        bends = [(0, 1), (-3, 1), (-3, 4), (-1, 4), (-1, 6), (2, 6), (2, 3), (0, 3)]
        for i, ((x, y), (u, v)) in enumerate(zip(bends, bends[1:])):
            via = turn(f"p{i + 1}" if i < 6 else "gate", "left" if i == 2 else "right")
            data.append(
                road(f"p{i}", [point(x, y), point(u, v)], [lane(ALL, via, turn(f"d{i}"))], speed_kph=18)
            )
            data.append(road(f"d{i}", [point(u, v), point(2 * u - x, 2 * v - y)], [lane(ALL)]))
        graph = survey(data)
        for route in self.routers(graph):
            for start in [at("start", 0, 1), at("start")]:
                self.assertEqual(
                    route(request(graph, "auto", start, at("goal", 1)))["weight_ms"], 710894
                )
            q = request(graph, "auto", at("start"), at("goal", 1), reroute=True)
            self.assertEqual(route(q), {"error": "lane_required"})

        # A compulsory block after the merge must preserve the later arrival.
        data[2]["shape"][0] = point(0, 4)
        for r in (data[1], data[-2]):
            r["lanes"][0]["to"][0]["road"] = "mid"
        mid = road("mid", [point(0, 3), point(0, 4)], [lane(ALL, turn("gate"))], speed_kph=36)
        data.append(mid)
        for minute in (0, 1):
            if minute:
                mid["closed"] = closure(minute)
            graph = survey(data)
            for route in self.routers(graph):
                for start in [at("start", 0, 1), at("start")]:
                    reply = route(request(graph, "auto", start, at("goal", 1)))
                    self.assertEqual([s["road"] for s in reply["steps"]][-3:], ["mid", "gate", "goal"])
                    self.assertEqual(reply["time_ms"], 710895)
                q = request(graph, "auto", at("start"), at("goal", 1), reroute=True)
                self.assertEqual(route(q), {"error": "lane_required"})

    def test_nonbinding_appointment_preserves_a_slower_lane_at_a_pickup(self):
        a, b, c = [44.74, 41.73], [44.74, 41.7312], [44.7412, 41.7312]

        def shut(first, last):
            return [dict(modes=ALL, days=[1], from_minute=first, to_minute=last)]

        start = road(
            "north",
            [a, b],
            [
                lane(ALL, turn("east", "right", closed=shut(484, 487)), change_right=[[0, 0.55]]),
                lane(ALL, turn("east", "right", lane=2, delay_s=5), change_left=[[0, 1]], speed_kph=4),
            ],
            flags=["protected"],
            speed_kph=20,
        )
        end = road(
            "east",
            [b, c],
            [lane(ALL, change_right=[[0, 1]]), lane(ALL, change_left=[[0, 1]])],
            flags=["protected"],
            speed_kph=20,
            closed=shut(481, 482),
        )
        data = survey([start, end])
        q = request(
            data,
            "bicycle",
            at("north", 0.3),
            at("north", 0.5),
            at("east", 0.3),
            reroute=True,
            departure=MONDAY + 90,
        )
        for route in self.routers(data):
            result = route(q)
            self.assertEqual((result["weight_ms"], result["time_ms"]), (92443, 89443))
            for limit in [90, 91, 94, 95, 1000]:
                self.assertEqual(route(dict(q, arrive_by=q["departure"] + limit)), result)

    def test_only_the_winning_pickup_lane_must_fit_the_route_limit(self):
        # A circuit reaches lane one after 15,004 sections. Lane two is straight ahead.
        edge = 3751
        corners = [(0, 0), (0, 1), (1, 1), (1, 0), (0, 0)]
        shape = []
        for (x, y), (u, v) in zip(corners, corners[1:]):
            for i in range(edge):
                shape.append(
                    [
                        round(44.74 + 0.00002 * (edge * x + (u - x) * i), 6),
                        round(41.7 + 0.00002 * (edge * y + (v - y) * i), 6),
                    ]
                )
        shape.append(shape[0])
        roads = [
            road("in", [[44.739, 41.7], shape[0]], [lane(ALL, turn("stop", lane=2), turn("0", "left"))]),
            road("stop", [shape[0], [44.741, 41.7]], [lane(ALL), lane(ALL)]),
        ]
        for i, (a, b) in enumerate(zip(shape, shape[1:])):
            nxt = turn(str(i + 1), "right" if (i + 1) % edge == 0 else "through")
            if i + 2 == len(shape):
                nxt = turn("stop", "uturn")
            roads.append(road(str(i), [a, b], [lane(ALL, nxt)]))
        graph = survey(roads)
        for route in self.routers(graph):

            def query(lane):
                return request(
                    graph, "auto", at("in"), at("stop", 0.5, lane), at("stop", 1), budget_ms=5000
                )

            direct = route(query(2))
            self.assertEqual([step["road"] for step in direct["steps"]], ["in", "stop", "stop"])
            self.assertEqual(route(query(None)), direct)
            self.assertEqual(route(query(1)), {"error": "route_limit"})
            self.assertEqual(route(query(None)), direct)

        # The long circuit wins on the base map. An incident makes the short branch cheaper.
        for r in roads:
            r["speed_kph"] = 120
        roads[0]["lanes"][0]["to"][0]["delay_s"] = 1800
        graph = survey(roads)
        for indexed, route in enumerate(self.routers(graph)):
            q = request(graph, "auto", at("in"), at("stop", 1), budget_ms=5000)
            self.assertEqual(route(q), {"error": "route_limit"})
            for change in [dict(blocked=[dict(road="5")]), dict(delays=[dict(road="5", seconds=7200)])]:
                answer = route(dict(q, **change))
                self.assertEqual([s["road"] for s in answer["steps"]], ["in", "stop"])
                self.assertEqual(answer["time_ms"], 1804982)
                if indexed:
                    self.assertTrue(route.stats["overlay"] and route.stats["repair"])

    def test_a_pickup_past_a_closed_turn_cannot_be_reached_by_circling(self):
        data = timed_pickups(2135)
        stop = dict(lon=44.64375, lat=41.706336, accuracy=5, heading=180, heading_accuracy=8, lane=2)
        for route in self.routers(data):
            for current in [None, 1, 2]:
                q = request(
                    data,
                    "taxi",
                    at("42", 0.5, current),
                    stop,
                    at("30", 0.5, 1),
                    reroute=True,
                    blocked=[dict(road="12")],
                )
                self.assertEqual(route(q), {"error": "no_route"})
                self.assertEqual(route(dict(q, departure=MONDAY + 120))["steps"][-1]["road"], "30")

    def test_unequal_lane_times_are_retained_until_the_last_reopening(self):
        data = timed_pickups(2593)
        fix = dict(lon=44.64375, lat=41.70055, accuracy=1, heading=180, heading_accuracy=8)
        stop = dict(lon=44.64625, lat=41.700726, accuracy=0.5, heading=0, heading_accuracy=8)
        for route in self.routers(data):

            def ask(origin, when=MONDAY):
                return route(
                    request(
                        data,
                        "bus",
                        origin,
                        stop,
                        at("9"),
                        at("113", 1, 1),
                        reroute=True,
                        departure=when,
                        arrive_by=MONDAY + 1013,
                        format="navigation",
                    )
                )

            self.assertEqual(ask(fix), {"error": "lane_required"})
            self.assertEqual(ask(dict(fix, lane=1))["weight_ms"], 250085)
            self.assertEqual(ask(dict(fix, lane=2))["weight_ms"], 374438)
            self.assertEqual(ask(fix, MONDAY + 120)["weight_ms"], 268986)

    def test_staying_in_lane_can_cost_less_than_the_fastest_turn_into_a_pickup(self):
        data = timed_pickups(2515)
        stop = dict(lon=44.6433, lat=41.7022, accuracy=1)
        q = request(
            data,
            "motorcycle",
            at("18"),
            stop,
            at("18", 0.65),
            at("4", 0.65),
            at("18", 0.2, 1),
            reroute=True,
            arrive_by=MONDAY + 487,
        )
        for route in self.routers(data):
            result = route(q)
            self.assertEqual((result["weight_ms"], result["time_ms"]), (441507, 426507))
            approach = [s for s in result["steps"] if s["leg"] == 0][-2:]
            self.assertEqual(
                [(s["road"], s["entry_lane"], s["exit_lane"]) for s in approach],
                [("27", 1, 1), ("53", 1, 1)],
            )

    def test_an_appointment_never_changes_a_route_cost_it_already_meets(self):
        # Departure offsets straddle bans on whole roads, individual lanes and turns.
        trips = [
            (400372, "bus", -60, False, [at("r37", 0.5), at("r31", 0.5), at("r12", 1)], 318823, 318823),
            (400203, "bicycle", 90, True, [at("r18"), at("r16", 0.5)], 427570, 334570),
            (50487, "auto", 150, True, [at("r5", 0.3), at("r34"), at("r46", 1, 1)], 271180, 268180),
            (51000, "bus", -120, False, [at("r8", 0.3), at("r53", 0.8)], 397343, 394343),
            (137888, "bus", -60, True, [at("r5", 0.8), at("r38", 0.5)], 406935, 400935),
        ]
        for seed, mode, offset, moving, locations, weight, elapsed in trips:
            with self.subTest(seed=seed):
                data = signal_grid(seed, small=seed in (400372, 400203))
                q = request(data, mode, *locations, departure=MONDAY + offset, reroute=moving)
                self.check_appointment(data, q, weight, elapsed)

    def test_a_slower_turn_into_a_pickup_can_save_a_lane_change(self):
        data = timed_pickups(2595)
        q = request(data, "truck", at("112", 1, 1), at("194", 1), at("147", 0.2))
        self.check_appointment(data, q, 202138, 196138)

        data = timed_pickups(2261)
        q = request(
            data,
            "taxi",
            at("60", 0, 1),
            at("58", 0.2),
            at("63", 0.5, 2),
            reroute=True,
            blocked=[dict(road="17")],
        )
        self.check_appointment(data, q, 185032, 183532)

        data = timed_pickups(1903)
        destination = dict(lon=44.64625, lat=41.700275, accuracy=0.5)
        q = request(data, "motorcycle", at("147", 0.2), at("183"), destination, reroute=True)
        self.check_appointment(data, q, 188124, 182124)

    def test_signal_delay_does_not_hide_the_street_after_a_pickup(self):
        data = timed_pickups(2551)
        start = dict(lon=44.64405, lat=41.7, accuracy=10, heading=90, heading_accuracy=8)
        stop = dict(start, lon=44.644375, accuracy=5, lane=2)
        q = request(data, "motorcycle", start, stop, at("272", 1))
        self.check_appointment(data, q, 183199, 174199)

    def check_appointment(self, data, q, weight, elapsed):
        deadline = q["departure"] + (elapsed + 999) // 1000
        for route in self.routers(data):
            result = route(q)
            self.assertEqual((result["weight_ms"], result["time_ms"]), (weight, elapsed))
            for slack in (0, 1, 2, 4, 60):
                scheduled = route(dict(q, arrive_by=deadline + slack))
                self.assertEqual(scheduled["weight_ms"], weight)
                self.assertLessEqual(scheduled["time_ms"], 1000 * (deadline + slack - q["departure"]))

    def test_turn_history_can_seal_the_only_approach_to_a_stop(self):
        trips = [
            (137875, "auto", -30, [at("r4", 0.8, 1), at("r35", 0.8)]),
            (50185, "auto", -120, [at("r1", 0.5), at("r20", 0.5), at("r39", 0.5)]),
            (50625, "bus", 20, [at("r0", 0.5, 1), at("r12", 0, 2), at("r25", 1, 1), at("r30", 1)]),
            (50290, "bus", 20, [at("r4", 0, 1), at("r24", 1)]),
            (50322, "pedestrian", 59, [at("r32", 1), at("r36", 0.5, 1), at("r53", 0.5, 2)]),
        ]
        for seed, mode, offset, locations in trips:
            with self.subTest(seed=seed):
                data = signal_grid(seed)
                q = request(data, mode, *locations, departure=MONDAY + offset, reroute=True)
                for route in self.routers(data):
                    self.assertEqual(route(q), {"error": "no_route"})

    def test_lane_history_cannot_authorize_a_return_before_a_pickup(self):
        data = grid(random.Random(6), 24, 0.8)
        q = request(
            data,
            "auto",
            at("r1447", 0.5),
            at("r753", 1),
            at("r835", 1),
            at("r340", 1),
            departure=MONDAY - 180,
            reroute=True,
        )
        for route in self.routers(data):
            self.assertEqual(route(q), {"error": "no_route"})

    def test_cycling_costs_after_an_opening_bound_the_search(self):
        data = signal_grid(137534)
        q = request(data, "bicycle", at("r52", 1), at("r68", 0.8), departure=MONDAY + 59)
        for route in self.routers(data):
            for query in (q, dict(q, arrive_by=q["departure"] + 1052)):
                result = route(query)
                self.assertIn("weight_ms", result)
                self.assertEqual((result["weight_ms"], result["time_ms"]), (1330015, 1051015))
                self.assertLess(route.stats["settled"], 150000)
                self.assertLess(route.stats["scratch"], 32 << 20)

    def test_when_the_most_comfortable_crossings_miss_an_appointment(self):
        data = crossings(40)
        for route in self.routers(data):
            for mode, limit, weight in [
                ("bicycle", 1865, 3511553),
                ("bicycle", 1789, 3700952),
                ("bicycle", 1695, None),
                ("pedestrian", 6507, 8068495),
                ("pedestrian", 6244, None),
                ("pedestrian", 5258, None),
            ]:
                q = request(
                    data,
                    mode,
                    at("0", 0, 1),
                    at(data["roads"][-1]["id"], 1),
                    arrive_by=MONDAY + limit,
                    budget_ms=5000,
                )
                result = route(q)
                if weight:
                    self.assertEqual(result["weight_ms"], weight)
                    self.assertLessEqual(result["time_ms"], limit * 1000)
                    self.assertLess(route.stats["scratch"], 64 << 20)
                else:
                    self.assertEqual(result, {"error": "no_route"})


if __name__ == "__main__":
    EXE = Path(sys.argv.pop(1)).resolve()
    unittest.main()
