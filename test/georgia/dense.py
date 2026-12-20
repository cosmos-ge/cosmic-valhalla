"""Point-to-point and moving-origin queries over a connected, cyclic district."""

import argparse
import json
import random
import tempfile
from pathlib import Path

from common import ALL, Engine, at, lane, request, road, survey, turn
from oracle import oracle, prepared, verify_plan


def point(x, y):
    return [round(44.64 + x * 0.00125, 6), round(41.7 + y * 0.0011, 6)]


def district(n, rng):
    edges = []
    outgoing = {}
    for x in range(n):
        for y in range(n):
            for angle, (dx, dy) in enumerate(((0, 1), (1, 0), (0, -1), (-1, 0))):
                if not (0 <= x + dx < n and 0 <= y + dy < n):
                    continue
                first, last = point(x, y), point(x + dx, y + dy)
                widths = [
                    lane(ALL, change_right=[[0, 0.76]]),
                    lane(ALL, change_left=[[0.11, 0.9]]),
                ]
                r = road(str(len(edges)), [first, last], widths, speed_kph=36)
                edges.append((angle, r))
                outgoing.setdefault(tuple(first), []).append((angle, r["id"]))
    for angle, r in edges:
        for i, channel in enumerate(r["lanes"]):
            for direction, dst in outgoing[tuple(r["shape"][-1])]:
                delta = (direction - angle) % 4
                if delta == 2 or (delta == 1 and i == 0) or (delta == 3 and i == 1):
                    continue
                channel["to"].append(
                    turn(
                        dst,
                        ["through", "right", None, "left"][delta],
                        lane=i + 1,
                        delay_s=rng.randrange(8),
                    )
                )
            channel["arrows"] = sorted(m["turn"] for m in channel["to"])
    return survey([r for _, r in edges])


def tie_breaks(exe, doc, path):
    # With equal speeds and signal delays, many orthogonal paths have exactly the same cost.
    for r in doc["roads"]:
        r["speed_kph"] = 36
        for ln in r["lanes"]:
            for movement in ln["to"]:
                movement["delay_s"] = 0
    path.write_text(json.dumps(doc))
    target = at(str(len(doc["roads"]) - 1), 1)
    probes = [request(doc, "auto", at(str(i), 0, 1), target, reroute=True) for i in range(0, 60, 3)]
    with Engine(exe, path, "--prepare", "--stats") as fast, Engine(exe, path) as live:
        for q in probes:
            original = fast(q)
            assert original == live(q), "prepared direction change"
            for _ in range(32):
                assert original == fast(q), "warm direction change"
                if fast.stats["reused"]:
                    break
            assert fast.stats["reused"]
            # A nearby but distinct goal forces a fresh point-to-point search.
            fast(dict(q, locations=[q["locations"][0], dict(target, along=0.7)]))


def active_modes(exe, path):
    doc = district(18, random.Random(26543))
    for r in doc["roads"]:
        for channel in r["lanes"]:
            for movement in channel["to"]:
                movement["delay_s"] = 0

    def east(x, y):
        return next(r["id"] for r in doc["roads"] if r["shape"] == [point(x, y), point(x + 1, y)])

    path.write_text(json.dumps(doc))
    data = prepared(doc)
    for mode in ("pedestrian", "hiking", "bicycle"):
        q = request(doc, mode, at(east(2, 3), 0.25, 2), at(east(15, 7), 0.8))
        expected = oracle(data, q)
        assert expected is not None
        with Engine(exe, path, "--stats") as live:
            reply = live(q)
            assert reply["weight_ms"] == expected
            verify_plan(data, q, reply)
            assert live.stats["settled"] < len(data) // 2, (mode, live.stats)
            limit = q["departure"] + (reply["time_ms"] + 999) // 1000
            assert live(dict(q, arrive_by=limit))["weight_ms"] == expected
            if mode == "bicycle":
                assert reply["weight_ms"] > reply["time_ms"]


