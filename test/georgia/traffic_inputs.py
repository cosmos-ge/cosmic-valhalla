"""Signed Trafficer sections, expiring observations and reviewed geometry."""

import copy
import hashlib
import json
import sys
import unittest
from pathlib import Path

from common import HERE, MOTOR, at, lane, request, road, survey, turn
from traffic import EXTRACT, LAYOUT, NOW, file_bytes, sha

sys.path.insert(0, str(HERE.parents[1] / "scripts"))
from georgia_pack import encode
from georgia_traffic import EYES_SQL_SHA256, project

KEY = 7_800_000
A, B, C = [[round(44.780 + 0.0004 * i, 6), 41.75] for i in range(3)]


def span(name, a=0, b=1):
    return {"road": name, "from": a, "to": b}


def observation(section=KEY, side="forward", source="google", **kw):
    row = dict(
        section=section,
        side=side,
        source=source,
        band=2,
        captured_ms=NOW,
        provider_ms=NOW - 200,
        usable_ms=NOW - 350,
        ratio=None,
        kmh=15,
    )
    return dict(row, **kw)


def metadata(data, sections):
    manifest = dict(
        version=1,
        package_sha256=sha(data),
        generation=data["generation"],
        layout=LAYOUT,
        source_sha256=EXTRACT,
        sections=sections,
    )
    packet = dict(
        version=1,
        as_of_ms=NOW,
        layout=LAYOUT,
        source_sha256=EXTRACT,
        network_traffic=[],
        fresh_observations=[],
        waze_closures=[],
    )
    return manifest, packet


def district():
    data = survey(
        [
            road("ab", [A, B], [lane(MOTOR, turn("bc"))], way_id=78, edge_id=1),
            road("bc", [B, C], [lane(MOTOR)], way_id=78, edge_id=2),
            road("ca", [C, B, A], [lane(MOTOR)], way_id=78, edge_id=3),
        ]
    )
    section = dict(
        section=KEY,
        one=0,
        rank=1,
        shape=[A, B, C],
        forward=[span("ab"), span("bc")],
        reverse=[span("ca")],
    )
    return data, *metadata(data, [section])


def example():
    data = json.loads((HERE / "fixtures/vake.json").read_bytes())
    data["generation"] = "vake-traffic-v1"
    for i, r in enumerate(data["roads"], 1):
        r.update(edge_id=i, way_id=i + 76)
    avenue = data["roads"][1]
    fractions = [x / 249029 for x in (0, 62257, 124514, 155643, 202336, 249029)]
    for_section = [*avenue["shape"][:-1], [44.752438, 41.71], avenue["shape"][-1]]
    sections = [
        dict(
            section=KEY + i,
            one=1,
            rank=1,
            shape=for_section[i : i + 2],
            forward=[span("avenue", a, b)],
            reverse=[],
        )
        for i, (a, b) in enumerate(zip(fractions, fractions[1:]))
    ]
    exit_points = [[44.753, 41.71], [44.753, 41.7095], [44.753, 41.709]]
    for i in range(2):
        sections.append(
            dict(
                section=8_000_000 + i,
                one=1,
                rank=1,
                shape=exit_points[i : i + 2],
                forward=[span("bus-turn", i / 2, (i + 1) / 2)],
                reverse=[],
            )
        )
    m, f = metadata(data, sections)
    f["network_traffic"] = [observation(KEY + i, kmh=5) for i in range(2)]
    return data, m, f


def write_example(folder):
    folder.mkdir(mode=0o700)
    data, links, normal = example()
    (folder / "lanes.json").write_bytes(file_bytes(data))
    (folder / "sections.json").write_bytes(file_bytes(links))
    jam = [observation(8_000_000 + i, source="waze", kmh=4, band=4) for i in range(2)]
    hidden = [
        observation(8_000_000, side="whole", kmh=40, band=1),
        observation(8_000_000, source="waze", band=5, kmh=None, provider_ms=None),
    ]
    for name, extra in [("normal", []), ("jam", jam), ("closed", hidden)]:
        raw = dict(normal, network_traffic=[*normal["network_traffic"], *extra])
        (folder / (name + ".json")).write_bytes(file_bytes(raw))
    with (folder / "requests.ndjson").open("wb") as out:
        for fix in [at("feeder"), at("avenue", 0.55, 2), at("avenue", 0.91, 3)]:
            q = request(data, "taxi", fix, at("park", 1), reroute=fix["road"] == "avenue")
            out.write(file_bytes(q) + b"\n")
    print(links["package_sha256"])


