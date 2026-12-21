"""A survey keeps its stable road IDs, shapes and lane rules when native edge numbers change."""

import json
import subprocess
import sys
import tarfile
from functools import partial
from pathlib import Path
from xml.etree import ElementTree

from benchmark import grid, point
from common import HERE, at, lane, request, road, survey
from regional import shape_delta, shape_index

sys.path.insert(0, str(HERE.parents[1] / "scripts"))
from georgia_bind import bind, match, sha256, verified_rows
from georgia_pack import pack


def export(rows):
    stats = {}
    trailer = f"#v1,2,{len(rows) + 3},1,1,1,{len(rows)}\n".encode()
    result = list(verified_rows(iter([*rows, trailer]), stats, 2))
    assert stats["rows"] == len(rows) and stats["tiles"] == 2 and stats["without_way"] == 1
    return result


def matching():
    a, bend, b = [44.75, 41.71], [44.7505, 41.7101], [44.751, 41.71]
    old = dict(id="east", way_id=21, edge_id=500, shape=[a, bend, b])
    west = dict(id="west", way_id=21, shape=[b, bend, a])
    other = b"22,500,44750000,41710000,44750500,41710100,44751000,41710000\n"
    straight = b"21,501,44750000,41710000,44751000,41710000\n"
    reverse = b"21,502,44751000,41710000,44750500,41710100,44750000,41710000\n"
    correct = b"21,503,44750000,41710000,44750500,41710100,44751000,41710000\n"
    raw = [straight, other, reverse, correct]
    rows = export(raw)
    changes, issues = match([old.copy(), west], reversed(rows))
    assert not issues and changes == [
        dict(road="east", previous=500, proposed=503),
        dict(road="west", previous=None, proposed=502),
    ]
    assert match([old.copy()], rows[:-1]) == ([], [dict(road="east", reason="missing")])
    extra = correct.replace(b",503,", b",504,")
    assert match([old.copy()], export([*raw, extra])) == (
        [],
        [dict(road="east", reason="ambiguous")],
    )
    missing = dict(old, shape=[a, [44.7505001, 41.7101], b])
    assert match([missing, dict(id="south")], rows)[1] == [
        dict(road="east", reason="precision"),
        dict(road="south", reason="unbound"),
    ]

    one = shape_index(rows)
    assert shape_delta(one, shape_index(reversed(rows)))["changed_id"] == 0
    swap = export(
        [straight, other, reverse.replace(b",502,", b",503,"), correct.replace(b",503,", b",502,")]
    )
    assert shape_delta(one, shape_index(swap))["changed_id"] == 2
    duplicate = shape_index(export([*raw, extra]))
    for left, right in [(one, duplicate), (duplicate, one), (duplicate, duplicate)]:
        delta = shape_delta(left, right)
        assert delta["ambiguous_shared"] == 1 and delta["unique_shared"] == 3
    diff = shape_delta(shape_index(rows[:-1]), shape_index(rows[1:]))
    assert diff["only_in_candidate"] == diff["only_in_reference"] == 1
    trailer = b"#v1,2,1,0,0,0,1\n"
    for damaged in [
        [straight],
        [straight, trailer[:-1]],
        [straight, trailer, correct],
        [straight, b"#v1,1,1,0,0,0,1\n"],
        [straight, b"#v1,2,2,0,0,0,1\n"],
        [straight, b"#v1,2,2,0,0,0,2\n"],
        [straight, straight, b"#v1,2,2,0,0,0,2\n"],
        [b"21,501,0,1,2\n", trailer],
    ]:
        try:
            list(verified_rows(iter(damaged), {}, 2))
        except ValueError:
            continue
        raise AssertionError("invalid export accepted")
    for problem in [
        [old, dict(old, id="duplicate")],
        [dict(old, way_id=True)],
    ]:
        try:
            match(problem, rows)
        except ValueError:
            continue
        raise AssertionError("invalid identity accepted")


