"""Prepare a survey draft for a new local tile generation. Never publish or transfer permits."""

import argparse
import hashlib
import json
import math
import re
import subprocess
import tarfile
import time
from pathlib import Path
from tempfile import TemporaryDirectory

from georgia_pack import encode, pack, unique


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def archive_identity(config, expected):
    settings = json.loads(config.read_bytes(), object_pairs_hook=unique)["mjolnir"]
    if settings.get("tile_url"):
        raise ValueError("remote tiles disabled")
    archive = config.parent / settings["tile_extract"]
    digest = sha256(archive)
    if expected != digest:
        raise ValueError("tile archive does not match the approved digest")
    tiles = set()
    with tarfile.open(archive, "r:") as members:
        for member in members:
            if not member.name.endswith(".gph"):
                continue
            name = Path(member.name)
            if not member.isfile() or name in tiles or name.parts[0] not in {"0", "1", "2"}:
                raise ValueError("expected distinct base map tiles")
            tiles.add(name)
    if not tiles:
        raise ValueError("empty tile archive")
    return archive, len(tiles)


def verified_rows(stream, stats, expected_tiles):
    # Repeated shape keys are ambiguous. Repeated numeric IDs invalidate the whole scan.
    digest = hashlib.sha256()
    ids = set()
    for row in stream:
        if row.startswith(b"#v1,"):
            fields = ("tiles", "edges", "shortcuts", "transit", "without_way", "rows")
            counts = dict(zip(fields, map(int, row[4:].split(b",")), strict=True))
            if (
                not row.endswith(b"\n")
                or min(counts.values()) < 0
                or not ids
                or counts["rows"] != len(ids)
                or counts["tiles"] != expected_tiles
                or counts["edges"] != sum(counts[key] for key in fields[2:])
                or next(stream, None) is not None
            ):
                raise ValueError("inconsistent edge counts")
            stats.update(counts, rows_sha256=digest.hexdigest())
            return
        way, edge, geometry = row.split(b",", 2)
        way, edge = int(way), int(edge)
        if not 0 <= edge < (1 << 46) - 1 or edge in ids or not 1 <= way < 2**63:
            raise ValueError("invalid or repeated directed edge ID")
        if not row.endswith(b"\n") or not re.fullmatch(rb"-?\d+,-?\d+(?:,-?\d+,-?\d+)+\n", geometry):
            raise ValueError("malformed directed shape")
        digest.update(row)
        ids.add(edge)
        yield way, edge, geometry
    raise ValueError("incomplete tile scan")


class MissingIdentity(ValueError):
    pass


def identity(road):
    if "way_id" not in road:
        raise MissingIdentity("unbound")
    way, points = road["way_id"], road["shape"]
    if type(way) is not int or not 1 <= way < 2**63 or not 2 <= len(points) <= 20_000:
        raise ValueError("expected a positive OSM way ID and its directed shape")
    key = [way]
    for lon, lat in points:
        for value, limit in [(lon, 180), (lat, 90)]:
            if type(value) not in (int, float) or not -limit <= value <= limit:
                raise ValueError("invalid coordinate")
            scaled = value * 1_000_000
            if not math.isclose(scaled, round(scaled), rel_tol=0, abs_tol=1e-7):
                raise MissingIdentity("precision")
            key.append(round(scaled))
    return tuple(key)


def match(roads, rows):
    # A way can span several edges. Endpoints alone also lose curves and divided carriageways.
    requested = {}
    ways = set()
    issues = []
    for road in roads:
        try:
            key = identity(road)
        except MissingIdentity as exc:
            issues.append(dict(road=road["id"], reason=str(exc)))
            continue
        if key in requested:
            raise ValueError("two survey roads claim the same directed shape and way")
        requested[key] = road, []
        ways.add(key[0])
    for way, edge, geometry in rows:
        if way in ways:
            entry = requested.get((way, *map(int, geometry.split(b","))))
            if entry and len(entry[1]) < 2:
                entry[1].append(edge)
    changes = []
    for road, found in requested.values():
        if len(found) != 1:
            issues.append(dict(road=road["id"], reason="ambiguous" if found else "missing"))
            continue
        old = road.get("edge_id")
        if old != found[0]:
            changes.append(dict(road=road["id"], previous=old, proposed=found[0]))
        road["edge_id"] = found[0]
    return changes, issues


