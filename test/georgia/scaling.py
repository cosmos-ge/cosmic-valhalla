"""Release-only stress tests for lane frontiers, scheduled pickups and prepared reroutes."""

import argparse
import json
import random
import tempfile
from pathlib import Path

from approaches import replay_crossing
from common import MONDAY, MOTOR, Engine, at, lane, request, road, survey, turn
from dense import district
from limits import crossings
from oracle import prepared, verify_plan
from traffic import PINS, file_bytes, frame, row


def exercise(exe, folder, size, case, expected):
    graph = district(size, random.Random(3))
    roads = graph["roads"]
    last = str(len(roads) - 1)
    source = folder / "district.json"
    options = ["--stats"]
    if case == "crossing":
        opening, timing = {205: (90, (5_410_840, 70, 49)), 250: (115, (6_910_982, 52, 13))}[size]
        roads[-1]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=510, to_minute=480 + opening)]
        snapshot = frame(graph, row("0", 1_800_000))
        traffic = folder / "traffic.json"
        traffic.write_bytes(file_bytes(snapshot))
        options += [*PINS, "--package-sha256", snapshot["package_sha256"], "--traffic", traffic]
        stops = [at(last, 1)]
    elif case == "pickup":
        stops = [at(last, 0.5), at("5", 1)]
    else:
        stops = [at(last, 0.5), at("0", 0.3), at(last, 0.3), at("0", 1)]
    source.write_bytes(file_bytes(graph))

    originals = {}
    for indexed in [False, True]:
        flags = ["--prepare-once"] if indexed else []
        with Engine(exe, source, *options, *flags) as route:
            for lane in [1, None]:
                q = request(graph, "auto", at("0", 0, lane), *stops, reroute=True, budget_ms=5000)
                if not indexed and lane:
                    assert route(dict(q, budget_ms=1)) == {"error": "deadline_exceeded"}
                answer = route(q)
                assert answer.get("weight_ms") == expected, (case, lane, answer.get("error"))
                if indexed:
                    assert answer == originals[lane]
                else:
                    originals[lane] = answer
                stats = route.stats
                assert stats["scratch"] <= 256 << 20
                if case == "crossing":
                    assert stats["scheduled"] and answer["traffic"]["penalty_ms"] == 1_800_000
                    if lane:
                        assert replay_crossing(roads, answer, 1_800_000) == timing
                        assert len(answer["steps"]) == 2 * size - 1
                        assert len(set(map(tuple, answer["shape"]))) == len(answer["shape"])
                        assert timing[0] - answer["steps"][-1]["time_ms"] >= opening * 60_000
                else:
                    ids = sorted({int(step["road"]) for step in answer["steps"]})
                    data = prepared({"roads": [roads[i] for i in ids]})
                    verify_plan(dict(zip(ids, data)), q, answer)
                    if indexed:
                        assert stats["indexed"] and stats["settled"] < len(roads)
                print(
                    json.dumps(
                        dict(
                            case=case,
                            lanes=2 * len(roads),
                            lane=lane,
                            prepared=indexed,
                            weight_ms=answer["weight_ms"],
                            **stats,
                        )
                    ),
                    flush=True,
                )
            if indexed and case == "pickup":
                warm(route, graph)


def warm(route, graph):
    # More than 166,666 lanes, with a moving origin and one destination.
    goal = at("5", 1)
    answers = {}
    for i in range(512):
        origin = i % 4
        q = request(graph, "auto", at(str(origin), 0, 1), goal, reroute=True)
        answer = route(q)
        assert "steps" in answer and answer == answers.setdefault(origin, answer)
        assert route.stats["maintenance"] <= 4096
        if route.stats["reused"]:
            print(json.dumps(dict(case="warm", calls=i + 1, **route.stats)), flush=True)
            return
    raise AssertionError("destination was never reused")


