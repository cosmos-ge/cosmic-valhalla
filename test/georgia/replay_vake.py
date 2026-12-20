"""Replay the synthetic Vake approach and render a self-contained offline inspection page."""

import argparse
import json
from itertools import product
from pathlib import Path

from common import HERE, Engine, at, request

PROFILES = [
    ("Car", "auto", ()),
    ("Bus", "bus", ()),
    ("Eligible taxi", "taxi", ("--taxi-through",)),
    ("Taxi without grant", "taxi", ()),
    ("Truck", "truck", ()),
    ("Moped", "moped", ()),
    ("Moped with grant", "moped", ("--two-wheels",)),
    ("Motorcycle", "motorcycle", ()),
    ("Motorcycle with grant", "motorcycle", ("--two-wheels",)),
]


def approach(exe, mode, grants):
    path = HERE / "fixtures/vake.json"
    data = json.loads(path.read_bytes())
    block = dict(road="avenue", lane=3, to="bus-turn", to_lane=1)
    with Engine(exe, path, *grants) as live, Engine(exe, path, "--prepare-once", *grants) as fast:
        for closed, lane, point in product((False, True), (None, 1, 2, 3), range(100)):
            q = request(
                data,
                mode,
                at("avenue", point / 100, lane),
                at("park", 1),
                reroute=True,
                blocked=[block] if closed else [],
            )
            yield closed, lane, point, live(q), fast(q)


def observation(reply):
    if "error" in reply:
        return reply["error"]
    first = reply["steps"][0]
    options = []
    for option in first.get("lane_options", [first]):
        changes = [[c["lane"], c["after_m"], c["by_m"], c["latest_start_m"]] for c in option["changes"]]
        options.append([option["entry_lane"], changes])
    return [
        first["exit_lane"],
        reply["distance_m"],
        reply["time_ms"] / 1000,
        options,
        "yield_to_bus" in first["warnings"],
    ]


def page(replay):
    doc = HERE.parents[1] / "docs/georgia"
    paired = json.loads((doc / "measurements.json").read_bytes())["paired"]
    stats = []
    for mode in (
        "auto",
        "bus",
        "taxi",
        "bicycle",
        "pedestrian",
        "motorcycle",
        "moped",
        "truck",
        "hiking",
    ):
        row = paired["shared-101-" + mode]
        times = []
        for regime in ("new_destination", "same_destination"):
            m = row[regime]
            times.append([m["p50_ratio"][1], m["us"][0][0] / 1000, m["us"][3][0] / 1000])
        stats.append(dict(mode="Car" if mode == "auto" else mode.title(), results=times))
    template = (doc / "vake.html.in").read_text(encoding="utf8")
    for key, value in [("__SURVEY__", replay), ("__STATS__", stats)]:
        encoded = json.dumps(value, separators=(",", ":"), allow_nan=False)
        template = template.replace(key, encoded.replace("<", r"\u003c"))
    return template


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    args = parser.parse_args()
    replay = []
    for label, mode, grants in PROFILES:
        rows = []
        for closed, lane, pos, ordinary, prepared in approach(args.exe.resolve(), mode, grants):
            if ordinary != prepared or ordinary.get("error") not in (None, "lane_required", "no_route"):
                raise ValueError(f"unexpected response for {label}, {closed=}, {lane=}, {pos=}")
            rows.append(observation(ordinary))
        replay.append(dict(label=label, permitted=mode == "bus" or bool(grants), rows=rows))
    print(page(replay))


if __name__ == "__main__":
    main()