def bind(tools, config, source, directory, generation, *, archive_sha256, synthetic=False):
    if source.stat().st_size > 256 << 20:
        raise ValueError("survey too large")
    raw = source.read_bytes()
    data = json.loads(raw, object_pairs_hook=unique)
    if data["kind"] != ("synthetic" if synthetic else "survey"):
        raise ValueError("survey kind does not match the requested draft")
    if data["version"] != 1 or data["country"] != "GE" or "tiles" in data:
        raise ValueError("use the v1 Georgia source survey, never a packaged release")
    if not re.fullmatch(r"[a-zA-Z0-9_.:-]{1,80}", generation) or generation == data["generation"]:
        raise ValueError("supply a fresh generation")
    if not 1 <= len(data["roads"]) <= 250_000:
        raise ValueError("invalid road count")
    if directory.exists():
        raise FileExistsError("use a new review directory")
    config, tools = config.resolve(), tools.resolve()
    config_sha256 = sha256(config)
    archive, tiles = archive_identity(config, archive_sha256)
    scan = {}
    command = [tools / "valhalla_georgia_edges", config]
    with subprocess.Popen(command, cwd=config.parent, stdout=subprocess.PIPE) as process:
        changes, issues = match(data["roads"], verified_rows(process.stdout, scan, tiles))
        if process.wait() != 0:
            raise ValueError("incomplete tile scan")
    if not synthetic and data["valid_until"] <= time.time():
        issues.append(dict(reason="expired"))
    report = dict(
        status="blocked" if issues else "needs_review",
        valid_from=data["valid_from"],
        valid_until=data["valid_until"],
        archive_sha256=archive_sha256,
        config_sha256=config_sha256,
        scan=scan,
        source_sha256=hashlib.sha256(raw).hexdigest(),
        previous_generation=data["generation"],
        generation=generation,
        roads=len(data["roads"]),
        changes=changes,
        issues=issues,
    )
    directory.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=directory.parent) as tmp:
        review = Path(tmp) / "review"
        review.mkdir()
        if not issues:
            data["generation"] = generation
            draft = review / "survey.json"
            draft.write_bytes(encode(data))
            # The match says nothing about access. Require both native passes before offering a draft.
            checked = pack(
                tools / "valhalla_georgia", config, draft, Path(tmp) / "check", synthetic=synthetic
            )
            report["unreviewed_package_sha256"] = checked["sha256"]
        if sha256(config) != config_sha256 or sha256(archive) != archive_sha256:
            raise ValueError("tile input changed during review")
        (review / "review.json").write_bytes(encode(report))
        review.rename(directory)
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tools", type=Path, required=True, help="native Valhalla tools directory")
    parser.add_argument("--tiles", type=Path, required=True, help="local Valhalla configuration")
    parser.add_argument(
        "--archive-sha256", required=True, help="approved destination tile archive digest"
    )
    parser.add_argument("--generation", required=True)
    parser.add_argument("--allow-synthetic", action="store_true")
    parser.add_argument("survey", type=Path)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    result = bind(
        args.tools,
        args.tiles,
        args.survey,
        args.directory,
        args.generation,
        archive_sha256=args.archive_sha256,
        synthetic=args.allow_synthetic,
    )
    print(
        json.dumps(
            dict(
                status=result["status"],
                roads=result["roads"],
                changes=len(result["changes"]),
                issues=len(result["issues"]),
            )
        )
    )
    if result["issues"]:
        raise SystemExit(1)
