"""Compare the C++ destination search with a forward search over generated directed lanes."""

import argparse
import heapq
import json
import math
import random
import tempfile
from collections import Counter
from pathlib import Path

from common import ALL, Engine, at, lane, request, road, survey, turn

SPEED = dict(
    auto=130, bus=80, taxi=110, truck=85, moped=45, motorcycle=100, bicycle=20, pedestrian=5, hiking=5
)


def length_mm(section):
    (x, y), (u, v) = section["shape"]
    return round(
        6371008800
        * math.radians(
            math.hypot(u - x, (v - y) / math.cos(math.radians((v + y) / 2)))
            * math.cos(math.radians((v + y) / 2))
        )
    )


def city(rng, n):
    def vertex(x, y):
        return (round(44.70 + x * 0.0014, 6), round(41.74 + y * 0.0011, 6))

    links = {}
    direction = {}
    for x in range(n):
        for y in range(n):
            for angle, (dx, dy) in enumerate([(0, 1), (1, 0), (0, -1), (-1, 0)]):
                if 0 <= x + dx < n and 0 <= y + dy < n and rng.random() < 0.93:
                    name = str(len(links))
                    group = []
                    for i in range(rng.randint(1, 4)):
                        if i > 0 and rng.random() < 0.15:
                            group.append(lane(["bus", "taxi"], kind="bus"))
                        else:
                            group.append(lane(sorted(rng.sample(ALL, rng.randint(4, 9)))))
                    for a, b in zip(group, group[1:]):
                        for item, key in [(a, "change_right"), (b, "change_left")]:
                            if rng.random() < 0.75:
                                item[key] = rng.choice(
                                    [[[0, 1]], [[0, 0.25], [0.45, 0.95]], [[0.25, 0.78]]]
                                )
                    links[name] = road(
                        name,
                        [vertex(x, y), vertex(x + dx, y + dy)],
                        group,
                        charge="paid" if rng.random() < 0.04 else "free",
                        speed_kph=36,
                    )
                    direction[name] = angle
    for src, r in links.items():
        for i, channel in enumerate(r["lanes"]):
            for dst, out in links.items():
                if r["shape"][1] != out["shape"][0]:
                    continue
                rot = (direction[dst] - direction[src]) % 4
                if rot == 2 and rng.random() < 0.8:
                    continue
                for j, k in enumerate(out["lanes"]):
                    modes = set(channel["access"]) & set(k["access"])
                    if modes and rng.random() < 0.41:
                        t = turn(
                            dst,
                            ["through", "right", "uturn", "left"][rot],
                            j + 1,
                            delay_s=rng.randrange(6),
                        )
                        if rng.random() < 0.23:
                            t["access"] = sorted(rng.sample(sorted(modes), rng.randint(1, len(modes))))
                        channel["to"].append(t)
            channel["arrows"] = sorted({m["turn"] for m in channel["to"]})
    return survey(list(links.values()))


def enumerate_exits(lanes, start, lo, hi, valid, needed):
    """Enumerate every feasible succession of adjacent directed changes, including disjoint windows."""
    if valid(start):
        yield start
    else:
        return
    for d, key in [(-1, "change_left"), (1, "change_right")]:
        times = {lo}
        front = start
        while times and valid(front + d):
            times = {
                max(t, a) + needed
                for a, b in lanes[front][key]
                for t in times
                if max(t, a) + needed <= min(hi, b)
            }
            front += d
            if times:
                yield front


def potential_lanes(data, q):
    start = q["locations"][0]
    if "lane" in start or (not q["reroute"] and not start["along"]):
        return []
    candidates = [i for i, item in enumerate(data[int(start["road"])][1]) if q["mode"] in item["access"]]
    return candidates if len(candidates) > 1 else []


