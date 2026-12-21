"""Convert a trusted, local projection of Trafficer observations to a Georgia replay.

This tool performs no collection. It requires reviewed directed section bindings.
"""

import argparse
import hashlib
import json
import math
import os
import re
from collections import defaultdict
from pathlib import Path

from georgia_pack import encode, unique

AGE_MS = 55_800
ARCHIVE_ORDER = {
    "google": 0,
    "google-tile": 1,
    "yandex": 2,
    "yandex-tile": 3,
    "waze": 4,
    "mapbox": 5,
    "mapbox-tile": 6,
}
EYES_SQL_SHA256 = "a6359992705e55cafc6fe9c373c59a65ff87928a3efda6e546ecf37090bd3488"
EYES_ORDER = {
    "yandex-inbox": 0,
    "waze-inbox": 1,
    "waze-partner": 1,
    "google": 2,
    "google-tbilisi": 3,
    "yandex": 4,
    "waze": 5,
    "mapbox": 6,
    "google-tile": 7,
    "yandex-tile": 8,
    "mapbox-tile": 9,
}
SIDES = ("whole", "forward", "reverse")
FREE_KPH = (90, 55, 45, 38, 28, 16)
MOTOR = {"auto", "taxi", "bus", "truck", "motorcycle", "moped"}


def require(test, code="invalid_traffic"):
    if not test:
        raise ValueError(code)


def fields(value, keys):
    require(type(value) is dict and value.keys() == set(keys.split()))


def integer(n, low=0, high=2**63 - 1):
    require(type(n) is int and low <= n <= high)
    return n


def number(n, low, high):
    require(type(n) in (float, int) and low <= n <= high)
    return n


def point(p):
    require(type(p) is list and len(p) == 2)
    xy = [number(v, -180, 180) * 1e6 for v in p]
    require(all(abs(v - round(v)) < 1e-6 for v in xy))
    return tuple(round(v) for v in xy)


