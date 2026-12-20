"""Build the same actor timing loop against an existing trusted Valhalla CMake build."""

import argparse
import json
import shlex
import subprocess
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("build", type=Path, help="Static Release build using Unix Makefiles")
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    build = args.build.resolve()
    commands = json.loads((build / "compile_commands.json").read_bytes())
    target = "valhalla_build_tiles"
    records = [c for c in commands if Path(c["file"]).name == target + ".cc"]
    if len(records) != 1:
        parser.error("build valhalla_build_tiles first with CMAKE_EXPORT_COMPILE_COMMANDS=ON")
    command = shlex.split(records[0]["command"])
    flags = command[: command.index("-o")]
    link = shlex.split((build / "CMakeFiles" / (target + ".dir") / "link.txt").read_text())
    if "-DNDEBUG" not in flags or "-O3" not in flags or "src/libvalhalla.a" not in link:
        parser.error("expected a static Release build")
    source = Path(__file__).resolve().with_name("compare.cc")
    output = args.output.resolve()
    if output.exists():
        parser.error("choose a new output path")
    with tempfile.TemporaryDirectory() as tmp:
        obj = Path(tmp) / "reference.o"
        subprocess.run([*flags, "-c", source, "-o", obj], cwd=records[0]["directory"], check=True)
        libs = link[link.index("src/libvalhalla.a") :]
        subprocess.run([link[0], "-O3", "-DNDEBUG", obj, "-o", output, *libs], cwd=build, check=True)


if __name__ == "__main__":
    main()
