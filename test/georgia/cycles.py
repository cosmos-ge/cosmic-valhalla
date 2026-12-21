"""Check time-dependent routing against all lap-free paths on small cyclic surveys."""

import argparse
import json
import random
import tempfile
from collections import Counter, defaultdict
from pathlib import Path

from common import ALL, MONDAY, Engine, at, lane, request, road, survey, turn
from oracle import length_mm
from timed import CAP, MONTH, calendar, denied

MODES = ["auto", "pedestrian", "bicycle"]
SOFT = {"pedestrian", "bicycle", "hiking"}


def streets(rng, n, keep):
    edges = []
    for x in range(n):
        for y in range(n):
            for dx, dy in [(1, 0), (0, 1), (-1, 0), (0, -1)]:
                if 0 <= x + dx < n and 0 <= y + dy < n and rng.random() < keep:
                    edges.append(((x, y), (x + dx, y + dy)))
    return edges


def exits(edges, u, v):
    dx, dy = v[0] - u[0], v[1] - u[1]
    for j, (a, b) in enumerate(edges):
        if a != v:
            continue
        ex, ey = b[0] - a[0], b[1] - a[1]
        cross, dot = dx * ey - dy * ex, dx * ex + dy * ey
        yield j, "through" if dot > 0 else "uturn" if dot < 0 else "left" if cross > 0 else "right"


def grid(rng, n=3, keep=0.8):
    def pt(x, y):
        return [round(44.74 + x * 0.001, 6), round(41.73 + y * 0.001, 6)]

    edges = streets(rng, n, keep)
    names = {e: f"r{i}" for i, e in enumerate(edges)}
    roads = []
    for u, v in edges:
        links = []
        for j, kind in exits(edges, u, v):
            if rng.random() < (0.5 if kind == "uturn" else 0.85):
                links.append(
                    turn(names[edges[j]], kind, delay_s=rng.choice([0, 0, 7, 29, 60]), **calendar(rng))
                )
        flags = ["protected"] + (["uncontrolled"] if rng.random() < 0.3 else [])
        roads.append(
            road(
                names[(u, v)],
                [pt(*u), pt(*v)],
                [lane(ALL, *links, **calendar(rng))],
                speed_kph=rng.choice([8, 18, 36]),
                flags=flags,
                **calendar(rng),
            )
        )
    return survey(roads)


