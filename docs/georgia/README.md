# Lane routing in Georgia

The opt-in Georgia router searches the directed lanes in a versioned survey. It can plan a trip, give Georgian or English instructions and recalculate from a new fix without a network connection. A lane that looks close on a map is useful only if the driver can reach it before the turn.

The four maps here are synthetic. Use them to test decisions. They give no authority to drive on the named streets. Production needs independently checked surveys, permits, local signs, exclusion boundaries, device evidence and field trips. The ordinary Valhalla actor and live routing configuration stay in place.

See the [Vake approach sweep and offline replays](results.md#lane-decisions-and-reroutes) for worked examples. The [latency tables](results.md) separate new destinations from repeat requests to the same goal. [Replay a queue and a masked closure](traffic.md) to see when an eligible taxi can still detour.

## Try the same turn as a driver and as an eligible taxi

Use CMake 3.18 or later, a C++20 compiler and RapidJSON. The standalone tests also use a C compiler and Python 3.11 or later. The CLI needs OpenSSL Crypto for the optional digest check.

```sh
git submodule update --init third_party/rapidjson
cmake -S src/georgia -B build-georgia -DCMAKE_BUILD_TYPE=Release
cmake --build build-georgia -j2
ctest --test-dir build-georgia --no-tests=error --output-on-failure

build-georgia/valhalla_georgia --allow-synthetic --taxi-through test/georgia/fixtures/vake.json <<'END'
{"version":1,"generation":"vake-fixture-v1","departure":1767585600,"mode":"auto","locations":[{"road":"avenue","along":0},{"road":"park","along":1}]}
{"version":1,"generation":"vake-fixture-v1","departure":1767585600,"mode":"taxi","locations":[{"road":"avenue","along":0},{"road":"park","along":1}]}
{"version":1,"generation":"vake-fixture-v1","departure":1767585600,"mode":"taxi","reroute":true,"locations":[{"road":"avenue","along":0.92,"lane":2},{"road":"park","along":1}]}
END
```

The car takes the loop. The taxi can enter lane 3 and take the signed right turn. In the third request the taxi has missed the dashed line and must take the loop. Omit `lane` from that fix and the engine asks for lane information if no instruction works for all plausible lanes.

To inspect all 7,200 Vake decisions, generate a local page from the same executable. Open `build-georgia/vake.html` offline. Try 57% and 58% with an eligible taxi in lane 2. Close the turn, switch to a car or remove the lane observation. The page replays recorded results from both searches after checking they agree. The timing chart reads the committed benchmark results.

```sh
python3 -B test/georgia/replay_vake.py build-georgia/valhalla_georgia > build-georgia/vake.html
```

| Synthetic map | Cases to check in the field before launch |
| --- | --- |
| [Vake](../../test/georgia/fixtures/vake.json) | Bus-only contraflow, right turn from a bus lane, late weave, two levels at one fix, bilingual signs |
| [Saburtalo](../../test/georgia/fixtures/saburtalo.json) | Protected cycle route, delivery vehicle restrictions, truck clearances and hours, delays and closures |
| [Old Tbilisi](../../test/georgia/fixtures/old-tbilisi.json) | Steps and step-free paths, crossings, dismounts, prohibited boats and paid passages |
| [Mountains](../../test/georgia/fixtures/mountains.json) | Climb, descent, seasonal trail, difficulty, exposure, ford and climbing exclusions |

## Record a survey

[Version 1 JSON Schema](v1.schema.json) covers the file and request shapes. The native validator also checks geometry, connectivity, masks, intervals, graph identity and duplicates. Run `python3 -B test/georgia/contract.py` with `jsonschema==4.25.1` and `valhalla_georgia --allow-synthetic --check FILE` for synthetic inputs. Keep synthetic releases separate from any real catalogue.

1. Give a release an immutable `generation`, `country` of `GE`, `kind` and validity interval. Use integer Unix seconds for `valid_from` and `valid_until`. The entire journey must finish before expiry. Supply coverage polygons and any exclusion polygons. Keep reviewed data sources, survey dates, operator sign-off and a field-photo reference in the release record. Avoid collecting personal tracks.
2. Record one directed road per base edge. Set `edge_id` to the generation-specific Valhalla GraphId and `way_id` to its way. Use a stable local `id` for links and closures. Supply the exact directed shape as longitude, latitude pairs at six decimal places. Reversing a way requires a separate road. Use `level` and `end_level` to connect ramps. Roads meet at a common endpoint and level. A geometric crossing creates no connection.
3. Number lanes from **1 on the left, looking in the direction of travel**. Record lane kind and allowed modes explicitly. Where measured, supply `lane_edges_cm` with one more entry than the number of lanes. These are increasing distances to the right of the directed shape in centimetres, in the range −4,000 to 4,000. For a centred three-lane road of equal 3.5 m lanes use `[-525,-175,175,525]`. A shared axis can have positive offsets on each separately directed carriageway. Split the record wherever these measurements change. A lane can be adjacent without being reachable. A change from lane 1 to lane 2 needs `change_right` on lane 1. Survey the return movement separately. Record disjoint intervals as fractions of the directed road. Omission prohibits that change.
4. Give each lane a complete `to` list, including straight continuations, and the exact set of `arrows`. Each movement names a road and its entry lane. Optional movement access can narrow the intersection of the two lane masks. A missing link stays closed. Split the road at changes in access, lane topology or survey confidence. Keep unsurveyed gaps out of the release.
5. Record turn rotation clockwise from the incoming direction. Zero is straight ahead, 90 is right and 270 is left. Sign bearing is a compass bearing toward the exit. Use `ka` and `en` for each surveyed sign. The validator compares the turn type with both geometry and rotation and rejects deviations over 45° between measured and mapped angles. Omitted rotation uses the mapped bearings.
6. Record `charge` explicitly. Only `free` is usable. Toll booths, ferries, rail ferries, closed ways, fords and via ferrata stay excluded even for a zero-length segment, a stop or a reroute. Add applicable height, width, length, total mass, axle load and hazmat limits, trail difficulty and elevation, crossing and surface facts. Treat missing safety information as a survey issue before publication.
7. For scheduled prohibitions put `closed` on a road, lane or movement. Each entry declares modes and either a set of months (1–12) or ISO weekdays (Monday is 1) with local minute intervals. The end is exclusive. A window spanning midnight belongs to its starting weekday. The clock uses UTC+04 for this release. Rules apply during traversal, including time spent approaching a junction.

The release owner must check current rules and signs. [Tbilisi taxi permit rules](https://www.matsne.gov.ge/ka/document/view/5806749), the [two-wheeler resolution](https://www.matsne.gov.ge/ka/document/view/6249458) and [vehicle movement restrictions](https://www.matsne.gov.ge/ka/document/view/6048425) motivate separate permission checks and calendars. These texts do not establish eligibility on any synthetic link. The host must distinguish eligibility for through travel from a right to stop. This engine offers no parking, pick-up or stopping entitlement.

## Query and guidance

Supply `version` 1, exact `generation`, `mode`, `departure` in integer Unix seconds and two to five `locations`. An optional `arrive_by` gives the latest acceptable arrival instant in integer Unix seconds. Time spent on the route, including signal delays, counts toward this deadline. Lane-change preference penalties do not advance the clock. A stop preserves the arriving lane. For multiple stops, the search compares complete trips across the available pickup lanes. A later stop cannot justify driving around an earlier closure. `language` defaults to `ka`. Set `language` to `en` to change the instruction text. A recalculation takes a fresh departure time, the current fix and remaining stops, `reroute: true` and the complete current closure and delay snapshot.

* Use `road` and `along` in [0,1] for a matched location. Alternatively send `lon`, `lat`, optional `accuracy` in metres, `level` and a bearing with `heading_accuracy` in degrees. The snap radius is at most 45 m. Use both heading fields or neither. Bearings within the reported heading error tie. Heading error over 25° disables the heading filter. Expect `ambiguous_location` at unresolved parallel or stacked roads. A motor reroute on a bidirectional road needs a direction.
* An unmatched coordinate has a default accuracy of 5 m. A competing snap within twice that uncertainty can be ambiguous. On a reroute the fix must lie within its error radius of the measured strip, with 15 cm for rounding. On roads without measurements the allowance from the shape is 2 m per lane, or 3.5 m per lane on a shared axis, with a minimum of 4 m. Width cannot extend a street past its end. `origin_accuracy_m` reports the margin reserved on the first traversal. A turn or fork inside the margin can already be behind the traveller.
* Send `lane_count` only with a lane number and heading observed at the same instant, when an independent source knows the total lanes in this direction, including restricted lanes. Never copy a count from a planned route. The count can rule out an adjacent road of different width in lanes only when both strips are measured, away from their ends on the same level, and the fix and heading corroborate the nearest strip. A contradiction gives `ambiguous_location`. The engine does no camera detection.
* Only send `lane` when known. An initial plan can recommend an approach lane. A moving fix with several possible lanes needs one reachable departure into the next road, or compatible parallel paths with matching times, costs, signs and instructions until convergence. Parallel lanes can reach the final destination at different times. The result reports the largest time and weight. A closure supplies no evidence of the current lane. Treat `lane_required` as uncertainty. Never silently retry with an arbitrary lane.
* `blocked` entries target a road, a lane, or a movement using `road`, `lane`, `to` and `to_lane`. `delays` are per-road additional seconds, prorated for partial traversal. A different mode, grant, vehicle or constraint requires a compatible index or an ordinary search. A closure-free, delay-free index can also bound a detour under new restrictions. Recheck the selected path under the actual snapshot and current clock on every query.
* The router can use a slower approach that reaches a road after reopening. It rejects detours that only consume time. A missed turn or a lane restriction can still require a return to a junction. See [how the router evaluates approaches](verification.md#approaches-to-scheduled-openings). The number of visited lanes alone never ends a search. Treat `search_limit` (temporary storage exhausted) and `deadline_exceeded` (time exhausted) as inconclusive. Keep all restrictions in force.
* In `detail`, `shape` is an array of longitude, latitude pairs. `steps` reference shared inclusive vertex indices. `navigation` sends `polyline6` and `sections` of [road, last vertex, optional directed edge ID]. It combines compatible straight sections and preserves decision points. An unverified synthetic binding is marked `unbound`. Never use those edge IDs as proof of a tile match.
* `entry_lane: null` means the lane was unobserved. Use `recommended_entry_lane` only for planning. When `lane_options` is present, select the variant for the observed lane or retain the common instruction. Where measured, `left_cm` and `right_cm` give each lane's signed boundaries. `lanes` distinguishes surveyed arrows, access on that section and active exits for the selected route. Inactive arrows confer no permission to turn. `after_m`, `by_m` and `latest_start_m` are measured from the start of the step. Never interpolate a change across a solid line.
* `limits` on a motor step contains the applicable surveyed dimension or load limits. `hazmat: false` records a prohibition. The `time_restriction` warning flags a rule on a used road, lane or movement that applies to the selected mode. A road that is open for this trip may close later.
* `time_ms` estimates elapsed time. `weight_ms` includes additional routing costs, such as lane changes, U-turns, rough surfaces and difficult crossings. For a [traffic replay](traffic.md), show `time_ms` as the base estimate and `traffic.reserved_time_ms` as the travel time including the estimated queue. `weight_ms` is only for ranking routes. Warnings and elevation totals are derived from the survey. Travel speeds and manoeuvre distances are conservative test assumptions awaiting calibration.

| Mode | Additional rules |
| --- | --- |
| `auto` | General motor access. Cannot use the dedicated bus lanes. |
| `bus` | Can use surveyed bus and bus-only contraflow lanes. Supply `vehicle` for limited roads. Missing dimensions fail applicable clearance checks. |
| `taxi` | Needs both mapped access and the host's `taxi_through` permission to use a same-direction bus lane. |
| `moped` and `motorcycle` | Separate masks. Each needs mapped access plus `two_wheels` for a bus lane. Mopeds exclude motorways. Rough roads carry extra cost. |
| `truck` | Requires `truck` with `height_cm`, `width_cm`, `length_cm`, `mass_kg`, `axle_kg` and `hazmat`. No relaxation on reroute. |
| `pedestrian` | `step_free` refuses stairs and wheelchair-blocked ways. Surveyed crossing risk affects cost. |
| `bicycle` | Favors protected routes. Dismount sections have walking speed and a warning. Steps require a dismount. |
| `hiking` | `max_difficulty` defaults to 1 and admits at most 3. Exposure requires explicit `exposed` consent. Seasonal closures still apply. |

`vehicle` takes the same dimensions as `truck`. Always supply actual dimensions for large vehicles. The defaults for cars and taxis are 210 × 200 × 500 cm, 2,500 kg and 1,500 kg per axle. For two-wheelers they are 210 × 110 × 250 cm, 500 kg and 350 kg per axle. Both assume no hazardous goods. The lane-change envelope uses the posted road speed for three seconds, four for buses and trucks, with a minimum of 12 m **inside the same road**. Do not instruct a change that depends on joining several short sections.

Read [offline publication and release checks](release.md) and [algorithm and measurement notes](verification.md) before integrating.
