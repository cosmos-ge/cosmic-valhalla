"""Measure one offline auto worker's resident memory on Linux, including package load."""

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from benchmark import corpus, hashes, sha
from common import HERE, request
from package_replay import run


def measure(command, directory, queries):
    digest = hashlib.sha256()
    with subprocess.Popen(command, cwd=directory, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
        for q in queries:
            p.stdin.write(q)
            p.stdin.flush()
            reply = p.stdout.readline()
            route = json.loads(reply)
            assert route["steps"] and route["tile_binding"] == "package"
            digest.update(reply)
        status = Path(f"/proc/{p.pid}/status").read_text().splitlines()
        kib = {}
        for line in status:
            if line.startswith(("VmHWM:", "VmRSS:")):
                name, value, unit = line.split()
                assert unit == "kB"
                kib[name[:-1]] = int(value)
        p.stdin.close()
        assert p.wait(timeout=10) == 0
    return dict(peak_kib=kib["VmHWM"], current_kib=kib["VmRSS"], replies_sha256=digest.hexdigest())


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("native", type=Path)
    parser.add_argument("offline", type=Path)
    parser.add_argument("work", type=Path, help="A directory built by benchmark.py --reuse")
    args = parser.parse_args()
    if not __debug__ or not Path("/proc/self/status").exists():
        parser.error("requires Linux procfs and Python assertions")
    work = args.work.resolve()
    stamp = json.loads((work / "inputs.json").read_bytes())
    assert stamp["generated"] == hashes(work)
    spec = stamp["inputs"]
    queries = []
    for workload in ["new_destination", "same_destination"]:
        for origin, goal in corpus(spec["size"], 400, spec["topology"], workload, False):
            q = request(
                {"generation": "benchmark-v1"},
                "auto",
                dict(origin, heading_accuracy=5),
                goal,
                reroute=workload == "same_destination",
                language="en",
                format="navigation",
            )
            queries.append(json.dumps(q, separators=(",", ":")).encode() + b"\n")
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        package = folder / "pinned"
        receipt = json.loads(
            run(
                [
                    sys.executable,
                    HERE.parents[1] / "scripts/georgia_pack.py",
                    "--engine",
                    args.native.resolve(),
                    "--tiles",
                    work / "valhalla.json",
                    "--allow-synthetic",
                    work / "survey.json",
                    package,
                ],
                folder,
            )
        )
        archive = package / "lanes.json"
        assert sha(archive) == receipt["sha256"]
        command = [
            args.offline.resolve(),
            "--allow-synthetic",
            "--generation",
            "benchmark-v1",
            "--package-sha256",
            receipt["sha256"],
        ]
        ordinary = measure([*command, archive], folder, queries)
        prepared = measure([*command, "--prepare-once", archive], folder, queries)
        assert ordinary["replies_sha256"] == prepared["replies_sha256"]
        print(
            json.dumps(
                dict(
                    **receipt,
                    calls=len(queries),
                    ordinary=ordinary,
                    prepared=prepared,
                    native_sha256=sha(args.native),
                    offline_sha256=sha(args.offline),
                )
            )
        )


if __name__ == "__main__":
    main()