def oracle(data, q, informed=False, traffic=None):
    mode = q["mode"]
    closed = {(i["road"], i.get("lane")) for i in q.get("blocked", []) if "to" not in i}
    turns = {(i["road"], i["lane"], i["to"], i["to_lane"]) for i in q.get("blocked", []) if "to" in i}
    delays = {i["road"]: i["seconds"] for i in q.get("delays", [])}
    if traffic:
        closed.update((c["road"], None) for c in traffic["closures"])
    stops = q["locations"]
    # Enumerate partial edges and terminal states as forward arcs. Never use solver guidance as input.
    todo = []
    visited = set()
    src = stops[0]
    unknown = () if informed else tuple(potential_lanes(data, q))
    for i in range(len(data[int(src["road"])][1])):
        if src.get("lane", i + 1) == i + 1:
            heapq.heappush(todo, (0, 0, src["road"], i, src["along"], unknown))
    while todo:
        cost, leg, link, first, fraction, initial = heapq.heappop(todo)
        if leg == len(stops) - 1:
            return cost
        key = (link, first, leg, fraction, initial)
        if key in visited:
            continue
        visited.add(key)
        size, lanes, free, speed = data[int(link)]
        if not free or (link, None) in closed:
            continue

        def valid(index):
            if not (0 <= index < len(lanes)) or (link, index + 1) in closed:
                return False
            channel = lanes[index]
            return mode in channel["access"] and (channel["kind"] != "bus" or mode in ("taxi", "bus"))

        target = stops[leg + 1]
        lo = math.floor(size * fraction + 0.5)
        ends = [(False, size)]
        needed = max(12000, math.ceil(speed * (4 if mode in ("bus", "truck") else 3) * 1000 / 3.6))
        if target["road"] == link and target["along"] >= fraction:
            ends.append((True, math.floor(size * target["along"] + 0.5)))
        for stop, hi in ends:
            heavy = mode in ("truck", "bus")
            starts = initial or (first,)
            legal = set.intersection(
                *(set(enumerate_exits(lanes, initial, lo, hi, valid, needed)) for initial in starts)
            )
            travel = (
                math.ceil((hi - lo) * 3.6 / min(speed, SPEED[mode]) - 1e-8)
                + delays.get(link, 0) * 1000 * (hi - lo) // size
            )
            rolling = travel + (travel // 5 if mode == "bicycle" else 0)
            if traffic:
                # Evaluate each interval directly, without the engine's prefix index.
                for part in traffic["penalties"]:
                    if part["road"] != link:
                        continue
                    a, b = (math.floor(size * part[k] + 0.5) for k in ("from", "to"))
                    lower, upper = (max(0, min(v, b) - a) for v in (lo, hi))
                    rolling += upper * part["penalty_ms"] // (b - a) - lower * part["penalty_ms"] // (
                        b - a
                    )
            # Search sets of possible lanes as well as individual lanes. Until they
            # converge, every lane must offer the same unambiguous instruction.
            if len(starts) > 1 and all(valid(i) for i in starts):
                if stop and "lane" not in target:
                    heapq.heappush(todo, (cost + rolling, leg + 1, link, first, target["along"], starts))
                if not stop:
                    for dst in {t["road"] for t in lanes[first]["to"]}:
                        choices = [
                            [
                                m
                                for m in lanes[i]["to"]
                                if m["road"] == dst
                                and mode in m.get("access", ALL)
                                and mode in data[int(dst)][1][m["lane"] - 1]["access"]
                                and (link, i + 1, dst, m["lane"]) not in turns
                                and (dst, m["lane"]) not in closed
                            ]
                            for i in starts
                        ]
                        if not all(len(matches) == 1 for matches in choices):
                            continue
                        moves = [matches[0] for matches in choices]
                        if any(
                            m["turn"] != moves[0]["turn"] or m["delay_s"] != moves[0]["delay_s"]
                            for m in moves
                        ):
                            continue
                        targets = tuple(sorted({m["lane"] - 1 for m in moves}))
                        extra = moves[0]["delay_s"] * 1000 + (
                            30000 if moves[0]["turn"] == "uturn" else 0
                        )
                        heapq.heappush(
                            todo,
                            (
                                cost + rolling + extra,
                                leg,
                                dst,
                                targets[0],
                                0,
                                targets if len(targets) > 1 else (),
                            ),
                        )
            for last in legal:
                step = rolling + max(abs(i - last) for i in starts) * (3000 if heavy else 1500)
                if stop:
                    if target.get("lane", last + 1) == last + 1:
                        heapq.heappush(todo, (cost + step, leg + 1, link, last, target["along"], ()))
                    continue
                for m in lanes[last]["to"]:
                    if (link, last + 1, m["road"], m["lane"]) in turns:
                        continue
                    if mode not in m.get("access", ALL):
                        continue
                    delay = m["delay_s"] * 1000 + (30000 if m["turn"] == "uturn" else 0)
                    heapq.heappush(todo, (cost + step + delay, leg, m["road"], m["lane"] - 1, 0, ()))
    return None


