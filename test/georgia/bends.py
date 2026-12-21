"""Ground truth along offset lanes on both sides of surveyed bends."""

import argparse
import json
import math
import random
import tempfile
from collections import Counter
from pathlib import Path

from common import ALL, Engine, at, lane, request, road, survey, turn


def bend(angle, width, count, gap, split):
    radians = math.radians(angle)
    sign = 1 if angle > 0 else -1
    dx, dy = math.cos(radians), math.sin(radians)

    def point(x, y):
        return [round(44.78 + x / 82960, 6), round(41.75 + y / 111195, 6)]

    def along(offset, t):
        # Intersect the two parallel lines displaced from the survey centreline.
        d = sign * offset
        x, y = d * math.tan(radians / 2), -d
        return (x + t, y) if t < 0 else (x + dx * t, y + dy * t)

    def line(offset):
        return [point(*along(offset, t)) for t in (-120, 0, 120)]

    boundaries = sorted(sign * i * width for i in range(count + 1))
    main = line(0)
    channels = [lane(ALL) for _ in range(count)]
    service = road(
        "service", line(count * width / 100 + 1.75 + gap), [lane(ALL)], lane_edges_cm=[-175, 175]
    )
    if split:
        before = [lane(ALL, turn("main", lane=i + 1)) for i in range(count)]
        roads = [
            road("before", main[:2], before, lane_edges_cm=boundaries),
            road("main", main[1:], channels, lane_edges_cm=boundaries),
        ]
    else:
        roads = [road("main", main, channels, lane_edges_cm=boundaries)]
    return [*roads, service], point, along


def run(args):
    rng = random.Random(args.seed)
    stats = Counter()
    lane_only = Counter()
    observed = Counter()
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "survey.json"
        for angle in (10, 20, 30, 45, 60, 90):
            for split in [False, True] if angle <= 45 else [False]:
                for sign in [1, -1]:
                    for count in (2, 3, 4):
                        width = rng.randrange(290, 390)
                        roads, point, along = bend(
                            sign * angle, width, count, rng.uniform(0.5, 1.5), split
                        )
                        rng.shuffle(roads)
                        doc = survey(roads)
                        path.write_text(json.dumps(doc))
                        with Engine(args.exe, path) as engine:
                            for i in range(args.samples):
                                t = rng.uniform(-12, 12)
                                x, y = along((count - 0.5) * width / 100, t)
                                accuracy = rng.choice([0.5, 1, 1.5, 2, 3])
                                radius = accuracy * math.sqrt(rng.random())
                                theta = rng.random() * math.tau
                                lon, lat = point(
                                    x + radius * math.cos(theta), y + radius * math.sin(theta)
                                )
                                course = 90 - (0 if t < 0 else sign * angle)
                                pos = dict(
                                    lon=lon,
                                    lat=lat,
                                    accuracy=accuracy,
                                    heading=(course + rng.uniform(-5, 5)) % 360,
                                    heading_accuracy=5,
                                )
                                if i % 2:
                                    pos["lane"] = count if sign == 1 else 1
                                for reroute in (True, False):
                                    # Ask for each destination so a snap to the other
                                    # disconnected street can't hide behind a refusal.
                                    q = request(
                                        doc, ALL[i % len(ALL)], pos, at("main", 1), reroute=reroute
                                    )
                                    got = engine(q)
                                    other = engine(dict(q, locations=[pos, at("service", 1)]))
                                    if "lane" in pos:
                                        lane_only[got.get("error", "correct")] += 1
                                        better = dict(pos, lane_count=count)
                                        known = engine(dict(q, locations=[better, at("main", 1)]))
                                        alt = engine(dict(q, locations=[better, at("service", 1)]))
                                        if "error" in known:
                                            assert "error" in got and known == alt
                                            assert known["error"] in (
                                                "ambiguous_location",
                                                "unsnappable",
                                            )
                                            observed[known["error"]] += 1
                                        else:
                                            assert alt == {"error": "no_route"}
                                            assert [s["road"] for s in known["steps"]] in (
                                                ["before", "main"],
                                                ["main"],
                                            )
                                            if "error" not in got:
                                                assert known == got
                                            else:
                                                observed["resolved"] += 1
                                            observed["correct"] += 1
                                    if "error" in got:
                                        assert got["error"] in ("ambiguous_location", "unsnappable"), (
                                            angle,
                                            split,
                                            i,
                                            got,
                                        )
                                        assert other == got
                                        stats[got["error"]] += 1
                                    else:
                                        assert [s["road"] for s in got["steps"]] in (
                                            ["before", "main"],
                                            ["main"],
                                        )
                                        assert other == {"error": "no_route"}, (angle, split, i, other)
                                        stats["correct"] += 1
    assert stats["correct"] > stats.total() // 4 and stats["ambiguous_location"]
    if args.samples >= 20:
        assert observed["resolved"] > 0
    assert lane_only["correct"] + observed["resolved"] == observed["correct"]
    print(
        json.dumps(
            dict(seed=args.seed, fixes=stats.total(), **stats, lane_only=lane_only, observed=observed)
        )
    )


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--samples", type=int, default=20)
    parser.add_argument("--seed", type=int, default=49702)
    if not __debug__:
        parser.error("tests require Python assertions")
    run(parser.parse_args())
