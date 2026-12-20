# What the Georgia router proves

The [recorded results](results.md) cover lane selection, refusals, timing, memory and offline equivalence. The test question is whether a vehicle can follow the path it receives, including the first turn after a missed instruction. An arrival in lane 1 and an arrival in lane 3 can have different futures even on the same road.

## Path and timing invariants

1. **Movement graph.** Each vertex identifies an entry lane. A transition traverses the rest of one directed section, any legal changes within that section and one surveyed movement into the next entry lane. The initial and terminal traversals can be partial. Stops retain the arriving lane and offset. The solver can never change lanes at zero distance.
2. **Changing lanes.** For a fixed exit the earliest feasible sequence of adjacent changes leaves at least as much room as every later choice. Every change must fit within one dashed span. The backward pass computes the last start in the chosen span that still leaves time for the remaining changes. A solid boundary between spans stays solid. The first moving fix reserves its along-track uncertainty on both sides.
3. **Uncertainty.** A closure says nothing about which lane the traveller occupies. At an unknown moving start, carry the set of statically eligible lanes. Search both common exits and compatible parallel continuations. Parallel choices need the same sign, turn, rotation, time and cost until they converge. At a merge, keep the slowest elapsed time and replay later restrictions for the earlier arrivals too. At the final stop parallel arrivals can differ. Report the largest time and weight. If the only route depends on an unknown lane, return `lane_required`. Carry any remaining GPS margin over a stop or a short section.
4. **Static weights.** Travel time and preference costs are nonnegative. Only travel time advances the clock. At equal weight prefer fewer turns, then earlier resolution of lane uncertainty, then a stable additive hash of the steps. Within the route length bound, no lower-priority sum can overrule a higher priority. None of these decisions can buy a millisecond of travel weight.
5. **Bounds.** Eight graph landmarks use directed road distances in a relaxation that drops lane, vehicle and closure constraints. The posted speed is an upper bound on usable lane speed. The two triangle inequalities give lower bounds from either direction. If a strongly connected component holds a majority of roads, select landmark candidates from there to avoid wasting slots on isolated islands. Compute distances to all components. The disconnected-island test checks both the work on the main network and the routes on the islands. Two extra landmarks for walking and hiking and two for cycling use the fastest traversal of each full section, including the minimum slope, surface and crossing costs. The walking relaxation admits both modes and omits the extra hiking penalty for exposure. Taking the maximum of valid weight bounds preserves consistency. Only the unrestricted time bound is used for partial sections and deadlines. The ordinary two-stop search saves settled reverse labels and updates the remaining priorities when the start moves. A changed policy or destination invalidates that ordinary search.
6. **Optional index.** Contract low-cost vertices first, storing the two child arcs of every shortcut. A truncated witness search can add redundant shortcuts. It can never treat an unproved witness as a reason to drop a path. Stop contraction at a work threshold. Pack each remaining lane's incoming and outgoing arcs into adjacent ranges. Each direction keeps the weight, neighbouring lane and original arc index. Search the residual graph in both directions with opposite landmark potentials, including each frontier lane's actual cost to enter or leave the graph. Their potentials cancel where the searches meet. The doubled minimum queue keys bound the best remaining doubled cost. Unpack shortcuts into the original movements. The index caches full-section timing for its exact policy. Partial endpoints use the live evaluator. A changed snapshot needs a fresh check.
7. **Repeated destinations.** Below 166,666 lanes and with at least 10 ms of budget left, later reroutes can build a complete reverse tree in slices of up to 4,096 visits with a 1 ms work target, including a downward sweep over contracted lanes. Searches continue to use the two-ended algorithm until the whole tree is available. The mutable frontier belongs to one worker and may be discarded. Cancellation cannot publish a partial tree.
8. **Changed conditions.** A prepared profile with no blocked elements or delays can be a lower bound for the same profile with new closures and delays. The actual first traversal uses the new snapshot. If every later traversal is still legal and costs exactly the same, no other path can have improved. Otherwise run forward search with current costs. Use a complete tree for that destination to guide up to 8,192 repair labels. If the repair reaches the limit, run ordinary search. Without a complete tree a known start lane can reuse settled live reverse labels for the current snapshot. Do not reuse an index with an old restriction to reason about a reopening.
9. **Deadlines.** Replay the result at the actual clock. If the arrival deadline binds, the search without schedules processes labels by increasing weight. For each state retain an additional label only when it arrives earlier. This preserves faster, less comfortable crossings that can meet the deadline. A lower bound on elapsed time excludes arrivals beyond the inclusive deadline.
10. **Schedules.** Try a detour and use its cost as an upper bound only after checking it. In the first pass, exclude a movement only if its calendar prohibits it throughout the possible traversal window. The earliest crossing is bounded by the approach travel time. Sorted bans form a union across overlapping windows, overnight periods and monthly closures. Keep distinct arrival times when a calendar boundary matters. A later arrival can be the only legal one. When a candidate circles to wait out a ban, keep the visit history for that decision and search again. A missed change window can still require a loop. For small cyclic networks also track full lane visits that are reachable again within this leg. There is no waiting action. A work or time limit always produces an explicit refusal.

