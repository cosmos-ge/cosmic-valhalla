"""Supplement the C++ validation tests with JSON Schema and field-team fixture checks."""

import json
import re

from jsonschema import Draft202012Validator

from common import ALL, HERE, TRUCK, at, request
import traffic_inputs as inputs


def check_traffic_schema(root):
    schema = json.loads((root / "docs/georgia/traffic.schema.json").read_bytes())
    Draft202012Validator.check_schema(schema)
    validator = Draft202012Validator(schema)
    for data, mapping, frame in (inputs.district(), inputs.example()):
        frame["network_traffic"].append(inputs.observation(band=5))
        snapshot = inputs.project(inputs.file_bytes(data), mapping, frame)
        notices = dict(version=1, previous_sha256="e" * 64, reopened=snapshot["closures"])
        for packet in (mapping, frame, snapshot, notices):
            validator.validate(packet)
            assert not validator.is_valid(dict(packet, version=2))
            assert not validator.is_valid(dict(packet, unrecognized=True))
        current = dict(frame, eyes_sql_sha256=inputs.EYES_SQL_SHA256)
        validator.validate(current)
        assert not validator.is_valid(dict(current, eyes_sql_sha256="0" * 64))
        for source in ("yandex-inbox", "waze-inbox", "waze-partner", "google-tbilisi"):
            reading = inputs.observation(source=source)
            validator.validate(dict(current, network_traffic=[reading]))
            assert not validator.is_valid(dict(frame, network_traffic=[reading]))
            assert not validator.is_valid(
                dict(current, network_traffic=[dict(reading, scope="private")])
            )
        assert not validator.is_valid(dict(frame, network_traffic=[inputs.observation(side="left")]))
        assert not validator.is_valid(dict(snapshot, as_of_ms=inputs.NOW // 1000))
        assert not validator.is_valid(dict(snapshot, source_sha256="wrong"))
        first = mapping["sections"][0]
        assert not validator.is_valid(dict(mapping, sections=[dict(first, one=0, reverse=[])]))
        assert not validator.is_valid(dict(notices, reopened=[]))
    print("Georgia traffic v1 bindings, frame, snapshot and reopening notice validated")


def main():
    root = HERE.parents[1]
    check_traffic_schema(root)
    schema = json.loads((root / "docs/georgia/v1.schema.json").read_bytes())
    Draft202012Validator.check_schema(schema)
    check = Draft202012Validator(schema)
    code = (root / "src/georgia/graph.h").read_text()
    for key, name in (
        ("mode", "modes"),
        ("road.type", "types"),
        ("road.surface", "surfaces"),
        ("road.flags", "flags"),
        ("lane.kind", "kinds"),
        ("turn", "turns"),
    ):
        labels = re.search(rf"std::array {name} = \{{(.*?)\}};", code, re.S)[1]
        expected = re.findall('"([a-z_]+)"', labels)
        prop = schema["$defs"][key.split(".")[0]]
        if "." in key:
            prop = prop["properties"][key.split(".")[1]]
        assert prop.get("items", prop)["enum"] == (expected[:-2] if name == "turns" else expected), name

    counts = dict(roads=0, lanes=0, turns=0, signs=0)
    for district in ("vake", "saburtalo", "old-tbilisi", "mountains"):
        file = HERE / "fixtures" / f"{district}.json"
        data = json.loads(file.read_bytes())
        check.validate(data)
        assert data["kind"] == "synthetic"
        for r in data["roads"]:
            counts["roads"] += 1
            if "lane_edges_cm" in r:
                offsets = r["lane_edges_cm"]
                assert len(offsets) == len(r["lanes"]) + 1
                assert all(a < b for a, b in zip(offsets, offsets[1:]))
            assert re.search("[ა-ჰ]", r["name"]["ka"])
            for lane in r["lanes"]:
                counts["lanes"] += 1
                for outgoing in lane["to"]:
                    assert "rotation" in outgoing
                    counts["turns"] += 1
                    counts["signs"] += "sign" in outgoing
        assert not check.is_valid(dict(data, kind="survey"))
        assert not check.is_valid(dict(data, country="US"))
        assert not check.is_valid(dict(data, version=2))
    assert counts == {"roads": 38, "lanes": 42, "turns": 47, "signs": 20}
    for mode in ALL:
        q = request(data, mode, at("hut"), at("summit", 1), reroute=True)
        q["locations"] = list(q["locations"])
        check.validate(q)
        assert not check.is_valid(dict(q, taxi_through=True))
        assert not check.is_valid(dict(q, traffic={}))
        assert not check.is_valid(dict(q, blocked=[dict(road="hut", to="ridge")]))
        assert not check.is_valid(dict(q, locations=[at("hut")]))
        assert not check.is_valid(dict(q, departure=None))
        point = dict(lon=44.75, lat=41.71, heading=90, heading_accuracy=5, lane=2, lane_count=3)
        check.validate(dict(q, locations=[point, at("summit")]))
        for key in ("lane", "heading", "heading_accuracy"):
            bad = {k: v for k, v in point.items() if k != key}
            assert not check.is_valid(dict(q, locations=[bad, at("summit")]))
        check.validate(dict(q, arrive_by=q["departure"] + 3600))
        assert not check.is_valid(dict(q, arrive_by=False))
        if mode != "truck":
            assert not check.is_valid(dict(q, truck=TRUCK))
        else:
            assert not check.is_valid({k: v for k, v in q.items() if k != "truck"})
    print("Georgia v1", counts, "modes", len(ALL))


if __name__ == "__main__":
    if not __debug__:
        raise RuntimeError("checks require Python assertions")
    main()
