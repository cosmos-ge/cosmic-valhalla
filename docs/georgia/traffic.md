# Replaying traffic in the Georgia router

Use an offline snapshot to ask whether a queue or closure changes a legal route. The host must supply the snapshot separately from the request. An ordinary worker uses only the survey and the explicit constraints in the request. This experiment does no collection and changes no live router.

## Reproduce a missed turn in Vake

Build the [standalone worker](README.md) with OpenSSL Crypto. Run this from the repository root with a new output directory. It generates three independent synthetic observations for the same instant. The fixture grants a taxi permission to drive through a surveyed bus lane.

```sh
demo=build-georgia/vake-replay
hash=$(python3 -B test/georgia/traffic_inputs.py --example "$demo")
for event in normal jam closed
do
  python3 -B scripts/georgia_traffic.py "$demo/lanes.json" \
    "$demo/sections.json" "$demo/$event.json" "$demo/$event-ready.json" || exit 1
  build-georgia/valhalla_georgia --allow-synthetic --taxi-through --prepare-once \
    --package-sha256 "$hash" --traffic-layout eyes1-0123456789abcdef \
    --traffic-source-sha256 "$(printf '%064d' 0 | tr 0 1)" \
    --traffic "$demo/$event-ready.json" "$demo/lanes.json" < "$demo/requests.ndjson"
done
```

| Observation | Before the approach | 55% along, lane 2 | 91% along, lane 3 |
| --- | --- | --- | --- |
| Queue on first half of avenue | Take the bus turn | Take the bus turn | Take the bus turn |
| Also a queue at the bus turn | Detour | Detour | Stay on the only legal exit |
| Also a closure under a green reading | Detour | Detour | `no_route` |

Only the first fix crosses the initial queue. It adds 80,686 ms to route cost. The late fix has passed the last legal change. In the second replay it incurs 90,069 ms on the exit. A taxi lacking the grant cannot buy entry with a better travel time.

## Prepare the four v1 documents

[traffic.schema.json](traffic.schema.json) describes the allowed fields. The projector and reader additionally enforce release identity, direction, time, distances, ordering and resource limits. Use exact integers for IDs and millisecond timestamps. Treat all four inputs as private to a trusted host.

1. **Bindings.** Pin the authenticated lane package bytes (`package_sha256`), its `generation`, the collector extract digest (`source_sha256`) and the `eyes1-` layout revision. Use a reviewed district of at most 500,000 sections. Each positive section ID identifies a way and piece. `one` is 1, −1 or 0 for forward, reversed or two-way. The shape and `forward` spans follow the legal direction on one-way streets, including reversed ways. On two-way streets they follow node order and `reverse` must trace the opposite shape. A signed feed ID is negative only for `one = -1`.
2. **Frame.** At a recorded `as_of_ms`, export the approved district's raw `network_traffic` candidates, `fresh_observations` and separate `waze_closures` from one consistent snapshot. Preserve `usable_ms` and the original sides. Export the minimal fields shown in the schema. Never send screen coordinates, source scopes, images, user traces or credentials. [The SQLite test](../../test/georgia/traffic_sql.py) demonstrates the joins against an in-memory database populated only with invented rows.
3. **Snapshot.** Project the frame with `scripts/georgia_traffic.py`. Use a new output path. The projector orders spans by road and fraction. Check its output with the pinned worker before installing it. The host authenticates both snapshot and release. A digest taken from an untrusted frame establishes no authority.
4. **Reopening notice.** For successive frames pass `--previous last-accepted.json`. Lifting a restriction also requires `--reopen approval.json` with `version` 1, the SHA-256 of the exact previous canonical file in `previous_sha256`, and `reopened` entries naming each road and its `observed_ms`. Require fresh, independently approved evidence after the last snapshot. These are one-time transitions. An expired or missing observation never releases a closure.

Every binding is an ordered chain of `road`, `from` and `to` fractions along directed survey geometry. A section can straddle roads or cover part of one. The concatenated microdegree vertices must match the reviewed section, including intermediate bends. Split at an exact shape boundary or reject the binding. Overlap, gaps inside a section, contraflow bus roads and ambiguous geometry are refused. A mapper must still confirm side, levels, parallel roads and any skipped source vertices against the pinned layout. Rebuild after changes to the extract, layout, survey or lane package. Never copy an old numeric tile ID to a new graph.

### Source priority

For the collector at revision `3f8fabe7`, set `eyes_sql_sha256` on the frame to the SHA-256 of the reviewed `eyes.sql` bytes. The [schema](traffic.schema.json) pins that digest. The [SQLite example](../../test/georgia/traffic_sql.py) converts the Yandex inbox, Waze inbox and Waze partner feed to `yandex-inbox`, `waze-inbox` and `waze-partner` before export. All other readings retain their provider name. Never include the private scope in a frame.