11. **[Traffic](traffic.md).** Keep the nominal instant and cumulative reserve separately. Replay each possible lane arrival through its own interval. If the preferred plan crosses a ban or exceeds its deadline, search again with those intervals. Only the reserved-clock pass can prune an arrival deadline with a reserve. If an unavoidable queue overlaps the entire remaining window for reaching the destination, the search can stop there.

### Approaches to scheduled openings

The router can follow a slower bridge or a winding avenue that reaches a road after it reopens. It should decline a trip that requires touring side streets to fill time. A refusal under this policy does not prove that every physically possible drive is blocked.

1. **Find a bypass first.** Search up to 8,192 labels for a trip that needs no reopening. Only a route that passes the time, lane and traffic checks can tighten the search horizon. If a local bypass works, its cost limits how far the router needs to look. A bypass can travel away from the destination.
2. **Bound the arrival times.** Build the legal lane transitions for each leg, including partial roads, uncertain lanes and the remaining position error. The forward pass may assume waiting solely to compute an optimistic arrival. The actual route has no waiting action. Calculate the first useful entry into each section across road, lane and turn bans. Track the earliest nominal time separately from the arrival with queues. An unavoidable queue on the way to a stop adds cost even in the nominal search, where it cannot advance the clock.
3. **Share equivalent work.** On two-stop trips, a full section with equal lane speeds, no local calendars and enough room to change between all lanes needs just one timing expansion. Restore the individual lane choices, costs and turn rules before scoring routes. Keep endpoints, partial sections and uncertain approaches separate.
4. **Identify continuous approaches.** At a junction measure progress toward the destination and away from the origin. Preserve forced turns, account for a missing cross street using distance to the stops, and follow a winding two-way section to its next real junction. A route needing a reopening can follow a fastest prefix, a connecting street and a fastest exit. An active restriction or a one-way exit from a group of mutually reachable roads can require another choice. Recompute the approach when the fastest street leads into a closure.
5. **Limit discretionary driving.** Let `D` be the fastest nominal trip. For each leg, `C` measures a continuous approach in travel time and `T` is the longest individual movement, including its turn. Allow time for three movements around a parallel block or a longer corridor and one turn. If every approach requires an opening later than `D + sum(max(3T, C + T))`, decline the trip. Queues earn no extra driving allowance. Also limit excursions between pickups when no nearby restriction requires one.
6. **Price the remaining trip.** Keep a separate minimum cost for bypasses. For each phase of an approach, store up to 31 pairs of earliest useful entry and minimum remaining weight. Coalescing pairs can only lower the bound. Retain the earliest possible finish separately. For multiple restrictions, a reverse pass through the remaining openings can tighten this bound when it fits within a quarter of the remaining visit budget.
7. **Replay the route.** Check actual times, lane changes and traffic reserves. Reject a return if an earlier visit offered an equivalent exit at no greater cost and no later arrival. This includes a U-turn that passes up an open street to the same lane. A missed lane change, an access restriction or a required stop can still make a return necessary.

### Traffic checks