def check_bindings(tools: Path, work: Path):
    config = work / "archive.json"
    before = json.loads((work / "survey.json").read_bytes())
    source = work / "draft.json"
    # Every stale number still exists on a different road. One new survey row has no prior number.
    roads = before["roads"]
    fresh = [road["edge_id"] for road in roads]
    for row, stale in zip(roads, fresh[1:] + fresh[:1], strict=True):
        row["edge_id"] = stale
    del roads[0]["edge_id"]
    source.write_text(json.dumps(before))
    review = work / "review"
    generation = "benchmark-v2"
    digest = sha256(work / "tiles.tar")
    rebind = partial(bind, tools, config, source, archive_sha256=digest)
    report = rebind(review, generation, synthetic=True)
    assert report["status"] == "needs_review" and report["archive_sha256"] == digest
    assert report["scan"]["tiles"] and report["scan"]["rows"] >= len(roads)
    assert not report["issues"] and len(report["changes"]) == len(roads)
    assert json.loads(source.read_bytes()) == before
    assert json.loads((review / "review.json").read_bytes()) == report
    draft = review / "survey.json"
    expected = json.loads((work / "survey.json").read_bytes())
    assert json.loads(draft.read_bytes()) == dict(expected, generation=generation)
    assert not (review / "lanes.json").exists()
    receipt = pack(tools / "valhalla_georgia", config, draft, work / "checked", synthetic=True)
    assert receipt["sha256"] == report["unreviewed_package_sha256"]

    # Exercise the survey checks on disposable generated data with no manifest or waiver.
    formal = dict(before, kind="survey", valid_until=4102444800)
    source.write_text(json.dumps(formal))
    proposal = rebind(work / "proposal", generation)
    assert proposal["status"] == "needs_review" and not proposal["issues"]
    assert proposal["valid_from"] == before["valid_from"] and proposal["valid_until"] == 4102444800
    expired = work / "expired"
    source.write_text(json.dumps(dict(formal, valid_until=1767225600)))
    issue = rebind(expired, generation)
    assert issue["status"] == "blocked" and issue["issues"] == [dict(reason="expired")]
    assert not (expired / "survey.json").exists() and "unreviewed_package_sha256" not in issue

    cli = [
        sys.executable,
        "-B",
        HERE.parents[1] / "scripts/georgia_bind.py",
        "--tools",
        tools,
        "--tiles",
        config,
        "--generation",
        generation,
        "--archive-sha256",
        digest,
        source,
    ]
    for doc, name, code in [
        (formal, "needs_review", 0),
        (dict(formal, valid_until=1767225600), "blocked", 1),
    ]:
        source.write_text(json.dumps(doc))
        folder = work / name
        reply = subprocess.run([*cli, folder], capture_output=True, timeout=90)
        assert reply.returncode == code and json.loads(reply.stdout)["status"] == name
        assert (folder / "survey.json").exists() == (code == 0)
        assert json.loads((folder / "review.json").read_text()) == (issue if code else proposal)

    for directory, target, synthetic, data in [
        (review, generation, True, before),
        (work / "kind", generation, False, before),
        (work / "stale", before["generation"], True, before),
        (work / "stamps", generation, True, dict(before, tiles=[])),
    ]:
        source.write_text(json.dumps(data))
        try:
            rebind(directory, target, synthetic=synthetic)
        except (ValueError, FileExistsError):
            assert directory == review or not directory.exists()
        else:
            raise AssertionError("invalid draft was accepted")

    # A successful shape lookup cannot authorize a lane, change the hand-mapped rules or
    # bypass native validation. A changed shape can only produce an issue list.
    missing = work / "missing"
    original_way = roads[0]["way_id"]
    roads[0]["way_id"] = 2**60
    source.write_text(json.dumps(before))
    problem = rebind(missing, generation, synthetic=True)
    assert problem["issues"] == [dict(road=roads[0]["id"], reason="missing")]
    assert not (missing / "survey.json").exists()
    roads[0]["way_id"] = original_way
    roads[0]["lanes"][0]["access"] = []
    source.write_text(json.dumps(before))
    invalid = work / "invalid"
    try:
        rebind(invalid, generation, synthetic=True)
    except subprocess.CalledProcessError:
        assert not invalid.exists()
    else:
        raise AssertionError("published an invalid draft")

    remote = work / "remote.json"
    remote.write_text(json.dumps({"mjolnir": {"tile_url": "https://example.invalid/"}}))
    reply = subprocess.run([tools / "valhalla_georgia_edges", remote], capture_output=True, timeout=10)
    assert (
        reply.returncode == 1 and not reply.stdout and reply.stderr.strip() == b"remote_tiles_disabled"
    )
    partial_tar = work / "truncated.tar"
    with (work / "tiles.tar").open("rb") as stream:
        partial_tar.write_bytes(stream.read(600))
    broken = work / "truncated.json"
    settings = json.loads(config.read_text())
    settings["mjolnir"].update(tile_dir="./tiles", tile_extract="truncated.tar")
    broken.write_text(json.dumps(settings))
    source.write_text(json.dumps(before))
    for filename, checksum in [(config, "0" * 64), (broken, sha256(partial_tar))]:
        try:
            bind(
                tools,
                filename,
                source,
                work / "bad",
                generation,
                synthetic=True,
                archive_sha256=checksum,
            )
        except (ValueError, tarfile.TarError):
            assert not (work / "bad").exists()
        else:
            raise AssertionError("wrong or incomplete archive accepted")
    # The whole loose tile set is still present. An archive error must never select it.
    empty = work / "empty.tar"
    with tarfile.open(empty, "w"):
        pass
    settings["mjolnir"]["tile_extract"] = "empty.tar"
    broken.write_text(json.dumps(settings))
    scan = subprocess.run(
        [tools / "valhalla_georgia_edges", broken], cwd=work, capture_output=True, timeout=10
    )
    assert scan.returncode == 1 and scan.stderr.strip() == b"edge_export_failed"
    return len(report["changes"])


