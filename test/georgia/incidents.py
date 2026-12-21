"""Measure the same dynamic reroutes with and without an offline policy index."""

import argparse
import hashlib
import json
import random
import tempfile
from collections import defaultdict
from pathlib import Path
from statistics import median

from benchmark import describe, sha
from common import ALL, Engine, at, request
from dense import district


def summarize(records):
    ordinary, prepared = [[row[name][0] for row in records] for name in ("ordinary", "prepared")]
    return dict(
        samples=len(records),
        ordinary_first=sum(row["ordinary_first"] for row in records),
        repaired=sum(row["repair"] for row in records),
        changed_paths=sum(row["changed"] for row in records),
        median_settled={
            name: median(row[name][1] for row in records) for name in ("ordinary", "prepared")
        },
        timings=dict(ordinary=describe(ordinary), prepared=describe(prepared)),
        p50_ratio=round(median(ordinary) / median(prepared), 2),
    )


def run(exe, path, doc, mode, probes):
    events = defaultdict(list)
    target = at(str(len(doc["roads"]) - 1), 0.8)
    digest = hashlib.sha256()
    # A separate worker chooses an interior road on the clear path for each closure.
    with Engine(exe, path) as scout:
        clear = [
            scout(request(doc, mode, origin, target, reroute=True, format="navigation"))
            for origin, _, _ in probes
        ]
    with (
        Engine(exe, path, "--stats") as ordinary,
        Engine(exe, path, "--stats", "--prepare-once") as cached,
    ):
        warm = request(doc, mode, at("0", 0.1, 1), target, reroute=True, format="navigation")
        warmups = 0
        for _ in range(128):
            assert ordinary(warm) == cached(warm)
            warmups += 1
            if cached.stats.get("reused"):
                break
        assert cached.stats["reused"]
        for i, (origin, event, delay) in enumerate(probes):
            # Vary the approaching lane, the delayed road and the delay. Neither engine
            # can answer from a previously computed route for this exact snapshot.
            q = request(
                doc,
                mode,
                origin,
                target,
                reroute=True,
                format="navigation",
                delays=[dict(road=event, seconds=delay)],
            )
            if i % 4 in (0, 2):
                route = clear[i]["sections"]
                middle = route[len(route) // 2][0]
                if i % 4 == 0:
                    q["blocked"] = [dict(road=middle)]
                else:
                    q["delays"][0]["road"] = middle
            digest.update(json.dumps(q, sort_keys=True, separators=(",", ":")).encode() + b"\n")
            runs = [("ordinary", ordinary), ("prepared", cached)]
            replies = []
            # Each four-probe block has the same event mix. Swap order per block.
            if (i // 4) % 2:
                runs.reverse()
            record = dict(ordinary_first=runs[0][0] == "ordinary")
            for name, engine in runs:
                answer = engine(q)
                assert "polyline6" in answer and answer["steps"]
                replies.append(answer)
                record[name] = (engine.stats["ns"], engine.stats["settled"])
            assert replies[0] == replies[1], (mode, i)
            if i % 4 == 0:
                assert all(row[0] != middle for row in replies[0]["sections"])
            assert cached.stats["overlay"] and cached.stats["reused"]
            record["changed"] = replies[0]["sections"] != clear[i]["sections"]
            record["repair"] = cached.stats["repair"]
            kind = {0: "closure", 2: "on_route_delay"}.get(i % 4, "sampled_delay")
            events[kind].append(record)
    groups = {kind: summarize(records) for kind, records in events.items()}
    if not len(probes) % 8:
        assert all(g["ordinary_first"] * 2 == g["samples"] for g in groups.values())
    return dict(
        samples=len(probes),
        warmups=warmups,
        requests_sha256=digest.hexdigest(),
        events=groups,
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("--size", type=int, default=24)
    parser.add_argument("--samples", type=int, default=200)
    parser.add_argument("--seed", type=int, default=55118)
    args = parser.parse_args()
    if not __debug__ or args.samples <= 0 or not 10 <= args.size <= 64:
        parser.error("enable assertions, choose size 10..64 and a positive sample count")
    rng = random.Random(args.seed)
    doc = district(args.size, rng)
    rows = len(doc["roads"])
    # Keep the first half of the grid for origins and use the far corner for the destination.
    probes = [
        (
            at(str(rng.randrange(rows // 2)), rng.choice([0, 0.1, 0.23]), rng.randint(1, 2)),
            str(rng.randrange(rows)),
            rng.randrange(1, 300),
        )
        for i in range(args.samples)
    ]
    assert all(x[1:] != y[1:] for x, y in zip(probes, probes[1:]))
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / "district.json"
        path.write_text(json.dumps(doc))
        report = dict(
            size=args.size,
            roads=rows,
            seed=args.seed,
            binary_sha256=sha(args.exe),
            survey_sha256=sha(path),
            modes={mode: run(args.exe.resolve(), path, doc, mode, probes) for mode in ALL},
        )
        print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
