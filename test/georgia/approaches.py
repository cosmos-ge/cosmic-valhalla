"""Large synthetic arrival-window checks for a release build with traffic support."""

import argparse
import json
import random
import tempfile
from pathlib import Path

from common import MOTOR, Engine, at, request
from dense import district, point
from oracle import length_mm
from traffic import PINS, file_bytes, frame, row


def replay_crossing(roads, reply, queue):
    """Reprice the directed survey movements independently of the engine's step times."""
    elapsed, changes, turns = 0, 0, 0
    steps = reply["steps"]
    for i, step in enumerate(steps):
        road = roads[int(step["road"])]
        assert step["from"] == 0 and step["to"] == 1 and road["speed_kph"] == 36
        travel = (length_mm(road) + 9) // 10
        entry, leave = step["entry_lane"], step["exit_lane"]
        if entry != leave:
            key = "change_left" if entry > leave else "change_right"
            assert road["lanes"][entry - 1][key]
            changes += 1
        if i + 1 < len(steps):
            nxt = steps[i + 1]
            assert step["next_lane"] == nxt["entry_lane"]
            (movement,) = [
                m
                for m in road["lanes"][leave - 1]["to"]
                if (m["road"], m["lane"]) == (nxt["road"], nxt["entry_lane"])
            ]
            travel += movement["delay_s"] * 1000
            assert movement["turn"] == step["turn"]
            turns += movement["turn"] != "through"
        else:
            assert elapsed >= 3600000
        assert step["time_ms"] == travel
        elapsed += travel
    assert reply["time_ms"] == elapsed
    assert reply["weight_ms"] == elapsed + changes * 1500 + queue
    return elapsed, changes, turns


def exercise(executable, directory, size, case):
    graph = district(size, random.Random(3))
    roads = graph["roads"]
    first, goal = roads[0], roads[-1]
    if case in ("nearby", "nearby_closed"):
        by_shape = {tuple(map(tuple, r["shape"])): r for r in roads}
        first = by_shape[tuple(point(2, 2)), tuple(point(2, 3))]
        goal = by_shape[tuple(point(4, 5)), tuple(point(5, 5))]
    goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=510, to_minute=540)]
    queue = 1_800_000
    if case == "nearby_closed":
        goal["closed"][0]["from_minute"] = 480
        queue = 0
    if case in ("opening", "two_windows"):
        goal["closed"] = [dict(modes=MOTOR, days=[1], from_minute=500, to_minute=502)]
        queue = 0
        if case == "two_windows":
            goal["closed"].append(dict(modes=MOTOR, days=[1], from_minute=505, to_minute=535))
            queue = 300_000
    via = []
    if case in ("pickups", "pickup_queue"):
        via = [at(roads[len(roads) // 3]["id"], 0.3), at(roads[len(roads) // 2]["id"], 0.5)]
    packet = frame(graph, row(first["id"], queue)) if queue else frame(graph)
    source = directory / "survey.json"
    traffic = directory / "traffic.json"
    source.write_bytes(file_bytes(graph))
    traffic.write_bytes(file_bytes(packet))
    options = (*PINS, "--package-sha256", packet["package_sha256"], "--traffic", traffic, "--stats")
    outcomes = []
    for flags in [(), ("--prepare-once",)]:
        with Engine(executable, source, *options, *flags) as route:
            for lane in (1, None):
                q = request(
                    graph, "auto", at(first["id"], 0, lane), *via, at(goal["id"], 1), reroute=True
                )
                answer = route(q)
                if case in ("crossing", "opening"):
                    assert "steps" in answer, answer.get("error")
                    steps = answer["steps"]
                    assert steps[-1]["road"] == goal["id"]
                    reopening = (goal["closed"][0]["to_minute"] - 480) * 60_000
                    assert answer["time_ms"] - steps[-1]["time_ms"] >= reopening
                    assert answer["traffic"]["penalty_ms"] == queue
                    assert len(set(s["road"] for s in steps)) == len(steps)
                    if case == "crossing":
                        shape = answer["shape"]
                        assert len(set(map(tuple, shape))) == len(shape)
                        assert len(steps) == 2 * size - 1
                        expected = {128: (3_611_558, 20, 5), 140: (3_611_228, 88, 47)}[size]
                        assert answer["weight_ms"] == expected[0] + expected[1] * 1500 + queue
                        if lane:
                            assert replay_crossing(roads, answer, queue) == expected
                    assert route.stats["scheduled"] and route.stats["settled"] <= 500_000
                else:
                    expected = "no_route" if case in ("pickups", "nearby_closed") else "traffic_conflict"
                    assert answer == {"error": expected}, (case, flags, lane, answer.get("error"))
                outcomes.append(answer)
    assert outcomes[:2] == outcomes[2:]
    print(
        json.dumps(
            dict(
                case=case,
                lanes=2 * len(roads),
                queries=len(outcomes),
                result=outcomes[0].get("error", "routed"),
            )
        ),
        flush=True,
    )


def local_bypass(executable, directory):
    # A few blocks with a queue on both endpoints, embedded in a much larger district.
    graph = district(178, random.Random(3))
    graph["roads"][1262]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=510, to_minute=540)]
    packet = frame(graph, row("1249", 1_800_000), row("2682", 120_000))
    source = directory / "survey.json"
    traffic = directory / "traffic.json"
    source.write_bytes(file_bytes(graph))
    traffic.write_bytes(file_bytes(packet))
    options = (*PINS, "--package-sha256", packet["package_sha256"], "--traffic", traffic, "--stats")
    settled = []
    for flags in [(), ("--prepare-once",)]:
        with Engine(executable, source, *options, *flags) as route:
            for entry in (1, None):
                for via in ([], [at("2682", 0.25)]):
                    q = request(graph, "auto", at("1249", 0, entry), *via, at("2682", 1), reroute=True)
                    control = route(dict(q, blocked=[dict(road="1262")]))
                    answer = route(q)
                    assert answer == control
                    assert answer["weight_ms"] == 2_005_329 + len(via)
                    assert answer["traffic"]["penalty_ms"] == 1_920_000
                    if entry:
                        assert route.stats["scheduled"]
                    settled.append(route.stats["settled"])
    assert max(settled) < 1000, settled
    print(
        json.dumps(
            dict(
                case="local_bypass",
                lanes=2 * len(graph["roads"]),
                queries=len(settled),
                controls=len(settled),
                visits=settled,
            )
        )
    )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        for size, case in [
            (50, "opening"),
            (50, "two_windows"),
            (52, "pickups"),
            (60, "pickup_queue"),
            (65, "pickups"),
            (90, "nearby"),
            (128, "crossing"),
            (140, "crossing"),
            (178, "nearby"),
            (178, "nearby_closed"),
        ]:
            exercise(args.executable, Path(folder), size, case)
        local_bypass(args.executable, Path(folder))


if __name__ == "__main__":
    main()