def prepared(graph):
    samples = []
    for r in graph["roads"]:
        size = length_mm(r)
        lanes = []
        for channel in r["lanes"]:
            copy = dict(channel)
            for key in ["change_right", "change_left"]:
                copy[key] = [
                    (math.ceil(a * size), math.floor(b * size)) for a, b in channel.get(key, [])
                ]
            lanes.append(copy)
        samples.append((size, lanes, r["charge"] == "free", r["speed_kph"]))
    return samples


def verify_plan(data, q, response):
    positions = q["locations"]
    route = response["steps"]
    assert route[0]["road"] == positions[0]["road"] and route[-1]["road"] == positions[-1]["road"]
    assert response["time_ms"] == sum(s["time_ms"] for s in route)
    assert response["weight_ms"] == sum(s["weight_ms"] for s in route)
    closed = {(i["road"], i.get("lane")) for i in q.get("blocked", []) if "to" not in i}
    turns = {(i["road"], i["lane"], i["to"], i["to_lane"]) for i in q.get("blocked", []) if "to" in i}
    delay = {i["road"]: i["seconds"] for i in q.get("delays", [])}
    mode = q["mode"]
    heavy = mode in ("truck", "bus")
    possible = {i + 1 for i in potential_lanes(data, q)}
    previous = None
    for i, s in enumerate(route):
        size, lanes, free, speed = data[int(s["road"])]
        assert free and (s["road"], None) not in closed
        start = round(size * s["from"])
        length = round(size * s["to"]) - start
        assert length >= 0
        travel = (
            math.ceil(length * 3.6 / min(speed, SPEED[mode]) - 1e-8)
            + delay.get(s["road"], 0) * 1000 * length // size
        )
        if previous:
            assert previous["end"] == s["begin"]
            if previous["turn"] == "stop":
                assert previous["to"] == s["from"] and previous["road"] == s["road"]
        if len(possible) > 1:
            assert s["entry_lane"] is None
            variants = s["lane_options"]
            assert [v["entry_lane"] for v in variants] == sorted(possible)
        else:
            assert "lane_options" not in s
            if possible:
                assert possible == {s["entry_lane"]}
            variants = [s]
        exits = {v["exit_lane"] for v in variants}
        assert s["exit_lane"] == (min(exits) if len(exits) == 1 else None)
        assert {x["lane"] for x in s["lanes"] if x["active"]} == exits
        assert all(x["access"] for x in s["lanes"] if x["active"])
        following = set()
        weights, times = [], []
        for variant in variants:
            current = variant.get("recommended_entry_lane", variant["entry_lane"])
            assert mode in lanes[current - 1]["access"] and (s["road"], current) not in closed
            cursor = 0
            if len(exits) > 1:
                assert not variant["changes"]
            for change in variant["changes"]:
                assert abs(current - change["lane"]) == 1
                key = "change_left" if change["lane"] < current else "change_right"
                assert cursor <= change["after_m"] <= change["latest_start_m"]
                assert any(
                    a <= start + round(change["after_m"] * 1000)
                    and start + round(change["by_m"] * 1000) <= b
                    and start
                    + round((change["latest_start_m"] + change["by_m"] - change["after_m"]) * 1000)
                    <= b
                    for a, b in lanes[current - 1][key]
                )
                current = change["lane"]
                assert mode in lanes[current - 1]["access"] and (s["road"], current) not in closed
                cursor = change["by_m"]
            assert current == variant["exit_lane"]
            time = travel
            if s["turn"] not in ("arrive", "stop"):
                next_lane = variant["next_lane"]
                assert (s["road"], current, route[i + 1]["road"], next_lane) not in turns
                moves = [
                    t
                    for t in lanes[current - 1]["to"]
                    if (
                        t["road"] == route[i + 1]["road"]
                        and t["lane"] == next_lane
                        and t["turn"] == s["turn"]
                        and mode in t.get("access", ALL)
                    )
                ]
                assert len(moves) == 1
                time += moves[0]["delay_s"] * 1000
                following.add(next_lane)
            else:
                stop = positions[s["leg"] + 1]
                assert stop["road"] == s["road"] and stop.get("lane", current) == current
                following.add(current)
            times.append(time)
            weights.append(
                time
                + len(variant["changes"]) * (3000 if heavy else 1500)
                + (30000 if s["turn"] == "uturn" else 0)
                + (travel // 5 if mode == "bicycle" else 0)
            )
        assert set(times) == {s["time_ms"]} and max(weights) == s["weight_ms"]
        if s["turn"] not in ("arrive", "stop"):
            assert s["next_lane"] == (min(following) if len(following) == 1 else None)
        possible = following
        previous = s


def check(exe, seed, maps, batches, width, indexed):
    rng = random.Random(seed)
    counts = Counter()
    by_mode = Counter()
    with tempfile.TemporaryDirectory() as tmp:
        f = Path(tmp) / "generated.json"
        for n in range(maps):
            graph = city(rng, 4)
            f.write_text(json.dumps(graph), encoding="utf8")
            data = prepared(graph)
            roads = graph["roads"]

            def random_fix(pinned, mode):
                r = rng.choice(roads)
                eligible = [i + 1 for i, channel in enumerate(r["lanes"]) if mode in channel["access"]]
                return at(
                    r["id"],
                    rng.choice([0, 0.2, 0.55, 0.875, 1]),
                    rng.choice(eligible or [1]) if pinned else None,
                )

            with Engine(exe, f, "--taxi-through", *(["--prepare"] if indexed else [])) as engine:
                for batch in range(batches):
                    mode = ALL[(batch + n) % len(ALL)]
                    dest = random_fix(batch % 3 == 0, mode)
                    block = random_fix(batch % 2 == 0, mode)
                    del block["along"]
                    options = dict(
                        blocked=[block] if batch % 3 else [],
                        delays=[dict(road=rng.choice(roads)["id"], seconds=rng.randrange(1, 45))],
                    )
                    for i in range(width):
                        fixes = [random_fix((i + batch) % 3 == 1, mode), dest]
                        if i == width - 1:
                            fixes.insert(1, random_fix(False, mode))
                            counts["via"] += 1
                        q = request(graph, mode, *fixes, reroute=i % 2 == 1, **options)
                        expected = oracle(data, q)
                        result = engine(q)
                        candidates = potential_lanes(data, q)
                        if expected is None:
                            error = "no_route"
                            if candidates and oracle(data, q, True) is not None:
                                error = "lane_required"
                                counts["need_lane"] += 1
                            assert result == {"error": error}, (seed, n, batch, i, q, error, result)
                            counts["refused"] += 1
                        else:
                            assert result.get("weight_ms") == expected, (
                                seed,
                                n,
                                batch,
                                i,
                                q,
                                expected,
                                result,
                            )
                            verify_plan(data, q, result)
                            if candidates:
                                changes = any(
                                    v["changes"]
                                    for s in result["steps"]
                                    for v in s.get("lane_options", [])
                                )
                                optimum = oracle(data, q, True)
                                for entry in candidates:
                                    pinned = dict(
                                        q, locations=[dict(fixes[0], lane=entry + 1), *fixes[1:]]
                                    )
                                    single = oracle(data, pinned)
                                    assert single is not None and single <= expected
                                    if not changes and expected == optimum:
                                        assert single == expected
                                counts[
                                    "parallel"
                                    if result["steps"][0]["exit_lane"] is None
                                    else "common_exit"
                                ] += 1
                            counts["routed"] += 1
                            by_mode[mode] += 1
                        counts["queries"] += 1
                        counts["reroutes"] += q["reroute"]
    assert set(by_mode) == set(ALL)
    print(json.dumps(dict(seed=seed, maps=maps, **counts, routed_by_mode=by_mode), sort_keys=True))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--seed", type=int, default=734291)
    parser.add_argument("--maps", type=int, default=12)
    parser.add_argument("--batches", type=int, default=90)
    parser.add_argument("--width", type=int, default=10)
    parser.add_argument("--indexed", action="store_true")
    args = parser.parse_args()
    check(args.exe.resolve(), args.seed, args.maps, args.batches, args.width, args.indexed)
