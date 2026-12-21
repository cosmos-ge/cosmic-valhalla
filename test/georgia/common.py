"""Synthetic survey helpers. All offsets are fractions of the directed road."""

import json
from pathlib import Path
from subprocess import PIPE, Popen

HERE = Path(__file__).resolve().parent
MOTOR = ["auto", "bus", "taxi", "truck", "motorcycle", "moped"]
WALK = ["hiking", "pedestrian"]
ALL = MOTOR + WALK + ["bicycle"]
MONDAY = 1767585600  # 2026-01-05 08:00 Asia/Tbilisi
TRUCK = dict(height_cm=360, width_cm=240, length_cm=980, mass_kg=12000, axle_kg=6500, hazmat=False)


def survey(roads, generation="test"):
    points = [point for road in roads for point in road["shape"]]
    west, south = [round(min(coords) - 0.001, 6) for coords in zip(*points)]
    east, north = [round(max(coords) + 0.001, 6) for coords in zip(*points)]
    return dict(
        version=1,
        country="GE",
        generation=generation,
        kind="synthetic",
        valid_from=1735689600,
        valid_until=1893456000,
        coverage=[[[west, south], [east, south], [east, north], [west, north]]],
        exclusions=[],
        roads=roads,
    )


def road(name, shape, lanes, **kw):
    return dict(
        id=name,
        name=kw.pop("name_text", dict(ka=name, en=name)),
        shape=shape,
        type=kw.pop("type", "street"),
        charge=kw.pop("charge", "free"),
        speed_kph=kw.pop("speed_kph", 40),
        surface=kw.pop("surface", "paved"),
        level=kw.pop("level", 0),
        lanes=lanes,
        **kw,
    )


def lane(access, *turns, **kw):
    return dict(
        kind=kw.pop("kind", "general"),
        access=access,
        arrows=sorted({turn["turn"] for turn in turns}),
        to=list(turns),
        **kw,
    )


def turn(road, turn="through", lane=1, **kw):
    return dict(road=road, lane=lane, turn=turn, **kw)


def at(road, along=0, lane=None):
    return dict(road=road, along=along, **({} if lane is None else {"lane": lane}))


def request(data, mode, *locations, **kw):
    if mode == "truck":
        kw.setdefault("truck", TRUCK)
    return dict(
        version=1,
        generation=data["generation"],
        mode=mode,
        departure=kw.pop("departure", MONDAY),
        locations=locations,
        **kw,
    )


class Engine:
    def __init__(self, exe, path, *options):
        self.worker = Popen(
            [str(exe), "--allow-synthetic", *options, str(path)],
            encoding="utf8",
            stdin=PIPE,
            stdout=PIPE,
            stderr=PIPE if "--stats" in options else None,
        )

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.worker.stdin.close()
        self.worker.stdout.close()
        if self.worker.stderr:
            self.worker.stderr.close()
        if self.worker.wait(timeout=10) and _[0] is None:
            raise RuntimeError("router exited unexpectedly")

    def __call__(self, obj):
        line = obj if isinstance(obj, str) else json.dumps(obj, separators=(",", ":"))
        self.worker.stdin.write(line + "\n")
        self.worker.stdin.flush()
        answer = self.worker.stdout.readline()
        if not answer:
            raise RuntimeError("missing reply")
        result = json.loads(answer)
        self.stats = {}
        if self.worker.stderr and "error" not in result:
            self.stats = {
                k: int(v) for k, v in (pair.split("=") for pair in self.worker.stderr.readline().split())
            }
        return result
