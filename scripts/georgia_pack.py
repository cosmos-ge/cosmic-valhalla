"""Bind a lane survey to local native tiles. Publish the returned SHA-256 through a trusted channel."""

import argparse
import hashlib
import json
from pathlib import Path
from subprocess import run
from tempfile import TemporaryDirectory


def unique(entries):
    data = dict(entries)
    if len(entries) != len(data):
        raise ValueError("duplicate survey key")
    return data


def encode(survey):
    return (
        json.dumps(survey, ensure_ascii=False, allow_nan=False, sort_keys=True, separators=(",", ":"))
        + "\n"
    ).encode()


def pack(engine, config, survey, directory, *, synthetic=False):
    if survey.stat().st_size > 256 << 20:
        raise ValueError("survey too large")
    directory = directory.resolve()
    config = config.resolve()
    data = json.loads(survey.read_bytes(), object_pairs_hook=unique)
    if data["kind"] != ("synthetic" if synthetic else "survey"):
        raise ValueError("survey kind does not match the requested package")
    if "tiles" in data:
        raise ValueError("expected an unbound source without an existing tile manifest")
    command = [
        str(engine.resolve()),
        "--tiles",
        str(config.resolve()),
        "--generation",
        data["generation"],
    ]
    flags = ["--allow-synthetic"] if synthetic else []
    if directory.exists():
        raise FileExistsError("use a new output directory")
    directory.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=directory.parent) as scratch:
        folder = Path(scratch)
        pending = folder / "package"
        pending.mkdir()
        source = folder / "audit.json"
        # Only the first pass can discover tile stamps. The second enforces the original kind.
        source.write_bytes(encode(dict(data, kind="synthetic")))
        probe = run(
            [*command, "--allow-synthetic", "--tile-manifest", source],
            cwd=config.parent,
            check=True,
            capture_output=True,
        )
        data["tiles"] = json.loads(probe.stdout)
        if not data["tiles"]:
            raise ValueError("empty tile manifest")
        path = pending / "lanes.json"
        content = encode(data)
        path.write_bytes(content)
        run([*command, *flags, "--check", path], cwd=config.parent, check=True)
        digest = hashlib.sha256(content).hexdigest()
        receipt = dict(
            version=1,
            generation=data["generation"],
            kind=data["kind"],
            sha256=digest,
            bytes=len(content),
            roads=len(data["roads"]),
            tiles=len(data["tiles"]),
        )
        (pending / "manifest.json").write_bytes(encode(receipt))
        pending.rename(directory)
    return receipt


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--engine", type=Path, required=True)
    parser.add_argument("--tiles", type=Path, required=True, help="local Valhalla configuration")
    parser.add_argument("--allow-synthetic", action="store_true")
    parser.add_argument("survey", type=Path)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    print(
        json.dumps(
            pack(args.engine, args.tiles, args.survey, args.directory, synthetic=args.allow_synthetic),
            sort_keys=True,
        )
    )
