"""Large synthetic arrival-window checks for a release build with traffic support."""

import argparse
import json
import random
import tempfile
from pathlib import Path

from common import MONDAY, MOTOR, Engine, at, lane, request, road, survey, turn
from cycles import exits
from limits import point as block_point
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
    controls = []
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
                        expected = {128: (3_611_191, 18, 3), 140: (3_610_791, 54, 49)}[size]
                        assert answer["weight_ms"] == expected[0] + expected[1] * 1500 + queue
                        if lane:
                            assert replay_crossing(roads, answer, queue) == expected
                    assert route.stats["scheduled"] and route.stats["settled"] <= 500_000
                else:
                    expected = "no_route" if case in ("pickups", "nearby_closed") else "traffic_conflict"
                    assert answer == {"error": expected}, (case, flags, lane, answer.get("error"))
                outcomes.append(answer)
                if case == "crossing" and size == 140:
                    # Missing the final through movement changes the approach to the opening.
                    block = dict(road="77832", lane=1, to="77835", to_lane=1)
                    control = route(dict(q, blocked=[block]))
                    assert control["weight_ms"] == 3_610_790 + 56 * 1500 + queue
                    assert control["weight_ms"] == answer["weight_ms"] + 2999
                    assert control["time_ms"] == answer["time_ms"] - 1
                    assert len(control["steps"]) == len(steps)
                    assert len(set(map(tuple, control["shape"]))) == len(control["shape"])
                    for step in control["steps"]:
                        if step["road"] == block["road"]:
                            assert step["exit_lane"] != block["lane"]
                    assert route.stats["scheduled"] and route.stats["settled"] <= 500_000
                    if lane:
                        assert replay_crossing(roads, control, queue) == (3_610_790, 56, 43)
                    controls.append(control)
    assert outcomes[:2] == outcomes[2:]
    assert controls[:2] == controls[2:]
    print(
        json.dumps(
            dict(
                case=case,
                lanes=2 * len(roads),
                queries=len(outcomes),
                controls=len(controls),
                result=outcomes[0].get("error", "routed"),
            )
        ),
        flush=True,
    )


def local_bypass(executable, directory):
    # A few blocks with a queue on both endpoints, embedded in a much larger district.
    graph = district(178, random.Random(3))
    for case, start, end, queued in [
        ("local_bypass", 510, 540, True),
        ("local_opening", 480, 481, False),
        ("local_queue", 480, 510, True),
    ]:
        graph["roads"][1262]["closed"] = [dict(modes=MOTOR, days=[1], from_minute=start, to_minute=end)]
        source = directory / "survey.json"
        source.write_bytes(file_bytes(graph))
        options = ["--stats"]
        if queued:
            packet = frame(graph, row("1249", 1_800_000), row("2682", 120_000))
            traffic = directory / "traffic.json"
            traffic.write_bytes(file_bytes(packet))
            options += [*PINS, "--package-sha256", packet["package_sha256"], "--traffic", traffic]
        check_bypass(executable, graph, source, options, case, queued)


def check_bypass(executable, graph, source, options, case, queued):
    settled = []
    appointments = []
    for flags in [(), ("--prepare-once",)]:
        with Engine(executable, source, *options, *flags) as route:
            for entry in (1, None):
                for via in ([], [at("2682", 0.25)]):
                    q = request(graph, "auto", at("1249", 0, entry), *via, at("2682", 1), reroute=True)
                    control = route(dict(q, blocked=[dict(road="1262")]))
                    answer = route(q)
                    assert answer == control
                    assert answer["weight_ms"] == 85_329 + len(via) + (1_920_000 if queued else 0)
                    if queued:
                        assert answer["traffic"]["penalty_ms"] == 1_920_000
                    if entry:
                        assert route.stats["scheduled"]
                    settled.append(route.stats["settled"])
                    # The local bypass stays competitive when its cost exceeds the time budget.
                    assert route(dict(q, arrive_by=MONDAY + (2005 if queued else 200))) == control
                    appointments.append(route.stats["settled"])
                    if case != "local_bypass":
                        continue
                    faster = route(dict(q, arrive_by=MONDAY + 2000))
                    assert faster["weight_ms"] == 2_007_329 + len(via)
                    assert faster["time_ms"] == 79_829 + len(via)
                    assert faster["traffic"]["penalty_ms"] == 1_920_000
                    appointments.append(route.stats["settled"])
                    assert route(dict(q, arrive_by=MONDAY + 1995)) == {"error": "traffic_conflict"}
    assert max(appointments) < 1000, appointments
    assert max(settled) < 1000, settled
    print(
        json.dumps(
            dict(
                case=case,
                lanes=2 * len(graph["roads"]),
                queries=(4 if case == "local_bypass" else 2) * len(settled),
                controls=len(settled),
                visits=settled,
                appointment_visits=appointments,
            )
        )
    )


