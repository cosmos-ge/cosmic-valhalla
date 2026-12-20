"""Fresh closure snapshots applied to a single immutable offline index."""

import argparse
import json
import random
import tempfile
from collections import Counter
from pathlib import Path

from common import ALL, Engine, at, request
from dense import district
from oracle import oracle, prepared, verify_plan


def updates(route, rng):
    i = rng.randrange(1, len(route) - 1)
    first, second = route[i : i + 2]
    road = first["road"]
    lane = first["exit_lane"]
    yield dict(blocked=[dict(road=road)])
    yield dict(blocked=[dict(road=road, lane=lane)])
    yield dict(blocked=[dict(road=road, lane=lane, to=second["road"], to_lane=first["next_lane"])])
    yield dict(delays=[dict(road=road, seconds=rng.randint(1, 150))])
    yield dict(delays=[dict(road=route[0]["road"], seconds=30)])
    yield dict(delays=[dict(road=route[-1]["road"], seconds=45)])
    yield dict(blocked=[dict(road=route[-1]["road"])])
    yield dict(blocked=[dict(road=route[0]["road"], lane=route[0]["entry_lane"])])


def check(exe, doc, mode, path, rng, batches, counts):
    network = prepared(doc)
    target = at(str(len(network) - 1), 0.8)
    with Engine(exe, path, "--prepare-once", "--stats") as router:
        for i in range(batches):
            start = at(str(i % 2), 0.1, 1)
            base = request(doc, mode, start, target, reroute=True)
            original = router(base)
            assert original["weight_ms"] == oracle(network, base)
            assert router.stats["indexed"]
            assert not router.stats["overlay"]
            if i == 0:
                # The first edit precedes publication of the destination tree.
                for _ in range(32):
                    changed = dict(base, delays=[dict(road=start["road"], seconds=20)])
                    assert router(changed)["weight_ms"] == oracle(network, changed)
                    assert router.stats["indexed"] and router.stats["overlay"]
                    counts["before" if not router.stats["reused"] else "after"] += 1
                    if router.stats["reused"]:
                        break
                assert router.stats["reused"]
            for change in updates(original["steps"], rng):
                q = dict(base, **change)
                reference = oracle(network, q)
                reply = router(q)
                if reference is None:
                    assert reply == {"error": "no_route"}, (mode, i, change)
                    counts["no_route"] += 1
                else:
                    assert reply.get("weight_ms") == reference, (
                        mode,
                        i,
                        change,
                        reference,
                        reply.get("weight_ms"),
                    )
                    verify_plan(network, q, reply)
                    assert router.stats["indexed"] and router.stats["overlay"]
                    counts["repair" if router.stats["repair"] else "unchanged"] += 1
                assert router(base) == original
        # A changed profile can open lanes. It needs its own solve.
        alternate = request(doc, "auto" if mode == "bus" else "bus", start, target)
        assert router(alternate)["weight_ms"] == oracle(network, alternate)
        assert not router.stats["indexed"] and not router.stats["overlay"]
    # An index built *with* a closure has no authority to prune the reopened graph.
    with Engine(exe, path, "--prepare-once", "--stats") as restricted:
        closed = dict(base, blocked=[dict(road=original["steps"][2]["road"])])
        restricted(closed)
        assert restricted(base) == original
        assert not restricted.stats["indexed"]


def moving_fix(exe, path):
    # A closure persists while the receiver moves, before any full tree is ready.
    doc = district(35, random.Random(3814))
    path.write_text(json.dumps(doc))
    dest = doc["roads"][-1]["id"]
    target = at(dest, 0.8)
    base = request(doc, "auto", at("0", 0, 1), target)
    with Engine(exe, path, "--prepare-once", "--stats") as cached, Engine(exe, path) as live:
        original = cached(base)
        closing = original["steps"][-3]["road"]
        edits = [dict(road=closing)]
        for index in range(6):
            q = dict(base, locations=[at("0", index / 20, 1), target], blocked=edits, reroute=True)
            result = cached(q)
            assert result == live(q) and "steps" in result
            assert cached.stats["overlay"] and cached.stats["repair"]
            if index:
                assert cached.stats["reused"], cached.stats
        assert cached(base) == original
        incoming = [
            dict(road=r["id"]) for r in doc["roads"] if r["shape"][-1] == doc["roads"][-1]["shape"][0]
        ]
        for closed in [incoming, [dict(road=dest)], [dict(road=dest, lane=j) for j in (1, 2)]]:
            for start in [at("0", 0.1), at("0", 0.5, 1)]:
                update = dict(base, locations=[start, target], blocked=closed, reroute=True)
                assert cached(update) == live(update) == {"error": "no_route"}
            assert cached(base) == original


def main():
    p = argparse.ArgumentParser()
    p.add_argument("exe", type=Path)
    p.add_argument("--size", type=int, default=8)
    p.add_argument("--seed", type=int, default=12837)
    p.add_argument("--batches", type=int, default=2)
    args = p.parse_args()
    rng = random.Random(args.seed)
    doc = district(args.size, rng)
    counts = Counter()
    with tempfile.TemporaryDirectory() as folder:
        path = Path(folder) / "district.json"
        path.write_text(json.dumps(doc))
        for mode in ALL:
            check(args.exe.resolve(), doc, mode, path, rng, args.batches, counts)
        moving_fix(args.exe.resolve(), path)
    assert all(counts[k] for k in ("no_route", "repair", "unchanged", "before", "after"))
    print(json.dumps(counts, sort_keys=True))


if __name__ == "__main__":
    main()
