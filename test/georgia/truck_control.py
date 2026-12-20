"""Isolate the upstream truck low-class weight change on the paired benchmark's shared network."""

import argparse
import hashlib
import json
from collections import Counter
from pathlib import Path

from benchmark import actor, corpus, hashes, sha


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("baseline", type=Path)
    parser.add_argument("candidate", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("comparison checks require Python assertions")
    work = args.work.resolve()
    stamp = json.loads((work / "inputs.json").read_bytes())
    inputs = stamp["inputs"]
    if inputs["topology"] != "shared" or inputs["size"] != 101 or hashes(work) != stamp["generated"]:
        parser.error("use a verified shared 101 × 101 benchmark directory")
    measurements = Path(__file__).resolve().parents[2] / "docs/georgia/measurements.json"
    options = json.loads(measurements.read_bytes())["paired"]["shared-101-truck"]["options"]
    result = dict(backend=sha(args.baseline), candidate=sha(args.candidate))
    with (
        actor(args.baseline.resolve(), work, {}, "backend") as reference,
        actor(args.candidate.resolve(), work, {}, "fork") as fork,
    ):
        for regime in ("new_destination", "same_destination"):
            counts = Counter()
            issues = Counter()
            digest = hashlib.sha256()
            for a, b in corpus(101, 400, "shared", regime)[12:]:
                q = dict(
                    locations=[a, b],
                    costing="truck",
                    units="kilometers",
                    language="en-US",
                    costing_options={"truck": options},
                )
                # Only the newer actor subtracts one before adding the penalty.
                adjusted = dict(q, costing_options={"truck": dict(options, low_class_factor=2.5)})
                digest.update((json.dumps(q, sort_keys=True, separators=(",", ":")) + "\n").encode())
                expected = json.loads(reference(q)[4])
                for label, query in (("standard", q), ("adjusted", adjusted)):
                    actual = json.loads(fork(query)[4])
                    counts[label + "_replies"] += expected == actual
                    counts[label + "_shapes"] += (
                        expected["trip"]["legs"][0]["shape"] == actual["trip"]["legs"][0]["shape"]
                    )
                    if label == "adjusted":
                        for key in expected["trip"].keys() | actual["trip"].keys():
                            if expected["trip"].get(key) != actual["trip"].get(key):
                                issues[key] += 1
                counts["pairs"] += 1
            result[regime] = dict(counts=counts, adjusted_deltas=issues, requests=digest.hexdigest())
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    main()
