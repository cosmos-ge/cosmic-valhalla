"""Replay a generated Valhalla district against a standalone worker with no tile access."""

import argparse
import hashlib
import json
import subprocess
import sys
import tempfile
from pathlib import Path

from benchmark import corpus, hashes, sha
from common import ALL, HERE, request


def run(args, cwd, queries=b"", refusal=None):
    result = subprocess.run(args, input=queries, cwd=cwd, capture_output=True, timeout=120, check=False)
    if refusal:
        assert result.returncode == 1 and not result.stdout
        assert result.stderr.strip() == refusal.encode(), refusal
    elif result.returncode != 0:
        raise RuntimeError(f"worker exited with code {result.returncode}")
    return result.stdout


def check(native, offline, work, samples):
    stamp = json.loads((work / "inputs.json").read_bytes())
    assert stamp["generated"] == hashes(work)
    config, source = work / "valhalla.json", work / "survey.json"
    generation = "benchmark-v1"
    with tempfile.TemporaryDirectory() as tmp:
        folder = Path(tmp)
        package = folder / "pinned"
        archive = package / "lanes.json"
        receipt = json.loads(
            run(
                [
                    sys.executable,
                    HERE.parents[1] / "scripts/georgia_pack.py",
                    "--engine",
                    native,
                    "--tiles",
                    config,
                    "--allow-synthetic",
                    source,
                    package,
                ],
                folder,
            )
        )
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        assert digest == receipt["sha256"]
        assert receipt == json.loads((package / "manifest.json").read_bytes())
        data = json.loads(archive.read_bytes())
        assert receipt["tiles"] == len(data["tiles"]) > 0
        assert receipt["roads"] == len(data["roads"]) == stamp["roads"]
        flags = ["--allow-synthetic", "--generation", generation, "--prepare"]
        portable = [offline, *flags, "--package-sha256", digest, archive]
        actor = [native, *flags, "--tiles", config, archive]

        topology = stamp["inputs"]["topology"]
        modes = ALL if topology == "shared" else ["auto"]
        replies = hashlib.sha256()
        total = 0
        # Limit the stored native and portable replies to one profile at a time.
        for mode in modes:
            cases = []
            for arterial in [False, True] if topology == "mixed" else [False]:
                for scenario in ("new_destination", "same_destination"):
                    for i, (a, b) in enumerate(
                        corpus(stamp["inputs"]["size"], samples, topology, scenario, arterial)
                    ):
                        cases.append(
                            request(
                                data,
                                mode,
                                dict(a, heading_accuracy=5),
                                b,
                                language="ka" if i % 3 else "en",
                                format="detail" if i % 2 else "navigation",
                                reroute=scenario == "same_destination",
                            )
                        )
            cases += [dict(cases[0], generation="stale"), dict(cases[-1], taxi_through=True)]
            queries = b"".join((json.dumps(x) + "\n").encode() for x in cases)
            direct = run(actor, work, queries)
            replay = run(portable, folder, queries)
            assert direct.count(b'"tile_binding":"native"') == len(cases) - 2
            assert direct.replace(b'"tile_binding":"native"', b'"tile_binding":"package"') == replay
            assert [json.loads(x) for x in replay.splitlines()[-2:]] == [
                {"error": "generation_mismatch"},
                {"error": "invalid_request"},
            ]
            assert len(replay.splitlines()) == len(cases)
            total += len(cases)
            replies.update(replay)
        run([offline, *flags, "--tiles", config, archive], folder, refusal="native_tiles_unavailable")
        run([offline, "--package-sha256", digest, archive], folder, refusal="synthetic_disabled")
        data["tiles"][0][-1] ^= 1
        archive.write_text(json.dumps(data))
        run(portable, folder, refusal="package_mismatch")
        run(actor, work, refusal="tile_mismatch")
        return dict(
            **receipt,
            cases=total,
            modes=modes,
            replies_sha256=replies.hexdigest(),
            native_sha256=sha(native),
            offline_sha256=sha(offline),
            offline_refused_tiles=True,
        )


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("native", type=Path)
    parser.add_argument("offline", type=Path)
    parser.add_argument("work", type=Path, help="A directory created by benchmark.py --reuse")
    parser.add_argument("--samples", type=int, default=400)
    opts = parser.parse_args()
    if not __debug__ or opts.samples <= 0:
        parser.error("enable assertions and provide a positive sample count")
    print(
        json.dumps(
            check(opts.native.resolve(), opts.offline.resolve(), opts.work.resolve(), opts.samples)
        )
    )
