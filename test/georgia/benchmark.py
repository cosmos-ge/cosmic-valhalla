"""Paired native actor timings on the same synthetic graph. No service or network."""

import argparse
import contextlib
import hashlib
import json
import math
import random
import subprocess
import tempfile
from collections import Counter, defaultdict
from pathlib import Path
from statistics import median

from common import ALL, TRUCK, lane, request, road, survey, turn


def point(x, y):
    return [round(44.70 + x * 0.0012, 6), round(41.70 + y * 0.0009, 6)]


def grid(n, topology):
    rows = ['<osm version="0.6" generator="georgia-benchmark">']
    nodes = {}
    edges = []
    for x in range(n):
        for y in range(n):
            k = nodes[x, y] = len(nodes) + 1
            lon, lat = point(x, y)
            control = (
                '<tag k="highway" v="traffic_signals"/>'
                if topology == "mixed" and not (x % 6 or y % 6)
                else ""
            )
            rows.append(f'<node id="{k}" lat="{lat}" lon="{lon}" version="1">{control}</node>')
    index = 0
    for x, y in nodes:
        for dx, dy in [(1, 0), (0, 1)]:
            a, b = (x, y), (x + dx, y + dy)
            if b not in nodes:
                continue
            line = y if dx else x
            if line % 2:
                a, b = b, a
            arterial = topology == "mixed" and line % 6 == 0
            two_way = topology == "shared" or (topology == "mixed" and line % 3 == 0)
            kind = "primary" if arterial else "residential"
            speed = 60 if arterial else 40
            lanes = 2 if arterial else 1
            name = f"{'Street' if dx else 'Avenue'} {line}"
            index += 1
            edges.append((index, 1, a, b, speed, lanes, name))
            if two_way:
                edges.append((index, 0, b, a, speed, lanes, name))
            rows.append(
                f'<way id="{index}" version="1"><nd ref="{nodes[a]}"/><nd ref="{nodes[b]}"/>'
                f'<tag k="highway" v="{kind}"/><tag k="oneway" v="{"no" if two_way else "yes"}"/>'
                f'<tag k="maxspeed" v="{speed}"/><tag k="lanes" v="{lanes * (1 + two_way)}"/>'
                f'<tag k="name" v="{name}"/></way>'
            )
    rows.append("</osm>")
    return edges, "\n".join(rows)


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def build(tools, config, work, n, topology):
    edges, doc = grid(n, topology)
    (work / "grid.osm").write_text(doc, encoding="utf8")
    settings = json.loads(config.read_text())
    settings["mjolnir"].update(
        tile_dir="./tiles", tile_extract="./tiles.tar", concurrency=1, hierarchy=True, shortcuts=True
    )
    settings["logging"] = {"type": ""}
    (work / "valhalla.json").write_text(json.dumps(settings, sort_keys=True), encoding="utf8")
    for cmd in [
        ["osmium", "cat", "grid.osm", "-o", "grid.pbf"],
        [tools / "valhalla_build_tiles", "-c", "valhalla.json", "-j", "1", "grid.pbf"],
        [tools / "valhalla_ways_to_edges", "-c", "valhalla.json"],
    ]:
        subprocess.run(cmd, cwd=work, check=True, timeout=240, stdout=subprocess.DEVNULL)
    ids = {}
    for line in (work / "tiles/way_edges.txt").read_text().splitlines():
        way, *pairs = map(int, line.split(","))
        for direction, edge in zip(pairs[::2], pairs[1::2], strict=True):
            assert (way, direction) not in ids
            ids[way, direction] = edge
    assert set(ids) == {(k, d) for k, d, *_ in edges}
    out = defaultdict(list)
    for k, d, a, b, _, lanes, _ in edges:
        out[a].append((f"{k}.{d}", b, lanes))
    roads = []
    for k, d, a, b, speed, width, name in edges:
        lanes = []
        for i in range(1, width + 1):
            choices = []
            for target, c, next_width in out[b]:
                if a == c:
                    continue
                rotation = (b[0] - a[0]) * (c[1] - b[1]) - (b[1] - a[1]) * (c[0] - b[0])
                if (rotation > 0 and i > 1) or (rotation < 0 and i < width):
                    continue
                choices.append(
                    turn(
                        target,
                        {1: "left", 0: "through", -1: "right"}[rotation],
                        lane=next_width if rotation < 0 else min(i, next_width),
                    )
                )
            channel = lane(ALL if topology == "shared" else ["auto"], *choices)
            if i > 1:
                channel["change_left"] = [[0, 0.85]]
            if i < width:
                channel["change_right"] = [[0, 0.85]]
            lanes.append(channel)
        roads.append(
            road(
                f"{k}.{d}",
                [point(*a), point(*b)],
                lanes,
                way_id=k,
                edge_id=ids[k, d],
                speed_kph=speed,
                name_text=dict(en=name, ka=name),
            )
        )
    data = survey(roads, "benchmark-v1")
    (work / "survey.json").write_text(json.dumps(data, separators=(",", ":")), encoding="utf8")
    return dict(roads=len(roads), lanes=sum(len(r["lanes"]) for r in roads))


