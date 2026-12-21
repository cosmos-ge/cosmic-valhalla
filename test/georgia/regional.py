"""Rebuild a local Georgia extract twice and measure the cost of reusing old edge IDs."""

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "scripts"))
from georgia_bind import verified_rows

TILES = 376
SOURCE = "800af74e47c1b973d9b292c950f4fd3b475be6790d1cd3d4cefaf602efcd13f5"
EPOCH = "1797196859"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def edges(path):
    by_way = {}
    by_id = {}
    with path.open() as stream:
        for line in stream:
            way, *data = map(int, line.split(","))
            if way in by_way or not data or len(data) % 2:
                raise ValueError("invalid way export")
            pairs = sorted(zip(data[::2], data[1::2], strict=True))
            by_way[way] = pairs
            for direction, edge in pairs:
                if direction not in (0, 1) or edge in by_id:
                    raise ValueError("ambiguous directed edge")
                by_id[edge] = (way, direction)
    if not by_way:
        raise ValueError("empty export")
    canonical = hashlib.sha256()
    for way, pairs in sorted(by_way.items()):
        canonical.update(f"{way}".encode())
        for direction, edge in pairs:
            canonical.update(f",{direction},{edge}".encode())
        canonical.update(b"\n")
    return by_way, by_id, canonical.hexdigest()


def compare(reference, candidate):
    old, before, source = edges(reference)
    new, after, target = edges(candidate)
    common = old.keys() & new.keys()
    shared_ids = before.keys() & after.keys()
    return dict(
        reference_export_sha256=source,
        candidate_export_sha256=target,
        ways=[len(old), len(new)],
        mappings=[len(before), len(after)],
        added_ways=len(new) - len(common),
        removed_ways=len(old) - len(common),
        changed_ways=sum(old[k] != new[k] for k in common),
        changed_directions=sum([d for d, _ in old[k]] != [d for d, _ in new[k]] for k in common),
        shared_ids=len(shared_ids),
        repurposed_ids=sum(before[k] != after[k] for k in shared_ids),
    )


def shape_index(rows):
    segments = {}
    for way, edge, geometry in rows:
        # Never choose arbitrarily between two directed edges with the same geometry.
        key = way, geometry
        segments[key] = None if key in segments else edge
    return segments


def scan(directory, reader, *, keep):
    stats = {}
    with subprocess.Popen([reader, "valhalla.json"], cwd=directory, stdout=subprocess.PIPE) as process:
        rows = verified_rows(process.stdout, stats, TILES)
        if keep:
            segments = shape_index(rows)
        else:
            segments = None
            for _ in rows:
                pass
        if process.wait():
            raise ValueError("incomplete directed edge scan")
    return segments, stats


def cross_read(directory, readers):
    index, stats = scan(directory, readers[0], keep=True)
    _, check = scan(directory, readers[1], keep=False)
    if stats != check:
        raise ValueError("readers disagree on the same tile archive")
    return index, stats


def shape_delta(old, new):
    shared = old.keys() & new.keys()
    exact = [key for key in shared if old[key] is not None and new[key] is not None]
    return dict(
        distinct_keys=[len(old), len(new)],
        duplicate_keys=[sum(v is None for v in table.values()) for table in (old, new)],
        only_in_reference=len(old) - len(shared),
        only_in_candidate=len(new) - len(shared),
        ambiguous_shared=len(shared) - len(exact),
        unique_shared=len(exact),
        changed_id=sum(old[k] != new[k] for k in exact),
    )


def build(root, tools, pbf, config, native, epoch):
    root.mkdir()
    tiles = root / "tiles"
    tiles.mkdir()
    path = root / "valhalla.json"
    path.write_bytes(config)

    def run(*args):
        subprocess.run(
            args,
            cwd=root,
            check=True,
            timeout=1800,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )

    run(tools / "valhalla_build_admins", "-c", path, pbf)
    run(tools / "valhalla_build_tiles", "-j", "4", "-c", path, pbf)
    if digest(pbf) != SOURCE:
        raise ValueError("source changed")
    path.write_bytes(native)
    flags = ["--source-date-epoch", epoch] if epoch else []
    run(sys.executable, tools / "valhalla_build_extract", "-c", path, *flags)
    loose = root / "loose"
    tiles.rename(loose)
    tiles.mkdir()
    # Reading only the archive detects index errors that loose tiles could hide.
    run(tools / "valhalla_ways_to_edges", "-c", path)
    export = tiles / "way_edges.txt"
    paths = sorted(loose.rglob("*.gph"))
    if len(paths) != TILES:
        raise ValueError("unexpected tile count for the pinned regional build")
    hashes = "".join(f"{p.relative_to(loose)} {digest(p)}\n" for p in paths)
    return export, dict(
        builder=digest(tools / "valhalla_build_tiles"),
        extractor=digest(tools / "valhalla_build_extract"),
        reader=digest(tools / "valhalla_ways_to_edges"),
        tiles=len(paths),
        tile_list_sha256=hashlib.sha256(hashes.encode()).hexdigest(),
        archive_sha256=digest(root / "tiles.tar"),
    )