Run `python3 -B test/georgia/contract.py`, `python3 -B test/georgia/traffic_inputs.py` and `python3 -B test/georgia/traffic.py build-georgia/valhalla_georgia`. The last command requires a CLI built with OpenSSL Crypto. Check that `ctest --test-dir build-georgia -N` lists `georgia_traffic`. The C and C++ test programs also check worker lifecycle and pinning without requiring OpenSSL.

The traffic suite compares both workers with explicit enumeration of all paths through eight synthetic networks, six motor profiles, stopovers, scheduled bans and inclusive arrival deadlines. The cyclic test compares a detour through a 9×9 grid with a control that explicitly blocks the conflicting road. A separate schema compatibility check, `python3 -B test/georgia/traffic_sql.py /path/to/collector/sql`, requires the two pinned SQL files. It uses an in-memory database and synthetic rows. Ordinary builds need no database or access to a collector.

For the 9×9 trip at 08:00 with a mandatory 30-minute queue and a destination closed 08:30–09:00, expect `traffic_conflict` even without `arrive_by`. Moving the ban to an intermediate street leaves a legal bypass. The bridge, pickup and avenue tests guard against rejecting slow alternatives just because they arrive after reopening.

With OpenSSL and a Release build, run `cmake --build build-georgia --target run-georgia-approaches` separately from the short test suites. Compare ordinary and prepared workers with observed and unknown lanes. The 128×128 and 140×140 crossings take 255 and 279 roads respectively with no repeated junction. The test independently prices each surveyed movement for the observed lane. The 178×178 district has 252,048 lanes. It checks a closed destination, a traffic conflict and a short legal bypass, with and without a pickup on the destination road.

These synthetic tests use the ordinary request deadline and 500,000-visit limit. A larger reachable graph, many distinct arrival times or an unusually tight deadline can still exhaust the budget. Treat `search_limit` and `deadline_exceeded` as inconclusive and keep all restrictions in force.

## Position evidence

A directed reference line can follow one carriageway or both directions of a road. Use measured left and right offsets when available, including the outside of bends. Only a compatible continuation can resolve a split inside the reported position error. Contradictory level, heading, measured lane or independent lane-count evidence can invalidate a fix. The solver never derives a lane number from coordinates alone.

## Engineering references

These projects informed specific choices. None supplied Georgian lane facts or measured competitor routes.