def check_specialty(tools, config, root):
    # The auto-only index omits all three ways. A bind needs the actual directed base edges.
    edges, doc = grid(4, "shared")
    osm = ElementTree.fromstring(doc)
    roads, cases = [], []
    for way, highway, mode, kind in [
        (1, "residential", "bus", "bus"),
        (2, "cycleway", "bicycle", "cycle"),
        (3, "footway", "pedestrian", "foot"),
    ]:
        node = osm.find(f"way[@id='{way}']")
        node.find("tag[@k='highway']").set("v", highway)
        for k, v in [("motor_vehicle", "no"), ("surface", "asphalt")]:
            ElementTree.SubElement(node, "tag", k=k, v=v)
        if mode == "bus":
            ElementTree.SubElement(node, "tag", k="bus", v="yes")
        for number, direction, a, b, *_ in edges:
            if number == way:
                name = f"{mode}-{direction}"
                roads.append(
                    road(
                        name,
                        [point(*a), point(*b)],
                        [lane([mode], kind=kind)],
                        way_id=way,
                        type="street" if mode == "bus" else highway,
                    )
                )
                cases.append((name, mode))

    # One curved way crosses another road. A missing shape vertex or the entire unsplit way
    # must not bind to either adjacent base segment.
    bend = point(1.5, 0.18)
    osm.insert(16, ElementTree.Element("node", id="17", lat=str(bend[1]), lon=str(bend[0]), version="1"))
    way = osm.find("way[@id='8']")
    extension = osm.find("way[@id='15']")
    way.insert(1, ElementTree.Element("nd", ref="17"))
    way.insert(3, extension.findall("nd")[1])
    osm.remove(extension)
    for segment, shape in enumerate([[point(1, 0), bend, point(2, 0)], [point(2, 0), point(3, 0)]]):
        for direction, path in enumerate([shape, shape[::-1]]):
            name = f"bend-{segment}-{direction}"
            roads.append(road(name, path, [lane(["auto"])], way_id=8))
            cases.append((name, "auto"))
    # The two directions collapse to one key at native vertex precision.
    tiny = point(3, 3)
    osm.insert(
        17,
        ElementTree.Element("node", id="18", lat=str(tiny[1]), lon=f"{tiny[0] + 1e-7:.7f}", version="1"),
    )
    stub = ElementTree.SubElement(osm, "way", id="25", version="1")
    for ref in ("16", "18"):
        ElementTree.SubElement(stub, "nd", ref=ref)
    ElementTree.SubElement(stub, "tag", k="highway", v="residential")
    settings = json.loads(config.read_bytes())
    settings["mjolnir"].update(tile_dir="./tiles", tile_extract="./tiles.tar", concurrency=1)
    settings["logging"] = {"type": ""}
    cfg = root / "checks.json"
    cfg.write_text(json.dumps(settings))
    ElementTree.ElementTree(osm).write(root / "specialty.osm")
    for cmd in [
        ["osmium", "cat", "specialty.osm", "-o", "specialty.pbf"],
        [tools / "valhalla_build_tiles", "-c", cfg, "-j", "1", "specialty.pbf"],
        [tools / "valhalla_ways_to_edges", "-c", cfg],
        [
            sys.executable,
            tools / "valhalla_build_extract",
            "-c",
            cfg,
            "--source-date-epoch",
            "1797196859",
        ],
    ]:
        subprocess.run(cmd, cwd=root, check=True, timeout=240, stdout=subprocess.DEVNULL)
    motor = (root / "tiles/way_edges.txt").read_text().splitlines()
    assert motor and all(int(line.split(",", 1)[0]) > 3 for line in motor)
    source, folder = root / "specialty.json", root / "proposed"
    source.write_text(json.dumps(survey(roads)))
    propose = partial(
        bind, tools, cfg, source, archive_sha256=sha256(root / "tiles.tar"), synthetic=True
    )
    receipt = propose(folder, "specialty-2")
    assert not receipt["issues"] and len(receipt["changes"]) == len(cases) == 10
    draft = folder / "survey.json"
    data = json.loads(draft.read_bytes())
    requests = [request(data, mode, at(name), at(name, 1)) for name, mode in cases]
    replies = subprocess.check_output(
        [
            tools / "valhalla_georgia",
            "--allow-synthetic",
            "--tiles",
            cfg,
            "--generation",
            data["generation"],
            draft,
        ],
        cwd=root,
        input="".join(json.dumps(q) + "\n" for q in requests),
        text=True,
        timeout=60,
    )
    for (name, _), reply in zip(cases, replies.splitlines(), strict=True):
        assert json.loads(reply)["steps"][0]["road"] == name
    removed = [
        dict(roads[6], shape=path, id=f"wrong{i}")
        for i, path in enumerate(
            [[point(1, 0), point(2, 0)], [point(1, 0), bend, point(2, 0), point(3, 0)]]
        )
    ]
    source.write_text(json.dumps(survey(removed)))
    rejected = propose(root / "miss", "specialty-3")
    assert rejected["issues"] == [
        dict(road="wrong0", reason="missing"),
        dict(road="wrong1", reason="missing"),
    ]
    collapsed = [road("short", [tiny, tiny], [lane(["auto"])], way_id=25)]
    source.write_text(json.dumps(survey(collapsed)))
    assert propose(root / "ambiguous", "specialty-4")["issues"] == [
        dict(road="short", reason="ambiguous")
    ]
    assert not (root / "ambiguous/survey.json").exists()
    # Try to grant private cars the geometrically identical bus-only segment.
    roads[0]["lanes"] = [lane(["auto"])]
    source.write_text(json.dumps(survey(roads)))
    try:
        propose(root / "veto", "specialty-3")
    except subprocess.CalledProcessError as error:
        assert error.stderr.strip() == b"tile_mismatch" and not (root / "veto").exists()
    else:
        raise AssertionError("geometric match bypassed native vehicle access")