The Yandex inbox has first priority. Waze inbox and partner reports share second priority. Structured Google, Google Tbilisi, Yandex, Waze and Mapbox follow, then tile estimates. Google Tbilisi can win selection but supplies no timed speed. Any band 5 still contributes a closure. If two equally ranked feeds disagree at the same timestamps, discard the speed.

Archived frames from collector revision `47a338f1` omit the field and keep the original order. The projector rejects unknown schema digests and new feed names in an archive.

## How observations affect a route

* Handle closures **before** ranking speeds. A band 5 in any candidate or signed feed, or a separate Waze closure, closes every touched directed road to motor traffic. A directional report affects its side. A whole-section closure covers both sides of a two-way street. A stale or unbound closure refuses projection. Use independent `blocked` constraints for closures that also affect walking or cycling.
* Select the preferred whole reading or directional pair in collector order, then by usable time and capture time. Discard conflicting equally ranked readings. Ignore tile estimates, absent provider times and undirected speeds on two-way streets. A selected higher-priority whole observation can leave speed unknown. Missing, excluded or stale observations add no measured distance.
* Use measured km/h, then a speed ratio against a class reference capped at the surveyed limit. Zero is a standstill. The illustrative model floors speed at 2 km/h and never awards a speed boost. `--synthetic-bands` permits illustrative band factors on synthetic maps only. Neither the reference speeds nor these factors are calibrated ETAs.
* A motor profile gets one reserve per road interval, relative to its fastest mapped lane and vehicle speed cap. The same observation applies across that road's lanes. It gives no evidence of bus-lane speed or eligibility. Only the traversed fraction counts. Splitting a route at a stop preserves the reserve. The projector refuses over 500,000 spans, 4,096 per road, 7,200,000 ms on one road or a 64 MiB snapshot.
* For cars, buses, eligible taxis, trucks, motorcycles and mopeds, `weight_ms` includes that reserve. `time_ms` remains the modelled travel and signal time. `traffic.reserved_time_ms` is their travel time plus `traffic.penalty_ms`. `covered_m` and `unknown_m` separate observed and unobserved distance. Pedestrian, hiking and bicycle queries ignore motor snapshots.
* Check each possible lane arrival separately. A traversal must be open from nominal entry through its latest reserved exit. Road occupancy ends just before the exit instant. A turn with zero duration must also be legal at the exit instant. Queue time cannot make a prohibited movement legal. A conflict triggers a search for another legal route. `arrive_by` includes the reserve. The search can use a traffic-free index as a lower bound because observations only increase costs or close roads.

For example, a driver leaving at 08:00 may have 30 minutes of unavoidable congestion on the first road. If the destination closes from 08:30 to 09:00, the queue cannot justify sending that driver around the district until 09:00. An [alternate approach](verification.md#approaches-to-scheduled-openings) that takes an hour of driving in its own right can still qualify. The trip must pass the timing checks with and without the queue.

## Offline lifecycle and failure handling

Use `valhalla_georgia_open_for_traffic` with a verifier and independent release pins, then `valhalla_georgia_set_traffic` on that worker. The C++ equivalents are `Settings::traffic_release` and `Router::set_traffic`. Do not share a mutable worker between threads. A fork retains its snapshot. Install on a new worker, check the result, then swap workers together. Invalid updates leave the last snapshot intact. Keep the last accepted canonical snapshot and any unresolved closures across restarts. A newly created worker has no history and relies on the host to perform that reconciliation.

The replay clock is the request's integer-second `departure`. Check `as_of_ms <= 1000 * departure < oldest_ms + 55800`. Round the first possible departure up to a whole second. A snapshot that expires before that instant is refused. Age applies at dispatch, with the same assumptions frozen for the simulated trip. It does not predict future traffic. Use a separate survey-only worker for scheduled trips, retaining all independently confirmed closures.

| Result | Host action |
| --- | --- |
| `traffic_release_required`, `package_unverified`, `traffic_mismatch` | Verify the exact package, extract and layout against the approved release. |
| `stale_traffic`, `unresolved_closure` | Refresh the replay and reconcile closures before requesting another motor route. |
| `invalid_traffic` | Reject the entire update. Do not truncate or partially install it. |
| `traffic_conflict` | A nominal route failed a reserve check and the solver found no acceptable replacement. |
| `search_limit`, `deadline_exceeded` | No route was certified in budget. Do not infer that the road is closed or that a route exists. |

Deployment still requires measured coverage, source authorization, independent closure and reopening verification, clock checks, calibration against held-out journeys and on-device testing. Live credentials and observations are outside this repository.