def provenance(args, reader):
    native = args.backend / "routing/native"
    pins = json.loads((native / "sources.json").read_bytes())
    source = next(p for p in pins["archives"] if p["path"] == "valhalla")
    manifest = json.loads(reader.with_name(reader.name + ".json").read_bytes())
    if (
        manifest["reader_sha256"] != digest(reader)
        or manifest["library_sha256"] != digest(args.reference / "src/libvalhalla.a")
        or manifest["builder_sha256"] != digest(args.reference / "valhalla_build_tiles")
        or manifest["source_sha256"]
        != digest(Path(__file__).resolve().parents[2] / "src/mjolnir/valhalla_georgia_edges.cc")
        or digest(native / "0001-reproducible-tiles.patch") != pins["patchSha256"]
        or digest(args.reference.parent / "archives/valhalla.tar.gz") != source["sha256"]
    ):
        raise ValueError("pinned reader inputs changed")
    return dict(
        **manifest,
        revision=source["commit"],
        archive_sha256=source["sha256"],
        patch_sha256=pins["patchSha256"],
    )


def main():
    parser = argparse.ArgumentParser()
    for name in ("reference", "tools", "backend", "pbf"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--reference-edges", type=Path, help="exporter built against the pinned engine")
    args = parser.parse_args()
    args.pbf = args.pbf.resolve()
    args.tools = args.tools.resolve()
    args.reference = args.reference.resolve()
    if digest(args.pbf) != SOURCE:
        parser.error("expected the pinned Georgia PBF")
    deploy = args.backend / "deploy/valhalla/valhalla.json"
    settings = json.loads(deploy.read_text().replace("/data/", "./"))
    for section in ("mjolnir", "loki", "thor", "odin", "meili"):
        settings.setdefault(section, {})["logging"] = dict(type="", color=False)
    settings["logging"] = dict(type="", color=False)
    settings["mjolnir"].update(concurrency=4, id_table_size=14_000_000_000)
    config = json.dumps(settings, indent=2).encode()
    native = (args.backend / "routing/native/valhalla.json").read_bytes()
    extra = {}
    if args.reference_edges:
        readers = (args.reference_edges.resolve(), args.tools / "valhalla_georgia_edges")
        extra["cross_read"] = dict(
            reference=provenance(args, readers[0]), candidate_sha256=digest(readers[1])
        )
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        common = (args.pbf, config, native)
        old, ref = build(root / "reference", args.reference, *common, None)
        a, first = build(root / "first", args.tools, *common, EPOCH)
        b, second = build(root / "second", args.tools, *common, EPOCH)
        if first != second or edges(a)[2] != edges(b)[2]:
            raise ValueError("candidate builds differ")
        delta = compare(old, a)
        if args.reference_edges:
            repeat, ref2 = build(root / "repeat", args.reference, *common, None)
            candidate, first["export"] = cross_read(root / "first", readers)
            for directory, receipt, comparison in (
                ("reference", ref, delta),
                ("repeat", ref2, compare(repeat, a)),
            ):
                original, receipt["export"] = cross_read(root / directory, readers)
                comparison["directed_shapes"] = shape_delta(original, candidate)
                del original
                if directory == "repeat":
                    extra["repeat_reference"] = dict(build=receipt, delta=comparison)
    print(
        json.dumps(
            dict(
                source_sha256=SOURCE,
                config_sha256=hashlib.sha256(config).hexdigest(),
                reader_config_sha256=hashlib.sha256(native).hexdigest(),
                reference=ref,
                candidate=first,
                delta=delta,
                **extra,
            ),
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
