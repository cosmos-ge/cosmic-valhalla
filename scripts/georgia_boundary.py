"""Extract the outer ring of relation 28699 from a Georgia OSM PBF at polyline6 precision."""

import argparse
import json
import subprocess
import tempfile
from pathlib import Path


def outline(pbf):
    with tempfile.TemporaryDirectory() as folder:
        subset = Path(folder) / "ge.osm.pbf"
        subprocess.run(["osmium", "getid", "-r", pbf, "r28699", "-o", subset], check=True)
        export = subprocess.check_output(
            ["osmium", "export", "-f", "geojsonseq", "-u", "type_id", "--geometry-types=polygon", subset]
        )
    for line in export.split(b"\x1e"):
        if not line.strip():
            continue
        feature = json.loads(line)
        if feature.get("id") != "a57399":  # libosmium area ID = relation ID * 2 + 1
            continue
        if feature["properties"]["ISO3166-1"] != "GE" or feature["geometry"]["type"] != "MultiPolygon":
            raise ValueError("wrong country")
        ((points,),) = feature["geometry"]["coordinates"]
        ring = [(round(x * 1e6), round(y * 1e6)) for x, y in points]
        if ring[0] != ring[-1] or len(set(ring)) != len(ring) - 1:
            raise ValueError("open or duplicate boundary")
        ring.pop()
        i = ring.index(min(ring))
        return ring[i:] + ring[:i]
    raise ValueError("incomplete Georgia relation")


def render(points):
    yield "// © OpenStreetMap contributors, ODbL 1.0. https://www.openstreetmap.org/copyright"
    yield "// Relation 28699. See scripts/georgia_boundary.py for regeneration."
    for i in range(0, len(points), 4):
        yield " ".join(f"{{{x}, {y}}}," for x, y in points[i : i + 4])


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("pbf", type=Path)
    cli.add_argument("output", type=Path)
    args = cli.parse_args()
    args.output.write_text("\n".join(render(outline(args.pbf))) + "\n", encoding="utf8")