def disconnected_landmarks(exe, path):
    # Outlying roads may have extreme coordinates but no path to the main district.
    doc = district(16, random.Random(1463))
    destinations = [19, 120, 322, 614, 830, 955]
    probes = [
        request(doc, "auto", at(str(src), 0.10, 1), at(str(dst), 0.8))
        for src, dst in zip([743, 716, 657, 45, 165, 50], destinations)
    ]

    def measure(d):
        path.write_text(json.dumps(d))
        with Engine(exe, path, "--stats") as router:
            replies = []
            work = 0
            for q in probes:
                reply = router(q)
                assert "steps" in reply
                replies.append(reply)
                work += router.stats["settled"]
            return replies, work

    original, baseline = measure(doc)
    roads = doc["roads"].copy()
    for x, y in [(-5, -5), (20, -5), (20, 20), (-5, 20), (-8, 8), (23, 8), (8, -8), (8, 23)]:
        start, end = point(x, y), point(x + 1, y)
        a, b = str(len(roads)), str(len(roads) + 1)
        roads.append(road(a, [start, end], [lane(ALL, turn(b, "uturn"))]))
        roads.append(road(b, [end, start], [lane(ALL, turn(a, "uturn"))]))
    expanded = survey(roads)
    replies, work = measure(expanded)
    assert replies == original
    assert work <= baseline * 1.1, (work, baseline)
    path.write_text(json.dumps(expanded))
    with Engine(exe, path, "--prepare") as router:
        assert [router(q) for q in probes] == original
        assert router(request(expanded, "auto", at(a), at(b, 1)))["steps"][-1]["road"] == b
        assert router(request(expanded, "auto", at(a), at("1", 1))) == {"error": "no_route"}


def check(exe, n, samples, seed):
    rng = random.Random(seed)
    doc = district(n, rng)
    for r in doc["roads"]:
        r["speed_kph"] = rng.choice([15, 25, 36, 42, 45, 50, 65, 80])
    data = prepared(doc)
    core = reused = excluded = 0
    work = 0
    routed = 0

    def fix():
        return at(str(rng.randrange(len(data))), rng.choice([0, 0.23, 0.88, 1]), rng.randint(1, 2))

    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "district.json"
        path.write_text(json.dumps(doc))
        with Engine(exe, path, "--prepare", "--stats") as fast, Engine(exe, path) as plain:
            for mode in ALL:
                opts = dict(
                    blocked=[
                        dict(road=str(id), lane=rng.randint(1, 2))
                        for id in rng.sample(range(len(data)), 3)
                    ],
                    delays=[dict(road=fix()["road"], seconds=250)],
                )
                # Disconnect two otherwise routable halves. The destination itself stays open.
                cut = 44.64 + (n // 2 - 0.5) * 0.00125
                closures = [
                    dict(road=r["id"])
                    for r in doc["roads"]
                    if (r["shape"][0][0] - cut) * (r["shape"][1][0] - cut) < 0
                ]
                impossible = request(
                    doc,
                    mode,
                    at("0", 0, 1),
                    at(str(len(data) - 1), 1, 1),
                    reroute=True,
                    blocked=closures,
                )
                assert oracle(data, impossible) is None
                for worker in [fast, plain]:
                    assert worker(impossible) == {"error": "no_route"}
                excluded += 1
                for i in range(samples):
                    if i % 5 == 0:
                        end = fix()
                    q = request(doc, mode, fix(), end, reroute=bool(i % 5), **opts)
                    reference = oracle(data, q)
                    for name, worker in [("prepared", fast), ("live", plain)]:
                        reply = worker(q)
                        if reference is None:
                            assert reply == {"error": "no_route"}, (seed, i, name, mode)
                        else:
                            assert reply.get("weight_ms") == reference, (
                                seed,
                                i,
                                name,
                                mode,
                                reference,
                                reply.get("weight_ms"),
                            )
                            verify_plan(data, q, reply)
                    routed += reference is not None
                    if reference is not None:
                        core += fast.stats["core"]
                        reused += fast.stats["reused"]
                        work = max(work, fast.stats["maintenance"])
            # Keep one reachable destination until a full tree is published, then change policy.
            start = at("0", 0, 1)
            destination = at(str(len(data) - 1), 1)
            repeat = request(doc, "auto", start, destination, reroute=True)
            expected = oracle(data, repeat)
            assert expected is not None
            for i in range(32):
                assert fast(repeat)["weight_ms"] == expected
                work = max(work, fast.stats["maintenance"])
                if fast.stats["reused"]:
                    break
            assert i > 1 and fast.stats["reused"] and not fast.stats["maintenance"]
            assert 0 < work <= 4096
            assert (
                fast(dict(repeat, delays=[dict(road="0", seconds=100)]))["weight_ms"]
                == expected + 100000
            )
            assert not fast.stats["reused"]
        tie_breaks(exe, doc, path)
        active_modes(exe, path)
        disconnected_landmarks(exe, path)
    assert routed > 0
    assert core >= len(ALL), (core, seed)
    print(
        json.dumps(
            dict(
                seed=seed,
                roads=len(data),
                modes=len(ALL),
                queries=len(ALL) * samples,
                routed=routed,
                disconnected=excluded,
                core_searches=core,
                reused=reused,
                max_maintenance=work,
            )
        )
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--size", type=int, default=10)
    parser.add_argument("--seed", type=int, default=87421)
    parser.add_argument("--samples", type=int, default=6)
    args = parser.parse_args()
    check(args.exe.resolve(), args.size, args.samples, args.seed)
