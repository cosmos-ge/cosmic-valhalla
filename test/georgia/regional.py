"""Rebuild a local Georgia extract twice and measure the cost of reusing old edge IDs."""

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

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
    hashes = "".join(f"{p.relative_to(loose)} {digest(p)}\n" for p in paths)
    return export, dict(
        builder=digest(tools / "valhalla_build_tiles"),
        extractor=digest(tools / "valhalla_build_extract"),
        reader=digest(tools / "valhalla_ways_to_edges"),
        tiles=len(paths),
        tile_list_sha256=hashlib.sha256(hashes.encode()).hexdigest(),
        archive_sha256=digest(root / "tiles.tar"),
    )


def main():
    parser = argparse.ArgumentParser()
    for name in ("reference", "tools", "backend", "pbf"):
        parser.add_argument("--" + name, required=True, type=Path)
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
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        common = (args.pbf, config, native)
        old, ref = build(root / "reference", args.reference, *common, None)
        a, first = build(root / "first", args.tools, *common, EPOCH)
        b, second = build(root / "second", args.tools, *common, EPOCH)
        if first != second or edges(a)[2] != edges(b)[2]:
            raise ValueError("candidate builds differ")
        delta = compare(old, a)
    print(
        json.dumps(
            dict(
                source_sha256=SOURCE,
                config_sha256=hashlib.sha256(config).hexdigest(),
                reader_config_sha256=hashlib.sha256(native).hexdigest(),
                reference=ref,
                candidate=first,
                delta=delta,
            ),
            indent=2,
        )
    )


if __name__ == "__main__":
    main()