def plans(data, q):
    mode = q["mode"]
    roads = {r["id"]: r for r in data["roads"]}
    lengths = {k: length_mm(r) for k, r in roads.items()}
    locs = [(x["road"], int(lengths[x["road"]] * x["along"] + 0.5)) for x in q["locations"]]
    # Each stop resets the visited set. Keep only the cheapest way to each exact arrival.
    start = q["departure"] * 1000
    arrivals = {0: 0}
    for origin, dest in zip(locs, locs[1:]):
        candidates = {}
        visited = {}
        # A different street back to the same junction cannot justify passing an
        # already available exit. Save the costs of the turns that we passed up.
        direct = defaultdict(list)

        def continuations(key, offset, elapsed, weight, done):
            road = roads[key]
            ch = road["lanes"][0]
            end = dest[1] if done else lengths[key]
            speed = min(road["speed_kph"], CAP.get(mode, 36))
            travel = (36 * (end - offset) + 10 * speed - 1) // (10 * speed)
            expense = travel
            if end > offset and mode in SOFT and "uncontrolled" in road["flags"]:
                expense += 30000
            at_turn = elapsed + travel
            for move in [None] if done else ch["to"]:
                wait = move["delay_s"] * 1000 if move else 0
                finish = at_turn + wait
                if any(denied(obj, mode, start + elapsed, start + finish) for obj in (road, ch)):
                    continue
                if done:
                    cost = weight + expense
                    yield None, finish, cost
                    return
                if denied(move, mode, start + at_turn, start + finish):
                    continue
                cost = weight + expense + wait + (30000 if move["turn"] == "uturn" else 0)
                yield move, finish, cost

        def shortcut(branch, target, finish, cost):
            if not branch:
                return False
            before, options = branch
            for move, entered, paid in options:
                via = move["road"]
                if via == before:
                    continue
                for link, arrival, price in continuations(via, 0, entered, paid, False):
                    if link["road"] == target and arrival < finish and price <= cost:
                        section = roads[target]
                        if not any(
                            denied(obj, mode, start + arrival, start + finish + 1)
                            for obj in (section, section["lanes"][0])
                        ):
                            return True
            return False

        def explore(key, offset, elapsed, weight, previous=None, branch=None):
            done = key == dest[0] and offset <= dest[1]
            end = dest[1] if done else lengths[key]
            # The only permissible revisit finishes strictly behind the starting position.
            if key in visited and visited[key] <= end:
                return
            options = list(continuations(key, offset, elapsed, weight, done))
            exits = []
            for move, finish, cost in options:
                if done:
                    candidates[finish] = min(candidates.get(finish, cost), cost)
                    return
                target = move["road"]
                if any(t <= finish and w <= cost for t, w in direct[target]):
                    continue
                if not shortcut(branch, target, finish, cost):
                    exits.append((target, finish, cost, move["turn"] == "uturn"))

            if not exits:
                return
            visited[key] = offset
            for target, finish, cost, _ in exits:
                direct[target].append((finish, cost))
            for target, finish, cost, uturn in exits:
                explore(target, 0, finish, cost, (key, options), previous if uturn else branch)
            for target, _, _, _ in exits:
                direct[target].pop()
            del visited[key]

        for when, weight in arrivals.items():
            explore(*origin, when, weight)
        arrivals = candidates
        if not arrivals:
            break
    return [(cost, ms) for ms, cost in arrivals.items()]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--seed", type=int, default=23)
    parser.add_argument("--maps", type=int, default=3)
    args = parser.parse_args()
    seed = args.seed
    maps = args.maps
    exe = args.exe.resolve()
    rng = random.Random(seed)
    counts = Counter()
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "g.json"
        for i in range(maps):
            data = grid(rng)
            ids = [r["id"] for r in data["roads"]]
            if len(ids) < 4:
                continue
            path.write_text(json.dumps(data))
            with Engine(exe, path) as plain, Engine(exe, path, "--prepare") as prep:
                for _ in range(40):
                    mode = rng.choice(MODES)
                    n = rng.choice([2, 2, 2, 3, 3, 4, 5])
                    locs = [at(rng.choice(ids), rng.choice([0, 0, 0.5, 1]))]
                    for _ in range(n - 1):
                        locs.append(at(rng.choice(ids), rng.choice([0.5, 1, 1, 0.25])))
                    depart = rng.choice([MONDAY, MONTH]) + rng.choice(
                        [-180, -75, -1, 0, 14, 59, 119, 240]
                    )
                    q = request(data, mode, *locs, departure=depart, reroute=rng.random() < 0.5)
                    valid = plans(data, q)
                    limits = [None]
                    if valid:
                        best = min(valid)
                        fastest = min(p[1] for p in valid)
                        limits += [
                            depart + (fastest + 999) // 1000,
                            depart + (fastest + 999) // 1000 - 1,
                            depart + best[1] // 1000 - 1,
                            depart + (best[1] + 999) // 1000,
                            depart + rng.randint(0, 600),
                        ]
                    else:
                        limits += [depart + 300]
                    for lim in limits:
                        qq = dict(q) if lim is None else dict(q, arrive_by=max(lim, depart))
                        ok = [
                            p for p in valid if lim is None or p[1] <= (max(lim, depart) - depart) * 1000
                        ]
                        for name, eng in (("plain", plain), ("prep", prep)):
                            reply = eng(qq)
                            counts["asked"] += 1
                            case = (seed, i, name, qq)
                            if not ok:
                                assert reply == {"error": "no_route"}, (
                                    case,
                                    reply.get("error", "routed"),
                                )
                                counts["refused"] += 1
                                continue
                            actual = (reply.get("weight_ms"), reply.get("time_ms"))
                            assert actual[0] == min(ok)[0] and actual in ok, (
                                case,
                                reply.get("error"),
                                actual,
                                min(ok),
                            )
                            for leg in range(n - 1):
                                keys = [s["road"] for s in reply["steps"] if s["leg"] == leg]
                                assert (
                                    keys[0] == locs[leg]["road"] and keys[-1] == locs[leg + 1]["road"]
                                ), case
                                if keys[0] == keys[-1] and locs[leg]["along"] > locs[leg + 1]["along"]:
                                    keys.pop()
                                assert len(keys) == len(set(keys)), (case, keys)
                            counts["routed"] += 1
    assert counts["routed"] and counts["refused"]
    print(json.dumps(dict(seed=seed, **counts)))


if __name__ == "__main__":
    main()