def decode(line):
    raw = iter(line)

    def delta(chunk):
        value = shift = 0
        while True:
            value |= (chunk & 31) << shift
            if chunk < 32:
                return -(value + 1) // 2 if value % 2 else value // 2
            shift += 5
            chunk = ord(next(raw)) - 63

    x = y = 0
    for ch in raw:
        y += delta(ord(ch) - 63)
        x += delta(ord(next(raw)) - 63)
        yield [x / 1e6, y / 1e6]


@contextlib.contextmanager
def actor(exe, work, startup, label, preparation=None):
    lanes = label in ("georgia", "unprepared")
    with subprocess.Popen(
        [exe, *(["survey.json"] if lanes else []), *(["--prepare"] if preparation is not None else [])],
        cwd=work,
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        encoding="utf8",
    ) as p:
        startup[label] = int(p.stdout.readline())

        def measure(query):
            if preparation is not None and "prepare_us" not in preparation:
                p.stdin.write(json.dumps(query, separators=(",", ":")) + "\n")
                p.stdin.flush()
                preparation["prepare_us"] = int(p.stdout.readline())
            p.stdin.write(json.dumps(query, separators=(",", ":")) + "\n")
            p.stdin.flush()
            raw = p.stdout.readline()
            assert raw, "missing measurement"
            ns, body = raw.split(" ", 1)
            stats = None
            if lanes:
                *fields, body = body.split(" ", 5)
                stats = tuple(map(int, fields))
            obj = json.loads(body)
            if lanes:
                assert obj["steps"] and obj["polyline6"]
                distance = obj["distance_m"]
            else:
                assert obj["trip"]["legs"][0]["maneuvers"] and obj["trip"]["legs"][0]["shape"]
                distance = obj["trip"]["summary"]["length"] * 1000
            shape = (
                list(decode(obj["polyline6"]))
                if lanes
                else list(decode(obj["trip"]["legs"][0]["shape"]))
            )
            for index in [0, -1]:
                for axis, field in enumerate(["lon", "lat"]):
                    assert abs(shape[index][axis] - query["locations"][index][field]) < 0.000002
            return (
                int(ns),
                distance,
                len(body.encode()),
                obj.get("weight_ms"),
                body,
                stats,
            )

        try:
            yield measure
        finally:
            p.stdin.close()
            if p.wait(timeout=10):
                raise RuntimeError("comparison process failed")


def describe(times):
    times = sorted(times)
    return {
        "p50_us": round(median(times) / 1000, 2),
        **{f"p{p}_us": round(times[math.ceil(len(times) * p / 100) - 1] / 1000, 2) for p in (95, 99)},
    }


def corpus(n, samples, topology, scenario, arterial=False):
    rng = random.Random(524321)
    origins = []
    destinations = []
    for x in range(1, n - 2):
        for y in range(1, n - 2):
            lon, lat = point(x + 0.5, y)
            loc = dict(lon=lon, lat=lat)
            destinations.append(loc)
            # Two-lane origins never supply a lane. Vary the remaining distance
            # to exercise changes both before and past the last feasible start.
            for vertical, line in ((False, y), (True, x)):
                if (topology == "mixed" and line % 6 == 0) != arterial:
                    continue
                both = topology == "shared" or (topology == "mixed" and line % 3 == 0)
                for reverse in [False, True] if both else [bool(line % 2)]:
                    heading = (0 if vertical else 90) + (180 if reverse else 0)
                    for fraction in [0.18, 0.50, 0.85] if arterial else [0.50]:
                        t = 1 - fraction if reverse else fraction
                        a, b = point(x, y + t) if vertical else point(x + t, y)
                        origins.append(dict(lon=a, lat=b, heading=heading))
    rng.shuffle(destinations)
    probes = []
    for i in range(samples + 12):
        dest = destinations[i % len(destinations)] if scenario == "new_destination" else destinations[0]
        for _ in range(500):
            start = rng.choice(origins)
            dx = (start["lon"] - dest["lon"]) / 0.0012
            dy = (start["lat"] - dest["lat"]) / 0.0009
            if abs(dx) + abs(dy) >= n * 0.45:
                probes.append((start, dest))
                break
        else:
            raise RuntimeError("could not generate a route")
    return probes


