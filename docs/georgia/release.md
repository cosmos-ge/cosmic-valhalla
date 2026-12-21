# From a surveyed intersection to an offline routing package

The Georgia engine routes over a directed survey graph. Its local data includes a road shape, allowed lanes, lane changes, signs, explicit movements, access rules and a validity interval. Missing connections stay missing. A tile directory by itself cannot answer a Georgia lane request.

## Build and bind

Use the [Valhalla build prerequisites](../../README.md) and initialize the pinned submodules. A full build provides the native validator. The smaller [standalone build](README.md) can open the finished package without Valhalla tiles.

```sh
git submodule update --init --recursive
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DENABLE_TOOLS=ON -DENABLE_DATA_TOOLS=ON
cmake --build build --target valhalla_georgia valhalla_georgia_edges valhalla_build_tiles valhalla_ways_to_edges -j2
python3 scripts/georgia_pack.py --engine build/valhalla_georgia \
  --tiles /maps/release/valhalla.json /maps/release/survey.json /maps/release/packed
```

For a reproducible base archive, run `build/valhalla_build_extract -c valhalla.json --source-date-epoch "$EPOCH"` with the source timestamp in whole Unix seconds. This sorts unique tiles and normalizes member names, ownership, permissions and timestamps, including the traffic skeleton when requested. Identical input tiles and settings are required. Compare the archive digest and each edge mapping before reusing any binding. The flag leaves the source files untouched.

* The input is a [v1 survey](v1.schema.json) of kind `survey`, without a `tiles` field. Use one immutable local extract and the same tile configuration for the map matcher and publication. Tile paths resolve relative to the directory containing the configuration during packing. The CLI rejects remote tile URLs. Do not modify the tile store in place.
* Use the exact directed GraphId, OSM way and shape of every road including closed roads. Match endpoints at the correct level. Resolve ambiguous matches in the editor. A directed edge may occur only once. Turns must follow native node adjacency or an explicit level transition. Map each road and each permitted movement manually. Native tagging can veto the survey and cannot grant a lane that the survey omitted.
* The first read discovers all referenced tile and endpoint stamps. Each row is `[tile_base, dataset_id, build_id, tile_checksum]`. The second read verifies the same tiles and the original survey kind. An invalid build fails before publishing the directory. The two outputs are `lanes.json` and `manifest.json`. A new release needs a new directory and generation.
* Keep test data marked `synthetic`. Both packing and loading synthetic data require explicit opt-in. The four small maps in this repo are deliberately unbound. For a bound example run `test/georgia/rebuild.py` as described in [verification](verification.md).

The validator checks direction, geometry at 10⁻⁶ degrees, access, simple turn restrictions, physical limits and endpoint barriers. It refuses unsupported complex or conditional native restrictions on traversable roads. A native trail grade cannot be understated. Native steps, bicycle dismounts, wheelchair limits and moped surface restrictions need compatible facts. A private gate, border control, ladder, construction link, ferry, toll or transit connector cannot become an ordinary free road by renaming it. An error such as `tile_mismatch` stops the build. Review the source or keep the affected road closed. Never grant broader access to get a package through.

## Trust and offline use

Publish the exact byte length, generation and SHA-256 of `lanes.json` in the app's authenticated release manifest. The adjacent digest file alone gives no release authority. Verify the downloaded bytes before activation, enforce an authorized generation and expiry, and switch packages atomically. Keep the previous generation only for rollback while it remains valid and approved. Re-match incoming positions on the selected generation. Never apply a closure, GraphId or lane observation from a different generation.

```sh
build-georgia/valhalla_georgia --generation "$GENERATION" \
  --package-sha256 "$APPROVED_SHA256" --check /maps/release/packed/lanes.json
build-georgia/valhalla_georgia --generation "$GENERATION" \
  --package-sha256 "$APPROVED_SHA256" /maps/release/packed/lanes.json < requests.ndjson
```