class Projection(unittest.TestCase):
    def setUp(self):
        self.data, self.manifest, self.frame = district()
        self.link = self.manifest["sections"][0]

    def make(self, *rows, demo=False):
        self.frame["network_traffic"] = list(rows)
        return project(file_bytes(self.data), self.manifest, self.frame, synthetic_bands=demo)

    def test_one_section_covers_two_directed_edges_but_not_the_reverse(self):
        a, b = self.make(observation())["penalties"]
        self.assertEqual([a["road"], b["road"]], ["ab", "bc"])
        self.assertGreater(a["penalty_ms"], 1000)
        (west,) = self.make(observation(side="reverse", kmh=None, ratio=0.5))["penalties"]
        self.assertEqual(west["road"], "ca")
        self.assertGreater(west["penalty_ms"], 5000)
        self.assertEqual(west["observed_ms"], NOW - 350)
        self.assertEqual(self.make(observation(side="whole"))["penalties"], [])

    def test_precedence_is_independent_of_input_order(self):
        legacy = observation(side="whole", source="google")
        f = observation(source="yandex")
        g = observation(side="reverse", source="waze")
        self.assertEqual(self.make(legacy, f, g)["penalties"], [])
        self.assertEqual(self.make(g, f, legacy)["penalties"], [])
        self.assertEqual(len(self.make(g, f)["penalties"]), 3)
        rival = observation(source="yandex", kmh=20)
        self.assertEqual(self.make(rival, f)["penalties"], [])
        self.assertEqual(self.make(f, rival)["penalties"], [])

    def test_collector_order_is_pinned_and_preserves_archived_frames(self):
        tile = observation(source="google-tile", side="whole")
        direct = observation(source="waze", kmh=20)
        partner = observation(source="waze-partner", kmh=7)
        inbox = observation(source="yandex-inbox", kmh=12)
        self.assertEqual(self.make(tile, direct)["penalties"], [])
        with self.assertRaises(ValueError):
            self.make(partner)
        self.frame["eyes_sql_sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "unknown_traffic_schema"):
            self.make(direct)
        self.frame["eyes_sql_sha256"] = EYES_SQL_SHA256
        self.assertEqual(self.make(tile, direct), self.make(direct))
        whole = observation(side="whole")
        self.assertEqual(self.make(whole, partner), self.make(partner))
        self.assertEqual(self.make(whole, partner, inbox), self.make(inbox))
        self.assertEqual(self.make(inbox, partner, whole), self.make(inbox))
        rival = observation(source="waze-inbox", kmh=13)
        self.assertEqual(self.make(partner, rival)["penalties"], [])
        self.assertEqual(self.make(rival, partner)["penalties"], [])
        city = observation(source="google-tbilisi", provider_ms=None)
        self.assertEqual(self.make(city, direct)["penalties"], [])
        self.assertEqual(self.make(dict(city, provider_ms=NOW - 100))["penalties"], [])
        closed = self.make(inbox, dict(city, band=5))
        self.assertEqual([c["road"] for c in closed["closures"]], ["ab", "bc"])
        with self.assertRaises(ValueError):
            self.make(dict(partner, scope="private"))

    def test_closures_beat_green_and_preserve_sides(self):
        green = observation(side="whole", band=1, kmh=55)
        closed = observation(side="reverse", source="waze", band=5, provider_ms=None, kmh=None)
        self.assertEqual([c["road"] for c in self.make(green, closed)["closures"]], ["ca"])
        closed.update(side="whole", source="yandex")
        self.assertEqual(len(self.make(green, closed)["closures"]), 3)
        self.assertEqual(self.make(green, closed)["penalties"], [])
        self.frame["fresh_observations"] = [dict(id=KEY, band=5, observed_ms=NOW)]
        self.assertEqual(len(self.make(green)["closures"]), 3)

    def test_older_cache_stamp_future_ties_estimates_and_source_clocks(self):
        for row in (
            observation(usable_ms=NOW - 55800),
            observation(provider_ms=None),
            observation(source="google-tile"),
            observation(kmh=None),
        ):
            self.assertEqual(self.make(row)["penalties"], [])
        self.assertEqual(len(self.make(observation(usable_ms=NOW - 55799))["penalties"]), 2)
        for bad in (
            observation(captured_ms=NOW + 1),
            observation(usable_ms=NOW),
            observation(ratio=float("nan")),
            observation(provider_ms=NOW + 1),
            observation(band=5, usable_ms=NOW - 55800),
            observation(band=5, section=-KEY),
            observation(section=KEY + 15, band=5),
            observation(side="left"),
            observation(side="right"),
        ):
            with self.assertRaises(ValueError):
                self.make(bad)
        self.assertEqual(self.make(observation(kmh=100))["penalties"][0]["penalty_ms"], 0)

    def test_negative_oneway_uses_canonical_forward_and_signed_feed(self):
        self.data["roads"] = self.data["roads"][2:]
        self.manifest["package_sha256"] = sha(self.data)
        self.link.update(one=-1, shape=[C, B, A], forward=[span("ca")], reverse=[])
        self.assertEqual(self.make(observation())["penalties"][0]["road"], "ca")
        self.assertEqual(self.make(observation(side="whole"))["penalties"][0]["road"], "ca")
        with self.assertRaises(ValueError):
            self.make(observation(side="reverse"))
        self.frame["fresh_observations"] = [dict(id=-KEY, band=2, observed_ms=NOW)]
        self.assertEqual(self.make()["penalties"], [])
        self.assertGreater(self.make(demo=True)["penalties"][0]["penalty_ms"], 0)
        self.assertEqual(self.make(observation(kmh=35), demo=True), self.make(observation(kmh=35)))
        self.frame["fresh_observations"][0]["id"] = KEY
        with self.assertRaises(ValueError):
            self.make(demo=True)

    def test_no_identity_fallback(self):
        for key, value in (("layout", "eyes1-0000000000000000"), ("source_sha256", "2" * 64)):
            bad = dict(self.frame, **{key: value})
            with self.assertRaises(ValueError):
                project(file_bytes(self.data), self.manifest, bad)
        for key, value in (("package_sha256", "0" * 64), ("generation", "next")):
            bad = dict(self.manifest, **{key: value})
            with self.assertRaises(ValueError):
                project(file_bytes(self.data), bad, self.frame)
        for change in (
            dict(section=7900000),
            dict(reverse=[]),
            dict(forward=[]),
            dict(shape=[A, C]),
            dict(shape=[C, B, A]),
            dict(one=1),
            dict(one=1, reverse=[]),
            dict(shape=[A, B, A]),
            dict(forward=[span("bc"), span("ab")]),
        ):
            bad = copy.deepcopy(self.manifest)
            bad["sections"][0].update(change)
            with self.assertRaises(ValueError):
                project(file_bytes(self.data), bad, self.frame)
        self.manifest["sections"].append(dict(self.link, section=KEY + 1))
        with self.assertRaises(ValueError):
            self.make()

    def test_contraflow_is_not_an_ordinary_carriageway(self):
        self.data["roads"][0]["lanes"][0].update(kind="contraflow_bus", access=["bus"])
        self.manifest["package_sha256"] = sha(self.data)
        with self.assertRaisesRegex(ValueError, "contraflow"):
            self.make(observation())

    def test_standstill_and_ranked_speed_have_a_bounded_cost(self):
        stopped = self.make(observation(kmh=0))
        self.assertEqual(stopped["closures"], [])
        self.assertGreater(stopped["penalties"][0]["penalty_ms"], 50000)
        self.assertEqual(stopped, self.make(observation(kmh=None, ratio=0)))
        self.assertEqual(stopped, self.make(observation(kmh=2)))
        self.link["rank"] = 5
        self.assertEqual(self.make(observation(kmh=None, ratio=0.5)), self.make(observation(kmh=8)))

    def test_frames_without_a_representable_departure_are_not_published(self):
        self.frame["as_of_ms"] += 200
        self.assertEqual(self.make(observation(usable_ms=NOW - 54900))["penalties"], [])
        with self.assertRaisesRegex(ValueError, "unresolved_closure"):
            self.make(observation(usable_ms=NOW - 54900, band=5))

    def test_overlay_closures_and_restart_require_newer_authority(self):
        self.frame["waze_closures"] = [dict(id=KEY, checked_ms=NOW)]
        previous = self.make(observation(kmh=55, band=1))
        self.assertEqual({c["road"] for c in previous["closures"]}, {"ab", "bc", "ca"})
        self.frame["waze_closures"][0]["checked_ms"] -= 55800
        with self.assertRaisesRegex(ValueError, "unresolved_closure"):
            self.make()
        updated = dict(self.frame, as_of_ms=NOW + 500, waze_closures=[])

        def publish(release=None):
            return project(
                file_bytes(self.data), self.manifest, updated, previous=previous, reopen=release
            )

        with self.assertRaisesRegex(ValueError, "unresolved_closure"):
            publish()
        release = dict(
            version=1,
            previous_sha256=hashlib.sha256(encode(previous)).hexdigest(),
            reopened=[dict(road=n, observed_ms=NOW + 100) for n in ("ab", "bc", "ca")],
        )
        self.assertEqual(publish(release)["reopened"], release["reopened"])
        for bad in [
            dict(release, previous_sha256="1" * 64),
            dict(release, reopened=release["reopened"][1:]),
        ]:
            with self.assertRaises(ValueError):
                publish(bad)
        release["reopened"][0]["observed_ms"] = NOW
        with self.assertRaises(ValueError):
            publish(release)

    def test_executable_example(self):
        d, manifest, frame = example()
        result = project(file_bytes(d), manifest, frame)
        self.assertEqual(len(result["penalties"]), 2)
        self.assertEqual(result["penalties"][-1]["to"], 124514 / 249029)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--example"] and len(sys.argv) == 3:
        write_example(Path(sys.argv[2]))
    else:
        unittest.main()