def compare(baseline, candidate, work, n, samples, shortest, topology, arterial, mode):
    costing = {"moped": "motor_scooter", "hiking": "pedestrian"}.get(mode, mode)
    options = {}
    if shortest:
        options["shortest"] = True
    if mode == "hiking":
        options["max_hiking_difficulty"] = 1
    if mode == "truck":
        options.update(
            height=TRUCK["height_cm"] / 100,
            width=TRUCK["width_cm"] / 100,
            length=TRUCK["length_cm"] / 100,
            weight=TRUCK["mass_kg"] / 1000,
            axle_load=TRUCK["axle_kg"] / 1000,
            hazmat=TRUCK["hazmat"],
        )
    results = dict(
        valhalla_costing=costing,
        valhalla_options=options,
        georgia_costing=mode,
        size=n,
        topology=topology,
        approach="arterial" if arterial else "single",
    )
    startup = results["open_us"] = {}
    with contextlib.ExitStack() as stack:
        runners = {
            "backend": stack.enter_context(actor(baseline, work, startup, "backend")),
            "fork": stack.enter_context(actor(candidate, work, startup, "fork")),
            "unprepared": stack.enter_context(actor(candidate, work, startup, "unprepared")),
            "georgia": stack.enter_context(actor(candidate, work, startup, "georgia", results)),
        }
        for regime in ["new_destination", "same_destination"]:
            observations = defaultdict(list)
            sizes = defaultdict(list)
            differences = defaultdict(list)
            ratios = defaultdict(list)
            signs = defaultdict(list)
            first_two = defaultdict(list)
            bearings = Counter()
            changed_replies = changed_shapes = 0
            counters = {"warmup": Counter(), "measured": Counter()}
            distinct = set()
            goals = set()
            digest = hashlib.sha256()
            sampleset = corpus(n, samples, topology, regime, arterial)
            for i, (a, b) in enumerate(sampleset):
                direct = dict(locations=[a, b], costing=costing, units="kilometers", language="en-US")
                if options:
                    direct["costing_options"] = {costing: options}
                q = request(
                    {"generation": "benchmark-v1"},
                    mode,
                    dict(a, heading_accuracy=5),
                    b,
                    reroute=regime == "same_destination",
                    language="en",
                    format="navigation",
                )
                digest.update(
                    (json.dumps([direct, q], sort_keys=True, separators=(",", ":")) + "\n").encode()
                )
                distances = {}
                weights = {}
                replies = {}
                order = list(runners)
                if (i // len(order)) % 2:
                    order.reverse()
                shift = i % len(order)
                for label in order[shift:] + order[:shift]:
                    ns, meters, size, weight, body, stats = runners[label](
                        q if label in ("georgia", "unprepared") else direct
                    )
                    if label == "unprepared":
                        assert stats[0] == 0
                    if label == "georgia":
                        indexed, reused, maintenance, settled, core = stats
                        counters["warmup" if i < 12 else "measured"].update(
                            indexed=indexed,
                            fallback=1 - indexed,
                            reused_destination=reused,
                            maintenance_queries=int(maintenance > 0),
                            maintenance_visits=maintenance,
                            visits=settled,
                            core_searches=core,
                        )
                    if weight is not None:
                        weights[label] = weight
                    replies[label] = body
                    distances[label] = meters
                    if i < 2:
                        first_two[label].append(round(ns / 1000, 2))
                    if i >= 12:
                        observations[label].append(ns)
                        sizes[label].append(size)
                assert weights["georgia"] == weights["unprepared"], (regime, i, weights)
                assert replies["georgia"] == replies["unprepared"], (regime, i, "different guidance")
                if i >= 12:
                    if replies["fork"] != replies["backend"]:
                        backend = json.loads(replies["backend"])
                        fork = json.loads(replies["fork"])
                        changed_replies += backend != fork
                        changed_shapes += (
                            backend["trip"]["legs"][0]["shape"] != fork["trip"]["legs"][0]["shape"]
                        )
                    distinct.add((a["lon"], a["lat"]))
                    bearings[a["heading"]] += 1
                    goals.add((b["lon"], b["lat"]))
                    for label in ["backend", "fork"]:
                        differences[label].append(
                            abs(distances[label] - distances["georgia"]) / distances[label]
                        )
                        signs[label].append((distances["georgia"] / distances[label] - 1) * 100)
                        ratios[label].append(observations[label][-1] / observations["georgia"][-1])
            assert counters["measured"]["indexed"] > 0, "the benchmark must exercise the index"
            results[regime] = {
                "queries": samples,
                "heading_counts": dict(sorted(bearings.items())),
                "fork_changed_replies": changed_replies,
                "fork_changed_shapes": changed_shapes,
                "prepared_search": counters,
                "distinct_origins": len(distinct),
                "distinct_destinations": len(goals),
                "requests_sha256": digest.hexdigest(),
                "first_two_us": first_two,
                "warmups": 12,
                "timings": {label: describe(observations[label]) for label in runners},
                "median_reply_bytes": {label: median(sizes[label]) for label in runners},
                "comparison": {
                    label: {
                        "p50_ratio": round(
                            median(observations[label]) / median(observations["georgia"]), 2
                        ),
                        "median_paired_ratio": round(median(ratios[label]), 2),
                        "faster_pairs": sum(r > 1 for r in ratios[label]),
                        "speedup_same_length": round(
                            median([r for r, d in zip(ratios[label], differences[label]) if d <= 0.01]),
                            2,
                        )
                        if min(differences[label]) <= 0.01
                        else None,
                        "signed_distance_pct_range": [
                            round(min(signs[label]), 3),
                            round(max(signs[label]), 3),
                        ],
                        "max_distance_difference_pct": round(max(differences[label]) * 100, 3),
                        "median_distance_difference_pct": round(median(differences[label]) * 100, 3),
                        "within_one_pct": sum(v <= 0.01 for v in differences[label]),
                    }
                    for label in ratios
                },
            }
    return results


def hashes(work):
    files = ["grid.osm", "survey.json", "valhalla.json"]
    paths = sorted((work / "tiles").rglob("*.gph"))
    assert paths
    tiles = "".join(f"{p.relative_to(work)} {sha(p)}\n" for p in paths)
    return {name: sha(work / name) for name in files} | {
        "tiles": hashlib.sha256(tiles.encode()).hexdigest()
    }


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--tools", type=Path, required=True)
    p.add_argument("--config", type=Path, required=True)
    p.add_argument("--baseline", type=Path, required=True)
    p.add_argument("--candidate", type=Path, required=True)
    p.add_argument("--size", type=int, default=41)
    p.add_argument("--samples", type=int, default=400)
    p.add_argument("--reuse", type=Path)
    p.add_argument(
        "--shortest",
        action="store_true",
        help="Ask the two Valhalla actors for shortest distance. Georgia keeps its original policy.",
    )
    p.add_argument(
        "--arterial",
        action="store_true",
        help="Start on two-lane sections without observing the current lane.",
    )
    p.add_argument("--topology", choices=["mixed", "oneway", "shared"], default="mixed")
    p.add_argument("--mode", choices=ALL, default="auto")
    args = p.parse_args()
    if args.mode != "auto" and args.topology != "shared":
        p.error("other modes require the shared two-way street network")
    if args.arterial and args.topology != "mixed":
        p.error("arterials require the mixed topology")
    if args.samples <= 0 or not 15 <= args.size <= 200:
        p.error("positive sample count and size 15..200 required")
    if not __debug__:
        p.error("measurement checks require Python assertions")
    with tempfile.TemporaryDirectory() as tmp:
        work = args.reuse.resolve() if args.reuse else Path(tmp)
        work.mkdir(exist_ok=True)
        inputs = dict(
            size=args.size,
            topology=args.topology,
            config=sha(args.config),
            generator=sha(Path(__file__)),
            builder=sha(args.tools / "valhalla_build_tiles"),
            indexer=sha(args.tools / "valhalla_ways_to_edges"),
        )
        stamp = work / "inputs.json"
        if not any(work.iterdir()):
            shape = build(args.tools.resolve(), args.config, work, args.size, args.topology)
            stamp.write_text(json.dumps(dict(inputs=inputs, generated=hashes(work), **shape)))
        receipt = json.loads(stamp.read_text())
        if receipt["inputs"] != inputs or receipt["generated"] != hashes(work):
            p.error("benchmark inputs changed, use a fresh working directory")
        results = compare(
            args.baseline.resolve(),
            args.candidate.resolve(),
            work,
            args.size,
            args.samples,
            args.shortest,
            args.topology,
            args.arterial,
            args.mode,
        )
        results["graph"] = receipt
        results["binaries"] = {"backend": sha(args.baseline), "fork": sha(args.candidate)}
        print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