The CLI reads one request per line. `--prepare` prepares the exact policy whenever it changes. `--prepare-once` prepares the first valid request and keeps that index. `--stats` writes aggregate search counters and elapsed query nanoseconds on stderr for successful calls. It returns one JSON result or `{"error":"…"}` per line. An invalid package exits before serving requests. CLI digest checks require OpenSSL Crypto. The library accepts the host's byte verifier through [Settings](../../valhalla/georgia/router.h) or the [C API](../../valhalla/georgia/offline.h).

1. Call `valhalla_georgia_open` with the trusted generation, `allow_synthetic = 0` and a verifier that checks the offered bytes against the approved digest. A failed check returns a null handle and an error code.
2. Optionally prepare the common policy off the request thread with `valhalla_georgia_prepare`. Keep the vehicle, grants and accessibility settings fixed. For changing snapshots, prepare a base policy without closures or delays. The solver can use that index for lower bounds and verifies each chosen traversal against the current snapshot. An index prepared with closures or delays can only serve that exact policy. A different policy can still use ordinary search. Preparing a new index is explicit. A failed preparation cannot publish a partial index.
3. Fork one worker per concurrent caller. Workers share immutable data and maintain independent frontiers. Pass grants from an authenticated host policy, never from client JSON. Supply a cancellation callback for work that can be superseded. Copy the returned bytes before the next call or close. Release every handle.
4. On a new fix submit the same destination, remaining stops, current departure time, reliable heading and any observed lane with `reroute: true`. Drop stale replies in the host. Refresh the closure snapshot whenever possible. While disconnected, show the effective data age. The engine has no way to learn a new closure out of radio range.

The `tile_binding` response is `native` for an actor that checked the local tiles, `package` for a verified graph carrying both a tile manifest and complete edge bindings, and `unbound` for standalone fixtures without that evidence. A signed synthetic package remains synthetic. The offline engine has no access to the original tile store.

For a [traffic replay](traffic.md), open a separate worker with the approved lane, extract and layout pins. Reconcile the previous closure set before installing a snapshot, including after restart. The traffic reader and the ordinary route request parser have different trust boundaries.

## Failure policy and bounds

| Response | Host action |
| --- | --- |
| `lane_required` | Obtain a lane observation or a new fix. Never infer a lane from a road closure. |
| `ambiguous_location`, `unsnappable` | Improve the fix, level or heading and request again. Suppress stale manoeuvres. |
| `outside_georgia`, `outside_coverage` | Stop navigation on this dataset. |
| `no_route` | Show no legal path. Keep vehicle restrictions, payment and ferry exclusions intact. |
| `package_unverified`, `package_mismatch`, `missing_tiles`, `unbound_road`, `tile_mismatch`, `generation_mismatch`, `stale_survey` | Reject the affected data and request a verified release. |
| `deadline_exceeded`, `cancelled`, `search_limit`, `route_limit` | Discard incomplete work. These results give no proof of reachability. |
| `index_limit` | Skip optional preparation and use the checked ordinary solver. |
| `invalid_request`, `invalid_survey`, `survey_limit`, `invalid_plan` | Check inputs, generation and format. Investigate internal inconsistencies before serving more routes. |

The v1 reader caps input at 256 MiB, 250,000 directed roads, 1,000,000 lanes, 2,000,000 shape points and 3,000,000 movements. Each road has at most 12 lanes, each lane at most 32 outgoing movements. Up to 64 coverage and 64 exclusion rings share a budget of 16,384 vertices. A query allows 64 KiB and 1–5,000 ms, default 2,000 ms. Each response allows at most 15,000 route steps, 100,000 output vertices and 16 MiB of data. The router checks the deadline and cancellation throughout search. The number of settled labels is diagnostic.

