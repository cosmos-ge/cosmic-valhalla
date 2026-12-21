"""Unobserved entries on multilane approaches with intervening signs, changes and merges."""

import argparse
import json
import random
import tempfile
from collections import Counter
from pathlib import Path

from common import ALL, Engine, at, lane, request, road, survey, turn
from oracle import oracle, prepared, verify_plan


def corridor(rng, n):
    widths = [2] * n
    for i in range(4, n - 1):
        widths[i] = rng.choice([2, 2, 2, 3, 4])
    roads = []
    for i, width in enumerate(widths):
        a, b = [[round(44.78 + j * 0.0013, 6), 41.75] for j in (i, i + 1)]
        delay = rng.choice([0, 1, 9])
        channels = []
        for k in range(width):
            moves = []
            if i + 1 < n:
                target = min(k + 1, widths[i + 1])
                if i >= 4 and rng.randrange(5) == 0:
                    target = rng.randint(1, widths[i + 1])
                moves = [turn(str(i + 1), lane=target, delay_s=delay)]
            attrs = {}
            if k and (i < 4 or rng.randrange(4)):
                attrs["change_left"] = [[0, 0.85]]
            if k + 1 < width and (i < 4 or rng.randrange(4)):
                attrs["change_right"] = [[0.1, 1]]
            channels.append(lane(ALL, *moves, **attrs))
        roads.append(road(str(i), [a, b], channels, speed_kph=rng.choice([30, 40, 60])))
    return survey(roads)


def check(exe, path, rng, graph, samples, counts):
    path.write_text(json.dumps(graph))
    data = prepared(graph)
    n = len(data)
    for mode in ALL:
        with (
            Engine(exe, path, "--prepare-once", "--stats") as indexed,
            Engine(exe, path) as ordinary,
        ):
            for i in range(samples):
                if i % 5 == 0:
                    k = n - 1 if i % 10 == 0 else rng.randrange(3, n)
                    target = rng.choice([None, 1, 2])
                    end = at(str(k), rng.choice([0.02, 0.6, 1]), target)
                origin = at(str(rng.randrange(3)), rng.choice([0.1, 0.45, 0.86]))
                q = request(graph, mode, origin, end, reroute=True)
                if i % 5 == 2:
                    q["delays"] = [dict(road=str(k - 1), seconds=30)]
                if i % 5 == 3:
                    q["blocked"] = [dict(road=str(k - 1), lane=rng.choice([1, 2]))]
                expected = oracle(data, q)
                result = indexed(q)
                assert result == ordinary(q), ("index", mode, i, q)
                counts["queries"] += 1
                if expected is None:
                    code = "no_route" if oracle(data, q, informed=True) is None else "lane_required"
                    assert result == {"error": code}, (mode, i, q, code, result.get("error"))
                    counts[code] += 1
                else:
                    assert result.get("weight_ms") == expected, (mode, i, q, expected)
                    verify_plan(data, q, result)
                    assert indexed.stats["indexed"]
                    counts["routed"] += 1
                    counts["reused"] += indexed.stats["reused"]
                    counts["overlay"] += indexed.stats["overlay"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--maps", type=int, default=3)
    parser.add_argument("--samples", type=int, default=20)
    parser.add_argument("--seed", type=int, default=42927)
    args = parser.parse_args()
    rng = random.Random(args.seed)
    counts = Counter()
    with tempfile.TemporaryDirectory() as tmp:
        for _ in range(args.maps):
            doc = corridor(rng, rng.randint(16, 45))
            check(args.exe, Path(tmp) / "network.json", rng, doc, args.samples, counts)
    assert counts["reused"] and counts["overlay"]
    print(json.dumps(dict(counts), sort_keys=True))


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("checks require Python assertions")
    main()
