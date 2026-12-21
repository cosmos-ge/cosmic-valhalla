"""Compare noisy fixes with known lane boundaries on a rotated synthetic junction."""

import argparse
import json
import math
import random
import tempfile
from collections import Counter
from pathlib import Path

from common import Engine, MOTOR, at, lane, request, road, survey


def junction(degrees, widths):
    theta = math.radians(degrees)
    east, north = math.sin(theta), math.cos(theta)

    def point(x, y):
        return [
            round(44.75 + (x * east + y * north) / 82960, 6),
            round(41.71 + (x * north - y * east) / 111195, 6),
        ]

    offsets = [0]
    for w in widths:
        offsets.append(offsets[-1] + w)
    outer = offsets[-1] / 100
    frontage = outer + 3.75
    roads = [
        road(
            "main", [point(-120, 0), point(0, 0)], [lane(MOTOR) for _ in widths], lane_edges_cm=offsets
        ),
        road("twin", [point(0, 0), point(-120, 0)], [lane(MOTOR)], lane_edges_cm=[0, 360]),
        road(
            "service",
            [point(-120, frontage), point(0, frontage)],
            [lane(MOTOR)],
            lane_edges_cm=[-175, 175],
        ),
        road("cross", [point(0, -45), point(0, 45)], [lane(MOTOR)], lane_edges_cm=[-175, 175]),
    ]
    return roads, point, offsets


def probes(rng, count, bearing, point, offsets):
    for i in range(count):
        lane_number = i % (len(offsets) - 1) + 1
        lo, hi = offsets[lane_number - 1], offsets[lane_number]
        right = rng.uniform(lo + 45, hi - 45) / 100
        remaining = rng.uniform(0.5, 36)
        accuracy = rng.choice([0.6, 1.5, 3, 5])
        lon, lat = point(-remaining, right)
        for headed in [False, True]:
            p = dict(lon=lon, lat=lat, accuracy=accuracy)
            if headed:
                p.update(
                    heading=round((bearing + rng.uniform(-8, 8)) % 360, 2),
                    heading_accuracy=8,
                    lane=lane_number,
                )
            # In this local coordinate system the gap to each strip is known analytically.
            cross = math.inf if headed else max(0, remaining - 1.75)
            service = offsets[-1] / 100 + 2 - right
            gap = min(cross, service)
            expected = (
                "match"
                if gap > 2 * accuracy + 0.25
                else "ambiguous"
                if gap < 2 * accuracy - 0.25
                else None
            )
            yield MOTOR[i % len(MOTOR)], p, headed, expected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--samples", type=int, default=60)
    parser.add_argument("--seed", type=int, default=224810)
    args = parser.parse_args()
    rng = random.Random(args.seed)
    counts = Counter()
    with tempfile.TemporaryDirectory() as tmp:
        file = Path(tmp) / "junction.json"
        for i, bearing in enumerate(range(0, 360, 15)):
            widths = [rng.randrange(280, 390) for _ in range(1 + i % 4)]
            roads, point, offsets = junction(bearing, widths)
            cases = list(probes(rng, args.samples, bearing, point, offsets))
            rng.shuffle(roads)
            for measured in [True, False]:
                if not measured:
                    for r in roads:
                        del r["lane_edges_cm"]
                doc = survey(roads)
                file.write_text(json.dumps(doc))
                with Engine(args.exe, file) as engine:
                    for mode, p, headed, expected in cases:
                        result = engine(request(doc, mode, p, at("main", 1), reroute=headed))
                        if "error" in result:
                            actual = result["error"]
                            if actual == "ambiguous_location":
                                actual = "ambiguous"
                            else:
                                assert not measured and actual == "unsnappable", (i, measured, p, result)
                        else:
                            assert [s["road"] for s in result["steps"]] == ["main"]
                            assert result["steps"][0]["entry_lane"] == p.get("lane")
                            actual = "match"
                        if measured and expected:
                            assert actual == expected, (bearing, p, actual, expected)
                        key = "measured" if measured else "estimated"
                        counts[f"{key}_{actual}"] += 1
    assert counts["measured_match"] > counts["estimated_match"] > 0 and counts["measured_ambiguous"]
    print(json.dumps(dict(counts), sort_keys=True))


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("checks require Python assertions")
    main()
