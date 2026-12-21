"""Optional cross-repository check. Load only the pinned schema into memory and insert invented rows."""

import hashlib
import sqlite3
import sys
from pathlib import Path

from traffic import NOW, file_bytes
from traffic_inputs import EYES_SQL_SHA256, KEY, district, observation, project

SCHEMA = {
    "eyes-alternates.sql": "feb7178a36f37c1268b58282697ee091f302b86abb42e5f4570847e1ac22eab4",
    "eyes.sql": "1c216e3a8337d6361e63498a446a54959a88717e08a18cdd80656cb661db4f08",
}


def check(folder):
    db = sqlite3.connect(":memory:")
    db.row_factory = sqlite3.Row
    clock = [NOW]
    db.create_function("unixepoch", 1, lambda unit: clock[0] / 1000 if unit == "subsec" else None)
    current = False
    for name, expected in SCHEMA.items():
        source = (folder / name).read_bytes()
        digest = hashlib.sha256(source).hexdigest()
        if name == "eyes.sql" and digest == EYES_SQL_SHA256:
            current = True
        elif digest != expected:
            raise ValueError("Review collector schema drift before replay")
        db.executescript(source.decode("utf8"))
    data, manifest, frame = district()
    db.execute("INSERT INTO layout VALUES(1,?)", (manifest["layout"],))
    db.execute(
        "INSERT INTO eyes(slot,key,region,sections,highway_sections) VALUES(1,'demo','fixture',1,0)"
    )
    db.execute("CREATE TEMP TABLE district(section INTEGER PRIMARY KEY)")
    db.execute("INSERT INTO district VALUES(?)", (KEY,))

    def add(scope, r):
        db.execute(
            "INSERT INTO network_traffic VALUES(:scope,:source,:section,:side,:band,:captured_ms,"
            ":provider_ms,:usable_ms,:changed_ms,:ratio,:kmh)",
            dict(r, scope=scope, changed_ms=NOW),
        )

    def rows(sql, args=()):
        return [dict(r) for r in db.execute(sql, args)]

    # Only reviewed feed classes leave the collector. Omit the scope itself.
    provider = "source"
    if current:
        frame["eyes_sql_sha256"] = EYES_SQL_SHA256
        provider = """CASE scope
          WHEN 'yandex/inbox:Network' THEN CASE WHEN source='yandex' THEN 'yandex-inbox' END
          WHEN 'waze/inbox:Network' THEN CASE WHEN source='waze' THEN 'waze-inbox' END
          WHEN 'waze/partner:Network' THEN CASE WHEN source='waze' THEN 'waze-partner' END
          ELSE CASE WHEN source NOT IN ('yandex-inbox','waze-inbox','waze-partner') THEN source END
          END AS source"""

    def snapshot():
        raw = dict(
            frame,
            layout=db.execute("SELECT version FROM layout WHERE singleton=1").fetchone()[0],
            as_of_ms=clock[0],
            network_traffic=rows(
                f"SELECT {provider},section,side,band,captured_ms,provider_ms,usable_ms,ratio,kmh "
                "FROM network_traffic JOIN district USING(section)"
            ),
            fresh_observations=rows(
                "SELECT id,band,observed_ms FROM fresh_observations JOIN district ON abs(id)=section"
            ),
            waze_closures=rows(
                "SELECT id,checked_ms FROM recent_waze_closures JOIN district ON abs(id)=section"
            ),
        )
        return project(file_bytes(data), manifest, raw)

    add("other-district", observation(KEY + 10, band=5))
    add("main", observation(side="whole", kmh=40, band=1))
    add("warning", observation(side="reverse", source="waze", kmh=None, band=5))
    assert rows("SELECT source,band FROM network_selected WHERE section=?", (KEY,)) == [
        dict(source="google", band=1)
    ]
    assert snapshot()["closures"] == [dict(road="ca", observed_ms=NOW - 350)]
    db.execute("DELETE FROM network_traffic WHERE section=?", (KEY,))
    if current:

        def winner(source):
            chosen = rows("SELECT source FROM network_selected WHERE section=?", (KEY,))
            assert chosen == [dict(source=source)]

        add("tile", observation(source="google-tile", side="whole"))
        add("direct", observation(source="waze", kmh=30))
        winner("waze")
        assert len(snapshot()["penalties"]) == 2
        add("tbilisi/priority:Network", observation(source="google-tbilisi", provider_ms=None))
        winner("google-tbilisi")
        assert not snapshot()["penalties"]
        add("main", observation(side="whole", source="google"))
        winner("google")
        assert not snapshot()["penalties"]
        add("waze/partner:Network", observation(source="waze", kmh=6))
        winner("waze")
        partner = snapshot()["penalties"]
        assert len(partner) == 2
        add("waze/inbox:Network", observation(source="waze", kmh=8, usable_ms=NOW - 300))
        assert rows("SELECT scope FROM network_selected WHERE section=?", (KEY,)) == [
            dict(scope="waze/inbox:Network")
        ]
        inbox = snapshot()["penalties"]
        assert 0 < inbox[0]["penalty_ms"] < partner[0]["penalty_ms"]
        add("yandex/inbox:Network", observation(source="yandex", kmh=12))
        winner("yandex")
        assert 0 < snapshot()["penalties"][0]["penalty_ms"] < inbox[0]["penalty_ms"]
        add("warning", observation(side="whole", source="waze", band=5, kmh=None))
        winner("yandex")
        assert len(snapshot()["closures"]) == 3
        db.execute("DELETE FROM network_traffic WHERE section=?", (KEY,))
    add("a", observation(source="google", kmh=7))
    add("b", observation(source="mapbox", kmh=20, side="reverse"))
    assert {r["road"] for r in snapshot()["penalties"]} == {"ab", "bc", "ca"}
    db.execute("INSERT INTO observations VALUES(?,1,5,?)", (KEY, NOW))
    assert len(snapshot()["closures"]) == 3
    db.execute("DELETE FROM observations")
    db.execute("INSERT INTO waze_alerts VALUES(1,?,'[]','[]')", (NOW,))
    assert not snapshot()["closures"]
    db.execute("INSERT INTO waze_closures VALUES(?,1)", (KEY,))
    assert len(snapshot()["closures"]) == 3
    clock[0] = NOW + 55000
    assert len(snapshot()["closures"]) == 3
    clock[0] = NOW + 55799
    assert rows("SELECT id FROM recent_waze_closures") == [dict(id=KEY)]
    # The SQL entry is still visible but no whole-second departure fits in the last millisecond.
    try:
        snapshot()
    except ValueError as e:
        assert str(e) == "unresolved_closure"
    else:
        raise AssertionError("unusable snapshot accepted")
    clock[0] += 1
    assert not rows("SELECT id FROM recent_waze_closures")
    assert not snapshot()["penalties"]
    db.close()
    print("Replayed", "priority feeds" if current else "archived order")
    print(
        f"SQLite {sqlite3.sqlite_version}, both pinned schemas, directional flow, masked and overlay closures, TTL boundary passed"
    )


if __name__ == "__main__":
    check(Path(sys.argv[1]))