The request has 256 MiB of temporary search storage for forward labels, appointment bounds, scheduled approaches and their queues. The CLI reports its peak allocation in bytes as `scratch` with `--stats`. A completed pass releases space for the next pass. Process memory also includes the graph, worker caches, other temporary data and the response. Load and preparation are separate operations. Preparation caps the index at 6 million arcs and 4,096 incoming or outgoing arcs at a lane. Include both directions of the packed residual graph, cached timing, shared landmarks and each worker's own labels in memory measurements. These are refusal bounds. Size district packages from measured device memory and startup time.

## Country geometry

[OpenStreetMap contributors](https://www.openstreetmap.org/copyright) supply the boundary data under [ODbL 1.0](https://opendatacommons.org/licenses/odbl/1-0/). The generated [coordinate data](../../src/georgia/georgia.inc) comes from [relation 28699](https://www.openstreetmap.org/relation/28699), version 542, in the [Geofabrik Georgia extract](https://download.geofabrik.de/europe/georgia.html) `georgia-261213.osm.pbf` dated 2026-12-13 21:20:59 UTC, sequence 4620. Keep attribution and data licensing with derived releases. The software license is separate.

```sh
echo '800af74e47c1b973d9b292c950f4fd3b475be6790d1cd3d4cefaf602efcd13f5  georgia-261213.osm.pbf' | sha256sum -c -
python3 scripts/georgia_boundary.py georgia-261213.osm.pbf /tmp/georgia.inc
cmp /tmp/georgia.inc src/georgia/georgia.inc
```

The country boundary limits routing to the mapped country. It cannot certify legal borders, occupation lines, protected areas or whether a mountain path is open today. Add separately reviewed exclusion polygons before publication. Validate every route segment and the link from each fix to its snap against these limits. Adjacent coverage polygons can meet at a shared seam.

## Replacing an existing Valhalla graph

**Preserve the exact deployed archive.** Two builds with the old engine and identical inputs produced different numeric IDs in the [regional comparison](verification.md#regional-edge-identity). Recover old way IDs and directed shapes from the deployed bytes. A rebuild can silently attach a closure to another road.

Use the original survey source without package stamps. Get `NEXT_TILE_SHA256` from the approved new graph manifest. The local config must point to that uncompressed tile archive through `mjolnir.tile_extract`. Run this with Python 3.11 or later.

```sh
python3 scripts/georgia_bind.py --tools build --tiles /maps/next/valhalla.json \
  --archive-sha256 "$NEXT_TILE_SHA256" --generation "$NEXT_GENERATION" \
  /maps/current/survey.json /maps/next/review
```

The scan covers all travel modes. It matches the OSM way and every ordered vertex in integer microdegrees. An existing `edge_id` is used only in the review diff. A new survey may omit that number. Use `--allow-synthetic` for test data.

* `blocked` exits 1. Inspect `review.json` for missing, ambiguous, unbound or overprecise shapes and expired field data. No draft is written. Corrupt or incomplete scans, a changed archive or a native veto abort without publishing the directory.
* `needs_review` gives `survey.json` and `review.json`. Only the generation and numeric IDs change. The tool checks a temporary package against the native graph in two passes. The recorded package digest is for comparison during review. It confers no authority to publish.
* Have a second mapper check direction, levels, signs, limits, dates, lane rights and every permitted movement. A matching shape cannot establish any of them. Resolve splits, changed vertices and new roads in the editor. Run `georgia_pack.py` on the reviewed source and approve the resulting package separately.

Regenerate closure and delay snapshots from the correct source records. Reject a stale closure or position before looking up the number in the new graph. Stage the graph, survey and policy as one release. Roll back the whole set together.

## Before changing the live router

Require surveyed junction and sign reviews by a second mapper, a verified permission policy, a release-specific closure feed and measured coverage by mode and junction. Test in shadow mode on a pinned release. Examine every prohibited movement, missed sign, impossible weave and wrong-level snap. Replay interrupted downloads, obsolete generations, missed turns and long trips with airplane mode enabled on actual target devices. Measure peak memory, cold load, first route, moving-origin tails and instruction timing. Verify the consuming app, the direct router rollback and the backend's generation and occupation checks before enabling traffic. This change makes no production selection.