def road_geometry(road):
    # Match the reader's integer millimetres at each directed shape vertex.
    pts = [point(p) for p in road["shape"]]
    offsets = [0]
    for (x, y), (u, v) in zip(pts, pts[1:]):
        scale = math.cos(math.radians(((y + v) // 2) / 1e6))
        mm = 6371008.8 * math.pi / 180000 * math.hypot((x - u) * scale, y - v)
        require(round(mm) > 0)
        offsets.append(offsets[-1] + math.floor(mm + 0.5))
    return pts, offsets


def portion(pts, offsets, start, end):
    lo, hi = (math.floor(offsets[-1] * n + 0.5) for n in (start, end))
    require(lo < hi, "empty_section")

    def cut(at):
        for i, limit in enumerate(offsets[1:]):
            if at <= limit:
                f = (at - offsets[i]) / (limit - offsets[i])
                return tuple(math.floor(a + f * (b - a) + 0.5) for a, b in zip(pts[i], pts[i + 1]))
        raise ValueError("section_offset")

    shape = [cut(lo), *(p for p, at in zip(pts, offsets) if lo < at < hi), cut(hi)]
    return shape, hi - lo


def bindings(data, manifest):
    fields(manifest, "version package_sha256 generation source_sha256 layout sections")
    integer(manifest["version"], 1, 1)
    require(data["generation"] == manifest["generation"], "generation_mismatch")
    require(re.fullmatch(r"eyes1-[0-9a-f]{16}", manifest["layout"]), "layout_mismatch")
    require(re.fullmatch(r"[0-9a-f]{64}", manifest["source_sha256"]), "extract_mismatch")
    roads = {r["id"]: r for r in data["roads"]}
    require(len(roads) == len(data["roads"]), "duplicate_road")
    occupied = defaultdict(list)
    by_way = {}
    directed_pairs = {}
    geometry = {}
    lookup = {}
    require(type(manifest["sections"]) is list and 0 < len(manifest["sections"]) <= 500_000)
    for section in manifest["sections"]:
        fields(section, "section one rank shape forward reverse")
        key = integer(section["section"], 100_000)
        one = integer(section["one"], -1, 1)
        require(key not in lookup and (not one or not section["reverse"]), "direction_mismatch")
        rank = integer(section["rank"], 0, 5)
        way = key // 100_000
        require(by_way.setdefault(way, (one, rank)) == (one, rank), "way_mismatch")
        shape = [point(p) for p in section["shape"]]
        require(2 <= len(shape) <= 128 and len(set(shape)) == len(shape), "ambiguous_section")
        resolved = {}
        for side in SIDES[1:]:
            target = section[side]
            require(type(target) is list and len(target) <= 32)
            if not target:
                continue
            directed = []
            pieces = []
            for link in target:
                fields(link, "road from to")
                name = link["road"]
                road = roads[name]
                require(road["way_id"] == key // 100_000, "wrong_way")
                require(
                    not any(lane["kind"] == "contraflow_bus" for lane in road["lanes"]), "contraflow"
                )
                start, end = (number(link[k], 0, 1) for k in ("from", "to"))
                if name not in geometry:
                    geometry[name] = road_geometry(road)
                part, mm = portion(*geometry[name], start, end)
                if directed:
                    require(directed[-1] == part[0], "disconnected_section")
                    part = part[1:]
                directed.extend(part)
                occupied[name].append((start, end))
                limit = integer(road["speed_kph"], 1, 130)
                pieces.append((name, start, end, mm, limit, min(limit, FREE_KPH[rank])))
            require(directed == (shape if side == "forward" else shape[::-1]), "shape_mismatch")
            resolved[side] = pieces
        require("forward" in resolved and (one or "reverse" in resolved), "unbound_section")
        lookup[key] = one, resolved
    # A declared one-way must not hide a mapped opposing motor carriageway on the same way.
    for name, road in roads.items():
        way = road.get("way_id")
        if way not in by_way or not by_way[way][0]:
            continue
        if not any(
            lane["kind"] != "contraflow_bus" and MOTOR.intersection(lane["access"])
            for lane in road["lanes"]
        ):
            continue
        pts = geometry[name][0] if name in geometry else [point(p) for p in road["shape"]]
        for a, b in zip(pts, pts[1:]):
            require((way, b, a) not in directed_pairs, "direction_mismatch")
            directed_pairs[way, a, b] = name
    for spans in occupied.values():
        spans.sort()
        require(all(a[1] <= b[0] for a, b in zip(spans, spans[1:])), "overlap")
    return lookup


def fresh(stamp, now):
    # Departures use whole seconds. An estimate must survive until the next possible query.
    return stamp >= 1577836800000 and (now + 999) // 1000 * 1000 - stamp < AGE_MS


def select(rows, closed, lookup, now, order):
    # A whole reading can outrank a directional pair even when its speed is unusable.
    eligible = defaultdict(dict)
    for r in rows:
        fields(r, "source section side band captured_ms provider_ms usable_ms ratio kmh")
        key = integer(r["section"], 100_000)
        require(key in lookup, "unbound_section")
        one, directions = lookup[key]
        side = r["side"]
        source = r["source"]
        require(side in SIDES and isinstance(source, str) and source in order)
        require(side != "reverse" or not one, "direction_mismatch")
        band = integer(r["band"], 1, 5)
        captured = integer(r["captured_ms"], 1, now)
        stamp = integer(r["usable_ms"], 1, captured)
        if r["provider_ms"] is not None:
            integer(r["provider_ms"], stamp, captured)
        for field, limit in (("kmh", 350), ("ratio", 5)):
            if r[field] is not None:
                number(r[field], 0, limit)
        if band == 5:
            require(fresh(stamp, now), "unresolved_closure")
            require(side == "whole" or side in directions, "unbound_closure")
            for d in directions if side == "whole" else (side,):
                closed[key, d] = min(stamp, closed.get((key, d), stamp))
        if not fresh(stamp, now):
            continue
        rank = (order[source], -stamp, -captured)
        prior = eligible[key].get(side)
        if prior is None or rank < prior[0]:
            eligible[key][side] = rank, r
        elif rank == prior[0] and prior[1] != r:
            eligible[key][side] = rank, None
    selected = {}
    for key, by_side in eligible.items():
        best = min(by_side, key=lambda side: (by_side[side][0], SIDES.index(side)))
        for side, (_, r) in by_side.items():
            if (side == "whole") != (best == "whole") or not r:
                continue
            if (
                r["provider_ms"] is None
                or r["source"] == "google-tbilisi"
                or r["source"].endswith("-tile")
            ):
                continue
            if side == "whole":
                if not lookup[key][0]:
                    continue
                side = "forward"
            if side in lookup[key][1]:
                selected[key, side] = r
    return selected


def reconcile(snapshot, previous, reopen):
    if previous is None:
        require(reopen is None, "missing_previous")
        return snapshot
    for key in ("version", "layout", "source_sha256", "generation", "package_sha256"):
        require(previous[key] == snapshot[key], "traffic_mismatch")
    now = snapshot["as_of_ms"]
    last = integer(previous["as_of_ms"], 1, now - 1)
    pending = {row["road"] for row in previous["closures"]} - {
        row["road"] for row in snapshot["closures"]
    }
    if reopen is not None:
        fields(reopen, "version previous_sha256 reopened")
        integer(reopen["version"], 1, 1)
        require(
            hashlib.sha256(encode(previous)).hexdigest() == reopen["previous_sha256"], "traffic_mismatch"
        )
        notices = reopen["reopened"]
        require(type(notices) is list and 0 < len(notices) <= len(pending))
        for r in notices:
            fields(r, "road observed_ms")
            require(r["road"] in pending, "unexpected_reopening")
            require(fresh(integer(r["observed_ms"], last + 1, now), now), "stale_reopening")
            pending.remove(r["road"])
        snapshot["reopened"] = sorted(notices, key=lambda r: r["road"])
    require(not pending, "unresolved_closure")
    return snapshot


def project(package, manifest, frame, *, synthetic_bands=False, previous=None, reopen=None):
    require(hashlib.sha256(package).hexdigest() == manifest["package_sha256"], "package_mismatch")
    data = json.loads(package, object_pairs_hook=unique)
    require(not synthetic_bands or data["kind"] == "synthetic", "unqualified_bands")
    lookup = bindings(data, manifest)
    keys = "version layout source_sha256 as_of_ms network_traffic fresh_observations waze_closures"
    require(type(frame) is dict)
    if "eyes_sql_sha256" in frame:
        fields(frame, keys + " eyes_sql_sha256")
        require(frame["eyes_sql_sha256"] == EYES_SQL_SHA256, "unknown_traffic_schema")
        order = EYES_ORDER
    else:
        fields(frame, keys)
        order = ARCHIVE_ORDER
    integer(frame["version"], 1, 1)
    require(frame["layout"] == manifest["layout"], "layout_mismatch")
    require(frame["source_sha256"] == manifest["source_sha256"], "extract_mismatch")
    now = integer(frame["as_of_ms"], 1577836800000, 4102444800000)
    for group in ("network_traffic", "fresh_observations", "waze_closures"):
        require(type(frame[group]) is list and len(frame[group]) <= 1_000_000)
    closed = {}
    selected = select(frame["network_traffic"], closed, lookup, now, order)
    observed = set()
    for r in frame["waze_closures"]:
        fields(r, "id checked_ms")
        signed = integer(r["id"], -(2**63 - 1))
        key = abs(signed)
        require(key in lookup, "unbound_closure")
        one, directions = lookup[key]
        require((signed < 0) == (one < 0) and key not in observed, "direction_mismatch")
        observed.add(key)
        stamp = integer(r["checked_ms"], 1, now)
        require(fresh(stamp, now), "unresolved_closure")
        for d in directions:
            closed[key, d] = min(stamp, closed.get((key, d), stamp))
    observed.clear()
    for r in frame["fresh_observations"]:
        fields(r, "id band observed_ms")
        signed = integer(r["id"], -(2**63 - 1))
        key = abs(signed)
        require(key in lookup, "unbound_section")
        one, directions = lookup[key]
        require((signed < 0) == (one < 0) and key not in observed, "direction_mismatch")
        observed.add(key)
        stamp = integer(r["observed_ms"], 1, now)
        band = integer(r["band"], 1, 5)
        if band == 5:
            require(fresh(stamp, now), "unresolved_closure")
            for d in directions:
                closed[key, d] = min(stamp, closed.get((key, d), stamp))
        elif one and fresh(stamp, now) and synthetic_bands and (key, "forward") not in selected:
            selected[key, "forward"] = dict(kmh=None, ratio=None, band=band, usable_ms=stamp)

    closures = {}
    for (key, side), stamp in closed.items():
        for name, *_ in lookup[key][1][side]:
            closures[name] = min(closures.get(name, stamp), stamp)
    penalties = []
    totals = defaultdict(int)
    parts = defaultdict(int)
    for (key, side), r in selected.items():
        for name, start, end, mm, limit, free in lookup[key][1][side]:
            if name in closures:
                continue
            speed = r["kmh"]
            if speed is None and r["ratio"] is not None:
                speed = free * r["ratio"]
            if speed is None and synthetic_bands:
                speed = free * (1.0, 1.0, 0.65, 0.32, 0.13)[r["band"]]
            if speed is None:
                continue
            # A measured standstill differs from missing speed and from a declared closure.
            base_ms = (mm * 36 + 10 * limit - 1) // (10 * limit)
            extra = max(0, math.ceil(mm * 3.6 / max(speed, 2)) - base_ms)
            totals[name] += extra
            parts[name] += 1
            require(
                totals[name] <= 7_200_000 and parts[name] <= 4096 and len(penalties) < 500_000,
                "traffic_limit",
            )
            penalties.append(
                {
                    "road": name,
                    "from": start,
                    "to": end,
                    "penalty_ms": extra,
                    "reference_kph": limit,
                    "observed_ms": r["usable_ms"],
                }
            )
    penalties.sort(key=lambda p: (p["road"], p["from"]))
    result = dict(
        version=1,
        generation=data["generation"],
        layout=frame["layout"],
        source_sha256=frame["source_sha256"],
        package_sha256=manifest["package_sha256"],
        as_of_ms=now,
        penalties=penalties,
        closures=[dict(road=k, observed_ms=t) for k, t in sorted(closures.items())],
    )
    return reconcile(result, previous, reopen)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("package", "bindings", "frame", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument(
        "--synthetic-bands",
        action="store_true",
        help="Enable Trafficer's illustrative band ratios on synthetic maps only",
    )
    parser.add_argument("--previous", type=Path, help="Last accepted normalized snapshot")
    parser.add_argument(
        "--reopen", type=Path, help="Approved reopening notices tied to the previous snapshot"
    )
    args = parser.parse_args()
    try:
        for path, limit in ((args.package, 256), (args.bindings, 256), (args.frame, 128)):
            require(path.stat().st_size <= limit << 20)

        def read(path):
            if path is None:
                return None
            require(path.stat().st_size <= 64 << 20)
            raw = path.read_bytes()
            result = json.loads(raw, object_pairs_hook=unique)
            if path == args.previous:
                require(encode(result) == raw, "noncanonical_previous")
            return result

        snapshot = project(
            args.package.read_bytes(),
            json.loads(args.bindings.read_bytes(), object_pairs_hook=unique),
            json.loads(args.frame.read_bytes(), object_pairs_hook=unique),
            synthetic_bands=args.synthetic_bands,
            previous=read(args.previous),
            reopen=read(args.reopen),
        )
        payload = encode(snapshot)
        require(len(payload) <= 64 << 20)
        # Open exclusively. Neither other local users nor a partial write should expose the replay.
        fd = os.open(args.output, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
        try:
            with os.fdopen(fd, "wb") as f:
                f.write(payload)
        except OSError:
            args.output.unlink(missing_ok=True)
            raise
    except (OSError, ValueError, KeyError, TypeError, IndexError, OverflowError, RecursionError):
        parser.error("traffic projection refused. Check release pins, section bindings and clocks.")


if __name__ == "__main__":
    main()
