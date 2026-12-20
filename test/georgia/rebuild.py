"""Build a district twice, compare tile bytes, then disconnect from the native tile store."""

import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from benchmark import build, hashes, sha
from common import HERE
from package_replay import check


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
        config = root / "config.json"
        config.write_bytes(subprocess.check_output([HERE.parents[1] / "scripts/valhalla_build_config"]))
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
            receipt = check(tools / "valhalla_georgia", args.offline.resolve(), work, 32)
            binaries = {
                tool: sha(tools / tool)
                for tool in ("valhalla_build_tiles", "valhalla_ways_to_edges", "valhalla_build_extract")
            }
            print(json.dumps(dict(binaries=binaries, rebuilt=runs[1], replay=receipt), sort_keys=True))


if __name__ == "__main__":
    main()