def scheduled_grid(seed):
    """Generate independent lane calendars and uneven signal times on a directed grid."""
    rng = random.Random(seed)
    size = rng.choice([3, 4, 4, 5, 6])

    def restriction(chance):
        if rng.random() >= chance:
            return {}
        start = rng.randint(478, 484)
        window = dict(modes=MOTOR, days=[1], from_minute=start, to_minute=rng.randint(start + 1, 496))
        return dict(closed=[window])

    edges, widths = [], []
    for x in range(size):
        for y in range(size):
            for dx, dy in [(0, 1), (1, 0), (0, -1), (-1, 0)]:
                if 0 <= x + dx < size and 0 <= y + dy < size and rng.random() < 0.88:
                    edges.append(((x, y), (x + dx, y + dy)))
                    widths.append(rng.choice([1, 1, 2, 3]))

    def moves(u, v):
        for j, kind in exits(edges, u, v):
            if kind == "uturn" and rng.random() < 0.6:
                continue
            for k in range(widths[j]):
                if rng.random() < 0.6:
                    delay = rng.choice([0, 0, 3, 8, 25])
                    yield turn(str(j), kind, k + 1, delay_s=delay, **restriction(0.02))

    roads = []
    for i, (u, v) in enumerate(edges):
        lanes = []
        for k in range(widths[i]):
            changes = {}
            if k:
                changes["change_left"] = [[0, 1]]
            if k + 1 < widths[i]:
                changes["change_right"] = [[0, 1]]
            lanes.append(lane(MOTOR, *moves(u, v), **changes, **restriction(0.03)))
        limits = restriction(0.06)
        speed = rng.choice([10, 20, 36, 50])
        roads.append(road(str(i), [block_point(*u), block_point(*v)], lanes, speed_kph=speed, **limits))
    rng.choice(roads).update(restriction(0.8))
    graph = survey(roads)
    traffic = []
    if rng.random() < 0.5:
        for i in sorted(rng.sample(range(len(roads)), max(1, len(roads) // 6))):
            delay = rng.choice([5000, 30000, 120000, 300000])
            traffic.append(row(str(i), delay, *sorted(rng.sample([0, 0.2, 0.5, 0.8, 1], 2))))
    return graph, traffic


def check_finish_window(executable, directory):
    """A trip can end exactly at closing. The next millisecond requires another approach."""
    graph, queues = scheduled_grid(100120)
    source = directory / "district.json"
    traffic = directory / "queues.json"
    source.write_bytes(file_bytes(graph))
    q = request(graph, "auto", at("23"), at("4", 0.4), departure=MONDAY + 32)
    checks = 0
    for delay, expected in [
        (15049, 148000),
        (15050, 171637),
        (22913, 179500),
        (22914, None),
        (None, None),
    ]:
        snapshot = frame(graph, *queues) if delay is None else frame(graph, row("23", delay, 0, 0.5))
        traffic.write_bytes(file_bytes(snapshot))
        args = [*PINS, "--package-sha256", snapshot["package_sha256"], "--traffic", traffic, "--stats"]
        replies = []
        for flags in [(), ("--prepare-once",)]:
            with Engine(executable, source, *args, *flags) as route:
                result = route(q)
                replies.append(result)
                if expected is None:
                    assert result == {"error": "traffic_conflict"}, result
                else:
                    assert result["weight_ms"] == expected
                    assert result["time_ms"] + result["traffic"]["penalty_ms"] <= 148000
                    assert route.stats["scheduled"] == 1
                checks += 1
        assert replies[0] == replies[1], delay
    return checks


def check_schedules(executable, directory):
    """Compare exact detours and refusals with and without a prepared profile."""
    source = directory / "district.json"
    traffic = directory / "queues.json"
    trips = [
        (100051, 90, [at("1", 0, 1), at("83", 0.5)], False, (392130, 389130, 22)),
        (100051, 90, [at("1", 0, 1), at("83", 0.5), at("100", 0.4)], True, (591154, 586654, 32)),
        (100057, 0, [at("53", 0.7, 1), at("51", 0.5), at("38", 0.4)], False, (733073, 428573, 18)),
        (100147, 32, [at("5", 0.3), at("20", 0.5), at("17", 1)], False, (586030, 576530, 22)),
        (100156, 32, [at("29"), at("30", 1)], True, "no_route"),
        (200078, -60, [at("3", 0.7, 1), at("21", 0.5), at("20", 1)], True, "no_route"),
        (300029, 90, [at("99", 0, 1), at("70", 0.5), at("75", 0.4)], False, (612157, 577657, 27)),
        (100038, 52, [at("22", 0.3, 1), at("23", 0.5), at("12", 0.4)], True, "no_route"),
        (100086, 200, [at("26", 0, 1), at("43", 0.5), at("12", 1)], False, "no_route"),
        (100120, 52, [at("7", 0.7), at("63", 0.5), at("4", 1)], False, "no_route"),
        (200138, 30, [at("5", 0, 1), at("13", 0.5), at("22", 0.4)], False, "no_route"),
        (300024, 32, [at("59", 0.3, 1), at("100", 0.5), at("102", 1)], False, "no_route"),
        (300053, 30, [at("15", 0, 1), at("25", 0.5), at("33", 1)], True, "no_route"),
        (300078, 32, [at("0", 0.3), at("6", 0.5), at("28", 1)], False, "no_route"),
        (300043, 32, [at("18", 0.3, 1), at("33", 0.5), at("4", 1)], True, (1093457, 605457, 24)),
        (300079, 32, [at("22", 0, 1), at("34", 0.5), at("1", 0.4)], False, (856310, 509310, 20)),
    ]
    peaks, checks = [], check_finish_window(executable, directory)
    for seed, seconds, locations, moving, expected in trips:
        graph, queues = scheduled_grid(seed)
        source.write_bytes(file_bytes(graph))
        options = ["--stats"]
        if queues:
            snapshot = frame(graph, *queues)
            traffic.write_bytes(file_bytes(snapshot))
            options.extend([*PINS, "--package-sha256", snapshot["package_sha256"], "--traffic", traffic])
        base = request(graph, "auto", *locations, departure=MONDAY + seconds, reroute=moving)
        replies = []
        for flags in [(), ("--prepare-once",)]:
            with Engine(executable, source, *options, *flags) as route:
                q = base
                if seed in (300043, 300079):
                    q = dict(base, budget_ms=5000)
                if seed in (100147, 300029):
                    # The same district can require a long approach for access or another pickup.
                    assert route(base) == {"error": "no_route"}, seed
                    checks += 1
                    if seed == 100147:
                        q = dict(base, blocked=[dict(road="26"), dict(road="27")])
                    else:
                        via = [*locations[:-1], at("68", 1), locations[-1]]
                        visit = dict(base, locations=via)
                        assert route(visit)["weight_ms"] == 610477
                        checks += 1
                        q = dict(visit, blocked=[dict(road="76")])
                result = route(q)
                checks += 1
                replies.append(result)
                if isinstance(expected, str):
                    assert result == {"error": expected}, (seed, result.get("error"))
                    continue
                assert "steps" in result, (seed, result)
                actual = (result["weight_ms"], result["time_ms"], len(result["steps"]))
                assert actual == expected, (seed, actual)
                if seed == 300029:
                    path = [step["road"] for step in result["steps"]]
                    assert path.count("68") == 2 and path[path.index("68") + 1] == "68"
                peaks.append(route.stats["scratch"])
                if seed == 100051 and len(locations) == 2:
                    assert len(graph["roads"]) == 107
                    assert all(step["road"] != "40" for step in result["steps"])
                    assert route(dict(q, blocked=[dict(road="40")])) == result
                    assert route(dict(q, arrive_by=q["departure"] + 500)) == result
                    assert route(dict(q, reroute=True)) == dict(result, reroute=True)
                    checks += 3
                if seed == 100147:
                    assert result["traffic"]["penalty_ms"] == 5000
                    deadline = q["departure"]
                    assert route(dict(q, arrive_by=deadline + 582)) == result
                    faster = route(dict(q, arrive_by=deadline + 581))
                    assert (faster["weight_ms"], faster["time_ms"]) == (586621, 575621)
                    assert faster["traffic"]["penalty_ms"] == 5000
                    for seconds_left in (577, 580):
                        assert route(dict(q, arrive_by=deadline + seconds_left)) == {
                            "error": "traffic_conflict"
                        }
                    checks += 4
                if seed == 100057:
                    assert result["traffic"]["penalty_ms"] == 300000
                    assert route(dict(q, arrive_by=MONDAY + 729)) == result
                    assert route(dict(q, arrive_by=MONDAY + 724)) == {"error": "traffic_conflict"}
                    checks += 2
        assert replies[0] == replies[1], seed
    assert max(peaks) < 128 << 20
    print(json.dumps(dict(case="schedules", queries=checks, scratch=max(peaks))))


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
        check_schedules(args.executable, Path(folder))


if __name__ == "__main__":
    main()
