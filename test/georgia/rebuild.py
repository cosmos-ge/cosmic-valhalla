"""Build a district twice, compare tile bytes, then disconnect from the native tile store."""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from benchmark import build, hashes, sha
from bindings import check_bindings, check_specialty, matching
from common import HERE
from package_replay import check
from regional import compare


def check_archive(tools, work):
    def stamps(config):
        command = [
            tools / "valhalla_georgia",
            "--tiles",
            config,
            "--generation",
            "benchmark-v1",
            "--allow-synthetic",
            "--tile-manifest",
            "survey.json",
        ]
        return json.loads(subprocess.check_output(command, cwd=work, timeout=120))

    loose = stamps("valhalla.json")
    subprocess.run(
        [
            sys.executable,
            tools / "valhalla_build_extract",
            "-c",
            "valhalla.json",
            "--source-date-epoch",
            "1797196859",
        ],
        cwd=work,
        check=True,
        timeout=120,
        stdout=subprocess.DEVNULL,
    )
    settings = json.loads((work / "valhalla.json").read_bytes())
    settings["mjolnir"]["tile_dir"] = "./absent"
    (work / "archive.json").write_text(json.dumps(settings))
    assert loose and stamps("archive.json") == loose, "tile identity changed inside tar"
    return sha(work / "tiles.tar")


def check_reused_ids(root):
    original, reordered, replacement = (root / f"{i}.txt" for i in range(3))
    original.write_text("1,1,4,0,5\n2,1,6\n3,0,7\n")
    reordered.write_text("3,0,7\n1,0,5,1,4\n2,1,6\n")
    same = compare(original, reordered)
    assert same["reference_export_sha256"] == same["candidate_export_sha256"]
    assert same["changed_ways"] == same["repurposed_ids"] == 0
    replacement.write_text("1,0,4,1,5\n2,1,8\n4,0,6\n")
    result = compare(original, replacement)
    assert result["shared_ids"] == result["repurposed_ids"] == 3
    assert result["changed_ways"] == 2 and result["changed_directions"] == 0
    assert result["added_ways"] == result["removed_ways"] == 1
    replacement.write_text("1,1,4\n2,1,4\n")
    try:
        compare(original, replacement)
    except ValueError as exc:
        assert "ambiguous" in str(exc)
    else:
        raise AssertionError("accepted duplicate edge ID")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("tools", type=Path)
    parser.add_argument("offline", type=Path)
    args = parser.parse_args()
    if not __debug__:
        parser.error("checks require Python assertions")
    tools = args.tools.resolve()
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        check_reused_ids(root)
        matching()
        config = root / "config.json"
        config.write_bytes(subprocess.check_output([HERE.parents[1] / "scripts/valhalla_build_config"]))
        check_specialty(tools, config, root)
        for topology, size in [("mixed", 41), ("shared", 17)]:
            runs = []
            for i in range(2):
                work = root / f"{topology}-{i}"
                work.mkdir()
                stats = build(tools, config, work, size, topology)
                stats["archive_sha256"] = check_archive(tools, work)
                runs.append(
                    dict(inputs=dict(size=size, topology=topology), generated=hashes(work), **stats)
                )
            assert runs[0] == runs[1], "non-reproducible build"
            (work / "inputs.json").write_text(json.dumps(runs[1]))
            rebound = check_bindings(tools, work)
            receipt = check(tools / "valhalla_georgia", args.offline.resolve(), work, 32)
            binaries = {
                tool: sha(tools / tool)
                for tool in (
                    "valhalla_build_tiles",
                    "valhalla_ways_to_edges",
                    "valhalla_build_extract",
                    "valhalla_georgia_edges",
                )
            }
            print(
                json.dumps(
                    dict(binaries=binaries, rebuilt=runs[1], rebound=rebound, replay=receipt),
                    sort_keys=True,
                )
            )


if __name__ == "__main__":
    main()
