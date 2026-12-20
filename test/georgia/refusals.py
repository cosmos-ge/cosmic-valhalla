"""Survey, access and time-window refusals at the offline boundary."""

import copy
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from common import HERE, MONDAY, TRUCK, Engine, at, lane, request, road, survey, turn

V = json.loads((HERE / "fixtures/vake.json").read_bytes())
A, B, C, D = [[44.78 + i / 1000, 41.75] for i in range(4)]


class Refusals(unittest.TestCase):
    def setUp(self):
        folder = self.enterContext(tempfile.TemporaryDirectory())
        self.file = Path(folder) / "survey.json"

    def refuse(self, doc, error="invalid_survey", options=("--allow-synthetic",)):
        self.file.write_bytes(doc if isinstance(doc, bytes) else json.dumps(doc).encode())
        child = subprocess.run([EXE, *options, self.file], capture_output=True, input=b"", timeout=10)
        self.assertEqual(
            (child.returncode, child.stdout, child.stderr.strip()), (1, b"", error.encode())
        )

    def compare(self, doc, mode, origin, dest, accept, **kw):
        self.file.write_text(json.dumps(doc))
        with Engine(EXE, self.file, "--two-wheels", "--taxi-through") as e:
            reply = e(request(doc, mode, origin, dest, **kw))
        if accept:
            self.assertIn("steps", reply)
        else:
            self.assertEqual(reply, {"error": "no_route"})

    def test_incomplete_or_inconsistent_survey(self):
        self.refuse(V, "synthetic_disabled", ())
        self.refuse(dict(V, kind="survey"), "generation_mismatch", ())
        self.refuse(dict(V, kind="survey"), "package_unverified", ("--generation", V["generation"]))
        for tiles in [[], [[1, 2, 3]], [[1, 2, 3, 4]] * 2, [[0, 0, 0, 1 << 48]], [[1 << 25, 2, 3, 4]]]:
            self.refuse(dict(V, tiles=tiles))
        self.refuse(V, "generation_mismatch", ("--allow-synthetic", "--generation", "old"))
        for data in [
            b"",
            b"[",
            b"[1]",
            b"\0",
            b'{"version":1,' + json.dumps(V).encode()[1:],
            b"\xff\xfe",
            b'{"roads":null}',
            b"[" * 65536 + b"]" * 65536,
        ]:
            self.refuse(data)
        for invalid in [
            dict(version=2),
            dict(kind="demo"),
            dict(country="AZ"),
            dict(flags=[]),
            dict(roads=[]),
            dict(valid_from=V["valid_until"]),
            dict(coverage=[]),
            dict(coverage=[[A, B, C]]),
            dict(roads=V["roads"] + [V["roads"][0]]),
        ]:
            with self.subTest(keys=list(invalid)):
                self.refuse({**V, **invalid})
        for invalid in [
            dict(shape=[V["roads"][0]["shape"][0]] * 2),
            dict(speed_kph=-1),
            dict(charge="unpaid"),
            dict(lanes=[]),
            dict(edge_id=2),
            dict(id=""),
            dict(type="trail"),
            dict(closed=[None]),
            dict(flags=["lit", "lit"]),
            dict(level=1.5),
            dict(lane_edges_cm=[]),
            dict(lane_edges_cm=[0]),
            dict(lane_edges_cm=[0, 0]),
            dict(lane_edges_cm=[350, 0]),
            dict(lane_edges_cm=[0, 350, 700]),
            dict(lane_edges_cm=[-4001, 0]),
            dict(lane_edges_cm=[0, 4001]),
            dict(lane_edges_cm=[0, 1.5]),
            dict(name={"ka": "missing-English"}),
            dict(closed=[{"modes": []}]),
        ]:
            d = copy.deepcopy(V)
            d["roads"][0].update(invalid)
            self.refuse(d)
        for invalid in [
            dict(change_right=[[0.3, 0.8], [0.5, 1]]),
            dict(change_left=[[0, 1]]),
            dict(access=["taxi", "taxi"]),
            dict(arrows=["left"]),
            dict(kind="bus"),
            dict(to=[turn("missing")]),
            dict(to=[turn("avenue", lane=4)]),
            dict(to=[turn("loop")]),
            dict(to=[turn("avenue"), turn("avenue")]),
            dict(to=[turn("avenue", access=["hiking"])]),
            dict(closed=[dict(days=[1], from_minute=55, to_minute=55, modes=["taxi"])]),
        ]:
            d = copy.deepcopy(V)
            d["roads"][0]["lanes"][0].update(invalid)
            self.refuse(d)
        d = copy.deepcopy(V)
        d["roads"][1]["lanes"][2]["to"][0]["sign"]["bearing"] = 360
        self.refuse(d)

    def test_turn_and_sign_must_match_the_surveyed_exit(self):
        for altered in [
            "left",
            "through",
            "uturn",
            "enter_roundabout",
            "exit_roundabout",
            "stay_roundabout",
        ]:
            d = copy.deepcopy(V)
            channel = d["roads"][1]["lanes"][2]
            channel["arrows"] = [altered]
            channel["to"][0]["turn"] = altered
            self.refuse(d)
        d = copy.deepcopy(V)
        d["roads"][1]["lanes"][2]["to"][0]["sign"]["bearing"] = 355
        self.refuse(d)

    def test_joined_districts_share_the_exact_survey_seam_only(self):
        d = survey([road("road", [A, D], [lane(["auto"])])])

        def box(left, right):
            return [[left, 41.749], [right, 41.749], [right, 41.751], [left, 41.751]]

        first = box(44.779, 44.781)
        for reverse in (True, False):
            last = box(44.781, 44.785)
            self.compare(
                dict(d, coverage=[first, last[::-1] if reverse else last]),
                "auto",
                at("road"),
                at("road", 1),
                True,
            )
        self.refuse(dict(d, coverage=[first, box(44.781001, 44.785)]), "outside_coverage")
        self.refuse(dict(d, coverage=[first, first[::-1]]))

    def test_country_district_and_exclusion_intersections(self):
        self.refuse(
            survey([road("outside", [[45.81, 41.14], [45.82, 41.14]], [lane(["auto"])])]),
            "outside_georgia",
        )
        d = survey([road("one", [A, D], [lane(["auto"])])])
        crossing = [[44.781, 41.7499], [44.782, 41.7499], [44.782, 41.7501], [44.781, 41.7501]]
        self.refuse(dict(d, exclusions=[crossing]), "outside_coverage")
        self.refuse(dict(d, exclusions=[[B, crossing[2], crossing[3]]]), "outside_coverage")
        concave = [
            [44.779, 41.749],
            [44.784, 41.749],
            [44.784, 41.751],
            [44.782, 41.751],
            [44.782, 41.7495],
            [44.781, 41.7495],
            [44.781, 41.751],
            [44.779, 41.751],
        ]
        self.refuse(dict(d, coverage=[concave]), "outside_coverage")
        self.refuse(dict(d, coverage=[[crossing[i] for i in [0, 2, 1, 3]]]))

    def test_time_policy_applies_at_traversal_including_midnight(self):
        for kind in ["lane", "movement", "section"]:
            mode = "taxi"
            closed = dict(modes=[mode], days=[1], from_minute=22 * 60, to_minute=5 * 60)
            movement = turn("two")
            first = lane([mode], movement)
            section = road("one", [A, B], [first])
            {"lane": first, "section": section, "movement": movement}[kind]["closed"] = [closed]
            d = survey([section, road("two", [B, C], [lane([mode])])])
            self.file.write_text(json.dumps(d))
            with Engine(EXE, self.file) as engine:
                for seconds, opened in [
                    (0, True),
                    (14 * 3600 - 5, False),
                    (14 * 3600, False),
                    (17 * 3600, False),
                    (21 * 3600, True),
                    (23 * 3600, True),
                    (38 * 3600, True),
                ] * 2:
                    answer = engine(
                        request(d, mode, at("one"), at("two", 1), departure=MONDAY + seconds)
                    )
                    self.assertEqual("steps" in answer, opened, (kind, seconds, answer))

    def test_turn_ban_can_require_a_later_prefix_to_the_same_lane(self):
        ban = [dict(modes=["auto"], days=[1], from_minute=480, to_minute=481)]
        d = survey(
            [
                road("from", [A, B], [lane(["auto"], turn("fast"), turn("slow", delay_s=60))]),
                road("fast", [B, C], [lane(["auto"], turn("to"))]),
                road("slow", [B, C], [lane(["auto"], turn("to"))]),
                road("to", [C, D], [lane(["auto"], closed=ban)]),
            ]
        )
        self.file.write_text(json.dumps(d))
        with Engine(EXE, self.file) as engine:
            for now, expected in [(MONDAY, "slow"), (MONDAY + 61, "fast"), (MONDAY, "slow")]:
                reply = engine(request(d, "auto", at("from"), at("to", 1), departure=now))
                self.assertEqual(reply["steps"][1]["road"], expected)

    def test_no_permission_leaks_from_a_permitted_mode(self):
        for kind in ["paid", "unknown", "ferry", "rail_ferry", "toll_booth", "closed", "ford"]:
            motor = ["bus", "taxi", "auto", "truck", "moped", "motorcycle"]
            if kind in ("unknown", "paid"):
                kw = dict(charge=kind)
            elif kind in ("ferry", "rail_ferry"):
                kw = dict(type=kind)
            else:
                kw = dict(flags=[kind])
            d = survey([road("one", [A, B], [lane(motor)], **kw)])
            self.compare(d, "taxi", at("one", 0.3), at("one", 0.4), False, reroute=True)
        d = survey([road("one", [A, B], [lane(["auto", "moped", "motorcycle"])], type="motorway")])
        self.compare(d, "moped", at("one"), at("one", 1), False)
        self.compare(d, "motorcycle", at("one"), at("one", 1), True)
        d = survey([road("one", [A, B], [lane(["bus", "taxi", "moped"], kind="bus")])])
        self.compare(d, "motorcycle", at("one"), at("one", 1), False)
        self.compare(d, "moped", at("one"), at("one", 1), True)

    def test_every_truck_dimension_holds_at_its_limit(self):
        for key in TRUCK:
            d = survey([road("one", [A, B], [lane(["truck"])], limits={key: TRUCK[key]})])
            self.compare(d, "truck", at("one"), at("one", 1), True)
            extra = 1 + TRUCK[key] if key != "hazmat" else True
            self.compare(d, "truck", at("one"), at("one", 1), False, truck={**TRUCK, key: extra})

    def test_depth_size_duplicates_and_no_downgrade(self):
        self.file.write_text(json.dumps(V))
        with Engine(EXE, self.file) as engine:
            good = request(V, "auto", at("avenue"), at("park", 1))
            for bad in [
                "[" * 15000 + "]" * 15000,
                "x" * 70000,
                json.dumps(good) + "\0",
                json.dumps(good).replace('"auto"', '"auto","mode":"bus"'),
                {**good, "locations": [None, None]},
                {**good, "locations": [at("avenue", 0, 13), at("park")]},
                {**good, "blocked": [None]},
                {**good, "blocked": [{"road": "park"}] * 2},
                {**good, "delays": [{"road": "park", "seconds": -20}]},
                {**good, "budget_ms": 0},
                {**good, "truck": TRUCK},
            ]:
                self.assertEqual(engine(bad), {"error": "invalid_request"})
                self.assertIn("steps", engine(good))


if __name__ == "__main__":
    EXE = Path(sys.argv.pop(1)).resolve()
    unittest.main()