def appointment(exe, folder):
    size = 160
    graph = crossings(size)
    source = folder / "crossings.json"
    source.write_bytes(file_bytes(graph))
    end = str(len(graph["roads"]) - 1)
    middle = str(len(graph["roads"]) // 2)
    q = request(
        graph,
        "bicycle",
        at("0", 0, 1),
        at(middle, 0.5),
        at(end, 1),
        reroute=True,
        budget_ms=5000,
        arrive_by=MONDAY + 7228,
    )
    with Engine(exe, source, "--stats") as route:
        answer = route(q)
        assert answer.get("weight_ms") == 17_045_041, answer.get("error")
        assert answer["time_ms"] <= 7_228_000
        assert route.stats["scheduled"] and route.stats["scratch"] <= 64 << 20
        assert any(s["turn"] == "stop" and s["road"] == middle for s in answer["steps"])
        print(
            json.dumps(
                dict(
                    case="appointment",
                    lanes=2 * len(graph["roads"]),
                    weight_ms=answer["weight_ms"],
                    **route.stats,
                )
            ),
            flush=True,
        )
        assert route(dict(q, arrive_by=MONDAY + 7159)) == {"error": "no_route"}


def million(exe, folder):
    # Four lanes on each of exactly 250,000 directed roads.
    width, height = 1405, 45
    directions = [(0, 1), (1, 0), (0, -1), (-1, 0)]

    def point(x, y):
        return [round(44.4 + x * 0.00081, 6), round(41.72 + y * 0.00061, 6)]

    def name(x, y, direction=1):
        return str((x * height + y) * 4 + direction)

    def section(number):
        block, direction = divmod(number, 4)
        x, y = divmod(block, height)
        dx, dy = directions[direction]
        u, v = x + dx, y + dy
        if not (0 <= u < width and 0 <= v < height):
            return None
        channels = []
        for index, delta in enumerate([-1, 0, 0, 1], 1):
            onward = (direction + delta) % 4
            a, b = directions[onward]
            moves = []
            if 0 <= u + a < width and 0 <= v + b < height:
                kind = {-1: "left", 0: "through", 1: "right"}[delta]
                moves.append(turn(name(u, v, onward), kind, lane=index, delay_s=0))
            channel = lane(["auto"], *moves)
            if index > 1:
                channel["change_left"] = [[0, 1]]
            if index < 4:
                channel["change_right"] = [[0, 1]]
            channels.append(channel)
        return road(str(number), [point(x, y), point(u, v)], channels, speed_kph=36)

    extent = [point(0, 0), point(width - 1, height - 1)]
    graph = survey([road("bounds", extent, [lane(["auto"])])])
    del graph["roads"]
    source = folder / "million.json"
    count = 0
    with source.open("wb") as output:
        output.write(file_bytes(graph)[:-1] + b',"roads":[')
        for number in range(width * height * 4):
            segment = section(number)
            if segment:
                if count:
                    output.write(b",")
                output.write(file_bytes(segment))
                count += 1
        output.write(b"]}")
    assert count == 250_000
    first, mid, last = name(0, 0), name(width // 2, height - 1), name(width - 2, height - 1)
    original = []
    for indexed in [False, True]:
        flags = ["--prepare-once"] if indexed else []
        with Engine(exe, source, "--stats", *flags) as route:
            for case, (stops, weight) in enumerate(
                [
                    ([at(last, 1)], 9_740_835),
                    ([at(mid, 0.5), at(last, 1)], 9_740_835),
                    ([at(last, 0.5), at(first, 0.5), at(last, 1)], 29_222_503),
                    ([at(first, 1)], 6_723),
                ]
            ):
                q = request(graph, "auto", at(first, 0, 2), *stops, budget_ms=5000)
                answer = route(q)
                assert answer.get("weight_ms") == weight, (case, answer.get("error"))
                assert route.stats["indexed"] == indexed and route.stats["scratch"] <= 256 << 20
                if indexed:
                    assert answer == original[case]
                else:
                    ids = sorted({int(s["road"]) for s in answer["steps"]})
                    data = prepared({"roads": [section(i) for i in ids]})
                    verify_plan(dict(zip(ids, data)), q, answer)
                    original.append(answer)
                print(
                    json.dumps(
                        dict(
                            case=case, lanes=4 * count, prepared=indexed, weight_ms=weight, **route.stats
                        )
                    ),
                    flush=True,
                )


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument(
        "--capacity", action="store_true", help="exercise a large closure and the input limits"
    )
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        if args.capacity:
            exercise(args.executable, Path(folder), 250, "crossing", 8_788_982)
            million(args.executable, Path(folder))
            return
        appointment(args.executable, Path(folder))
        for size, case, expected in [
            (150, "pickup", 7_596_795),
            (205, "crossing", 7_315_840),
            (220, "four", 22_398_804),
        ]:
            exercise(args.executable, Path(folder), size, case, expected)


if __name__ == "__main__":
    main()