| Source | Decision in this fork |
| --- | --- |
| [HudHud-Maps' GraphHopper fork](https://github.com/HudHud-Maps/graphhopper/blob/master/docs/core/routing.md) and [GraphHopper custom models](https://github.com/graphhopper/graphhopper/blob/master/docs/core/custom-models.md) | Keep a flexible search for new restrictions and distinguish ETA from the preference cost. |
| [Lanelet2 routing](https://github.com/fzi-forschungszentrum-informatik/Lanelet2/blob/master/lanelet2_routing/README.md) and [OSM connectivity](https://wiki.openstreetmap.org/wiki/Relation:connectivity) | Model legal lane transitions explicitly. Side-by-side lanes can be separated by a solid line. |
| [OSRM](https://github.com/Project-OSRM/osrm-backend) and [RoutingKit](https://github.com/RoutingKit/RoutingKit/blob/master/doc/ContractionHierarchy.md) | Separate offline preparation from point-to-point lookup and keep original arcs available for path recovery. The current index is a partial, profile-specific contraction hierarchy. |
| [BRouter trekking profile](https://github.com/abrensch/brouter/blob/master/misc/profiles2/trekking.brf) | Use surface and climbing costs alongside explicit access checks on cycling and walking routes. |
| [Organic Maps](https://github.com/organicmaps/organicmaps/blob/master/libs/routing/index_router.cpp) | Treat a moving start and unchanged goal as a distinct offline workload. Test cold, warm and changed-closure requests separately. |
| [Valhalla lane guidance discussion](https://github.com/valhalla/valhalla/issues/3599) | Test lane feasibility across successive turns and preserve competing forks in compact guidance. |

## Reproduce the checks

Run the [standalone build](README.md) first. The full build also needs [Valhalla's native dependencies](../../README.md), `osmium` and a compiler with C++20 support. The tests use generated maps and the four checked-in fixtures. Keep Python assertions enabled.

```sh
D=$PWD/build-georgia
B=$PWD/build-checked
cmake -S . -B "$B" -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DBUILD_SHARED_LIBS=OFF -DENABLE_TOOLS=ON -DENABLE_SERVICES=OFF \
  -DENABLE_HTTP=OFF -DENABLE_GEOTIFF=OFF -DENABLE_PYTHON_BINDINGS=OFF \
  -DENABLE_DATA_TOOLS=ON -DENABLE_TESTS=ON -DENABLE_CCACHE=OFF
cmake --build "$B" -j3 --target valhalla_georgia georgia_compare run-georgia \
  valhalla_build_tiles valhalla_build_admins valhalla_ways_to_edges valhalla_georgia_edges \
  lua complexrestriction gurka_georgia \
  gurka_access gurka_route gurka_turn_lanes gurka_ferry_connections
(cd "$B" && ./test/lua && ./test/complexrestriction && ./test/gurka/gurka_georgia && \
  ./test/gurka/gurka_access && ./test/gurka/gurka_route && \
  ./test/gurka/gurka_turn_lanes && ./test/gurka/gurka_ferry_connections)
python3 -B test/georgia/contract.py
python3 -B test/georgia/rebuild.py "$B" "$D/valhalla_georgia"
for solver in '' --indexed; do
  python3 -B test/georgia/oracle.py "$D/valhalla_georgia" --maps 120 --batches 90 --width 10 $solver
done
python3 -B test/georgia/timed.py "$D/valhalla_georgia" --maps 160
for seed in 1 2 3 4 5 23 71 181; do
  python3 -B test/georgia/cycles.py "$D/valhalla_georgia" --seed "$seed" --maps 20
done
for seed in 224810 98479 671063; do
  python3 -B test/georgia/fixes.py "$D/valhalla_georgia" --samples 500 --seed "$seed"
done
for seed in 49702 585 41076; do
  python3 -B test/georgia/bends.py "$D/valhalla_georgia" --samples 500 --seed "$seed"
done
python3 -B test/georgia/corridors.py "$D/valhalla_georgia" --maps 50 --samples 100
for seed in 734291 891 1312 13011 9031; do
  python3 -B test/georgia/dense.py "$D/valhalla_georgia" --size 15 --samples 55 --seed "$seed"
done
for seed in 174250 6524 12458 55513 192117; do
  python3 -B test/georgia/overlays.py "$D/valhalla_georgia" --size 13 --seed "$seed" --batches 14
done
```

The Vake acceptance test sweeps 100 positions per lane, including an unknown lane. It varies six motor modes, three additional permissions cases and a turn closure. It computes the expected answer from the dashed spans, the number of required changes and their duration at the posted speed. Each answer must agree with both the ordinary and prepared router. It also checks the reported entry and exit lane, and that a forbidden lane is never active.

The Python oracle enumerates legal changes from the source survey and runs forward Dijkstra. It checks movement targets, lane options, individual change windows, weight and elapsed time. The schedule oracle enumerates alternative paths through timed junctions. On small single-lane cyclic maps, `cycles.py` enumerates paths within each leg and keeps the least weight for each exact arrival at a stop. `corridors.py` checks multi-lane origins and closures. `fixes.py` compares measured and estimated widths on the same observations. `bends.py` exercises the outer lanes of bends beside a second street. The dense tests force residual graph searches, moving origins, disconnected goals and equal-cost ties. The overlay suite compares new closures against the oracle, removes them again, changes the profile and checks the route after reopening. These tests model survey validity and routing correctness separately.

## Paired benchmark

Use two trusted checkouts. `BACKEND` is the Cosmos backend with [the pinned engine sources](https://github.com/cosmos-ge/cosmos-backend/blob/2ca14bbda367b9aa7c5110b9844badf14cfaca65/routing/native/sources.json). The recorded reference uses upstream Valhalla `a60c7cbfc83e073f50887cd27e0109d02e6b64e5` and the backend's tile reproducibility patch. Build the reference outside the fork source tree. `reference.py` reads a trusted CMake compile database and static link command to build only the timing loop against the existing engine.

```sh
export CMAKE_GENERATOR='Unix Makefiles'
work=$(mktemp -d)
python3 "$BACKEND/routing/tools/build_native.py" --work "$work/pinned" --jobs 3
base=$work/pinned/bin
cmake -S "$work/pinned/valhalla" -B "$base" -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
python3 -B test/georgia/reference.py "$base" "$work/reference"
taskset -c 4 python3 -B test/georgia/benchmark.py --size 101 --samples 400 \
  --tools "$base" --config "$BACKEND/routing/native/valhalla.json" \
  --baseline "$work/reference" --candidate "$B/test/georgia_compare" \
  --reuse "$work/district" > "$work/paired.json"
python3 -B test/georgia/package_replay.py "$B/valhalla_georgia" "$D/valhalla_georgia" "$work/district"
python3 -B test/georgia/footprint.py "$B/valhalla_georgia" "$D/valhalla_georgia" "$work/district"
taskset -c 4 python3 -B test/georgia/incidents.py "$D/valhalla_georgia" > "$work/incidents.json"
```

Select an available CPU in place of 4. Use a new directory if the generator, builder, configuration or any generated file changes. Run each set three times on the same CPU. Keep the case directories separate. The recorded workloads use the following parameters.

| Graph | Size | Approach | Mode |
| --- | --- | --- | --- |
| `mixed` | 41, 101, 151 | Default and `--arterial` separately | `auto` |
| `mixed` | 101 | Default with `--shortest` on both Valhalla actors | `auto` |
| `shared` | 101 | Default | Each of the nine modes |

```sh
for mode in auto taxi bus truck motorcycle moped bicycle pedestrian hiking; do
  taskset -c 4 python3 -B test/georgia/benchmark.py --size 101 --samples 400 \
    --topology shared --mode "$mode" --tools "$base" \
    --config "$BACKEND/routing/native/valhalla.json" \
    --baseline "$work/reference" --candidate "$B/test/georgia_compare" \
    --reuse "$work/shared" > "$work/shared-$mode.json"
done
python3 -B test/georgia/package_replay.py "$B/valhalla_georgia" "$D/valhalla_georgia" "$work/shared"
python3 -B test/georgia/truck_control.py "$work/shared" "$work/reference" "$B/test/georgia_compare"
```

* The mixed grid combines primary and residential streets, one-way and two-way links, signals, different posted speeds and two-lane arterials. Valhalla builds tiles once. The lane survey uses the same direction, shape, GraphId and way for each link. Valhalla reads traffic signals from the OSM nodes. This survey has no added signal delay and constrains turns per lane. The two solvers can choose different routes.
* The shared grid uses two-way residential streets with one lane per direction, 40 km/h limits and access for all modes. This isolates the cost of changing mode on one network. It cannot measure the benefit of a bus lane or the difficulty of a trail. The reference uses `motor_scooter` for moped, `pedestrian` with hiking difficulty 1 for hiking, and the same dimensions and loads for truck. Specialty restrictions have separate acceptance tests.
* Four persistent actors run in rotating order on the same core. `backend` uses the reference. `fork` uses the ordinary Valhalla actor in the new checkout. `unprepared` and `georgia` run the lane router. Only `georgia` receives explicit preparation. Each process times its own synchronous call, from input JSON through the encoded reply with directions. Pipe transfer, client decoding, UI, network and file loading are outside the timed interval. Opening and preparing are recorded separately.
* The generator fixes seed 524321, varies starts across all four bearings and omits destination headings. By default the start is halfway along a single-lane section. With `--arterial` it is 18%, 50% or 85% along a two-lane arterial with no reported lane. It requires at least 45% of the grid width in Manhattan separation. New destinations and a fixed reroute destination each get 12 warmups and 400 measured requests. The same-goal probes use independently sampled starts. They do not simulate a single continuous drive. The request digest covers the warmups too. The first two calls remain visible in the receipt. Ratios divide the two medians. Per-pair ratios and the subset within 1% of reference distance are separate fields.
* The harness counts differences in the two ordinary actors’ replies and shapes, decodes returned geometry, checks both endpoints and the presence of manoeuvres, and requires identical encoded Georgia replies and weights with and without preparation. Distance differences measure disagreement. Establishing navigational errors requires an independently surveyed route. Valhalla and the survey solver use different objectives and instruction formats. The comparison cannot establish identical path quality, real arrival times or performance on a phone.
* `footprint.py` runs two fresh standalone processes on Linux. It reads the current and high-water resident set sizes from `/proc` after 824 auto responses, including the 12 warmups for each workload. The high-water mark includes package verification and parsing. Each process opens only the offline package. The two response digests must match.
* `incidents.py` measures all nine profiles on a separate two-lane graph with changing signal delays. For each moving fix it asks a separate worker for the clear path. One quarter of probes close its middle road, another quarter add a delay there, and the rest vary the delay on a sampled road. The worker builds a complete destination tree before measurement. Each mode gets 200 measured probes per run. Within each event type a prepared worker and an ordinary worker alternate order and must give equal parsed replies. Report the three types separately. This comparison isolates the effect of the index within the Georgia engine.

The truck control replays the same 800 measured pairs from the shared grid on the two ordinary Valhalla actors. It counts matching replies and shapes with default costs and again with just the newer actor's `low_class_factor` set to 2.5. No timing sample uses this adjustment.

For the Linux ARM64 check, cross-compile `src/georgia` in Release mode with an AArch64 CMake toolchain, RapidJSON and the target OpenSSL Crypto library. Run the offline executables with `qemu-aarch64 -L "$SYSROOT"`. Pass a launcher with that prefix and the ARM64 CLI to `package_replay.py` in place of the standalone x86-64 CLI. Keep the native actor and packer on the host. Compare `replies_sha256` for each topology. Hash the ELF separately since `offline_sha256` then identifies the launcher. Record emulator runs as correctness checks only.

The larger memory check runs separately on the same host with a new directory.

```sh
taskset -c 4 python3 -B test/georgia/benchmark.py --size 200 --samples 400 \
  --topology shared --mode auto --tools "$base" \
  --config "$BACKEND/routing/native/valhalla.json" \
  --baseline "$work/reference" --candidate "$B/test/georgia_compare" \
  --reuse "$work/large" > "$work/large.json"
python3 -B test/georgia/footprint.py "$B/valhalla_georgia" "$D/valhalla_georgia" "$work/large"
```

## Regional edge identity

Use the same trusted `BACKEND` and two sets of tools as above. Supply the [pinned PBF](release.md#country-geometry) locally. The extended check builds two independent copies with each engine. It requires identical candidate tiles, archive bytes and canonical car exports. It reads each distinct archive with both versions of the reader, with loose tiles out of reach. Both readers must agree on directed shapes, numeric IDs and counts.

```sh
python3 -B test/georgia/reference.py --edges "$base" "$work/reference-edges"
python3 -B test/georgia/regional.py --tools "$B" --reference "$base" \
  --reference-edges "$work/reference-edges" --backend "$BACKEND" --pbf "$PBF"
```

The reference reader is compiled with the pinned build's flags and static library. Keep its adjacent JSON file. The check verifies their digests, the builder and exporter source, the pinned source archive and the backend patch. For this PBF it requires 376 tiles per build. Each export ends with counts of tiles, directed edges, skipped shortcuts, transit links, edges without a way ID and emitted rows. Mismatched counts, incomplete output or duplicate GraphIds invalidate the comparison.

The two comparisons answer different questions.

* The car index groups directed edges by way. `changed_directions` counts common ways where the edge count in either direction differs. `repurposed_ids` counts shared numeric IDs now assigned to a different way or direction. A matching way and direction can still refer to another segment.
* The all-mode export matches each way and its full directed geometry. `changed_id` counts one-to-one matches whose GraphId changed. Any repeated key on either side prevents automatic binding. There is no matching by distance or endpoints alone.

See [the measured comparisons](binding-results.json) and [the draft review procedure](release.md#replacing-an-existing-valhalla-graph). The input includes a buffer near the boundary. Matching shapes establish neither access nor real surveyed-lane coverage.
