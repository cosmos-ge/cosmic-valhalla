"""Exhaust every path in directed diamonds and sample each local minute of each traversal."""

import argparse
import json
import random
import tempfile
from collections import Counter
from datetime import datetime, timedelta, timezone
from functools import lru_cache
from pathlib import Path

from common import ALL, MONDAY, Engine, at, lane, request, road, survey, turn
from oracle import length_mm

TBILISI = timezone(timedelta(hours=4))
MONTH = int(datetime(2026, 2, 1, tzinfo=TBILISI).timestamp())
CAP = {"bicycle": 20, "pedestrian": 5, "hiking": 5}


@lru_cache(maxsize=1024)
def local(minute):
    now = datetime.fromtimestamp(minute * 60, TBILISI)
    return now.month, now.isoweekday(), now.hour * 60 + now.minute


def denied(item, mode, start, end):
    for rule in item.get("closed", []):
        if mode not in rule["modes"]:
            continue
        for stamp in range(start // 60000, max(end - 1, start) // 60000 + 1):
            month, weekday, minute = local(stamp)
            if "months" in rule:
                if month in rule["months"]:
                    return True
                continue
            opening, closing = rule["from_minute"], rule["to_minute"]
            if closing < opening:
                if minute < closing:
                    weekday = (weekday - 2) % 7 + 1
                    minute += 1440
                closing += 1440
            if weekday in rule["days"] and opening <= minute < closing:
                return True
    return False


def calendar(rng):
    if rng.random() > 0.46:
        return {}
    orders = []
    for _ in range(rng.randint(1, 2)):
        modes = sorted(rng.sample(ALL, rng.randint(3, 9)))
        rule = rng.choice(
            [
                dict(months=[rng.choice([1, 2])]),
                dict(days=[6], from_minute=1438, to_minute=rng.randint(0, 3)),
                dict(days=[7], from_minute=0, to_minute=rng.randint(1, 6)),
                dict(days=[1, 2], from_minute=478, to_minute=rng.randint(480, 484)),
                dict(days=[1], from_minute=481, to_minute=500),
            ]
        )
        orders.append(dict(modes=modes, **rule))
    return dict(closed=orders)


def diamond(rng):
    choices = [["in"], ["lower", "upper"], ["via"], ["direct", "alternate"], ["out"]]
    roads = []
    for i, group in enumerate(choices):
        for name in group:
            links = []
            if i + 1 < len(choices):
                for target in choices[i + 1]:
                    links.append(turn(target, delay_s=rng.choice([0, 7, 29, 60]), **calendar(rng)))
            roads.append(
                road(
                    name,
                    [[44.74 + j * 0.001, 41.73] for j in (i, i + 1)],
                    [lane(ALL, *links, **calendar(rng))],
                    speed_kph=rng.choice([8, 18, 36]),
                    flags=["protected"],
                    **calendar(rng),
                )
            )
    return survey(roads)


def enumerate_trips(data, q, penalties=None):
    mode = q["mode"]
    roads = {r["id"]: r for r in data["roads"]}
    paths = set()

    def step(key, start, history, reserve):
        if penalties:
            reserve += penalties.get(key, 0)
        r = roads[key]
        channel = r["lanes"][0]
        speed = min(r["speed_kph"], CAP.get(mode, 36))
        length = length_mm(r)
        sections = [length]
        if key == "via" and len(q["locations"]) == 3:
            sections = [(length + 1) // 2, length // 2]
            history += (key,)
        travel = sum((36 * part + 10 * speed - 1) // (10 * speed) for part in sections)
        arrive = start + travel
        for link in channel["to"] or [None]:
            end = arrive + (link["delay_s"] * 1000 if link else 0)
            latest = end + reserve
            if denied(r, mode, start, latest) or denied(channel, mode, start, latest):
                continue
            if link is None:
                paths.add((latest - q["departure"] * 1000, history + (key,)))
            elif not denied(link, mode, arrive, latest + (end == arrive)):
                step(link["road"], end, history + (key,), reserve)

    step("in", q["departure"] * 1000, (), 0)
    return paths


def main():
    p = argparse.ArgumentParser()
    p.add_argument("executable")
    p.add_argument("--seed", type=int, default=58623)
    p.add_argument("--maps", type=int, default=8)
    args = p.parse_args()
    assert __debug__
    rng = random.Random(args.seed)
    counts = Counter()
    with tempfile.TemporaryDirectory() as temp:
        path = Path(temp) / "diamond.json"
        for i in range(args.maps):
            data = diamond(rng)
            path.write_text(json.dumps(data))
            with (
                Engine(args.executable, path) as ordinary,
                Engine(args.executable, path, "--prepare") as prepared,
            ):
                for mode in ALL:
                    for base in (MONDAY, MONTH):
                        for delta in (-180, -75, -1, 0, 14, 59, 119, 240):
                            for via in ([], [at("via", 0.5)]):
                                q = request(
                                    data,
                                    mode,
                                    at("in"),
                                    *via,
                                    at("out", 1),
                                    departure=base + delta,
                                    reroute=delta % 2 != 0,
                                )
                                paths = enumerate_trips(data, q)
                                fastest = min(paths)[0] if paths else 90000
                                limit = max(0, (fastest + (999 if (i + delta) % 2 else -1)) // 1000)
                                bounded = dict(q, arrive_by=q["departure"] + limit)
                                for query, expected in [
                                    (q, paths),
                                    (bounded, {p for p in paths if p[0] <= limit * 1000}),
                                ]:
                                    for engine in (ordinary, prepared):
                                        reply = engine(query)
                                        case = (
                                            args.seed,
                                            i,
                                            mode,
                                            base,
                                            delta,
                                            via,
                                            query.get("arrive_by"),
                                        )
                                        if not expected:
                                            assert reply == {"error": "no_route"}, (case, reply)
                                            counts["refused"] += 1
                                        else:
                                            cost = min(expected)[0]
                                            assert reply.get("time_ms") == cost, (case, expected, reply)
                                            assert reply["weight_ms"] == cost
                                            assert (
                                                cost,
                                                tuple(s["road"] for s in reply["steps"]),
                                            ) in expected
                                            counts["routed"] += 1
    assert counts["routed"] and counts["refused"]
    print(json.dumps(dict(seed=args.seed, replies=counts.total(), **counts)))


if __name__ == "__main__":
    main()
