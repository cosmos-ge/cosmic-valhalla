# What the Georgia router proves

The [recorded results](results.md) cover lane selection, refusals, timing, memory and offline equivalence. The test question is whether a vehicle can follow the path it receives, including the first turn after a missed instruction. An arrival in lane 1 and an arrival in lane 3 can have different futures even on the same road.

## Path and timing invariants

1. **Movement graph.** Each vertex identifies an entry lane. A transition traverses the rest of one directed section, any legal changes within that section and one surveyed movement into the next entry lane. The initial and terminal traversals can be partial. Stops retain the arriving lane and offset. The solver can never change lanes at zero distance.
2. **Changing lanes.** For a fixed exit the earliest feasible sequence of adjacent changes leaves at least as much room as every later choice. Every change must fit within one dashed span. The backward pass computes the last start in the chosen span that still leaves time for the remaining changes. A solid boundary between spans stays solid. The first moving fix reserves its along-track uncertainty on both sides.
3. **Uncertainty.** A closure says nothing about which lane the traveller occupies. At an unknown moving start, carry the set of statically eligible lanes. Search both common exits and compatible parallel continuations. Parallel choices need the same sign, turn, rotation, time and cost until they converge. At a merge, keep the slowest elapsed time and replay later restrictions for the earlier arrivals too. At the final stop parallel arrivals can differ. Report the largest time and weight. If the only route depends on an unknown lane, return `lane_required`. Carry any remaining GPS margin over a stop or a short section.
4. **Static weights.** Travel time and preference costs are nonnegative. Only travel time advances the clock. At equal weight prefer fewer turns, then earlier resolution of lane uncertainty, then a stable additive hash of the steps. Within the route length bound, no lower-priority sum can overrule a higher priority. None of these decisions can buy a millisecond of travel weight.
5. **Bounds.** Eight graph landmarks use directed road distances in a relaxation that drops lane, vehicle and closure constraints. The posted speed is an upper bound on usable lane speed. The two triangle inequalities give lower bounds from either direction. If a strongly connected component holds a majority of roads, select landmark candidates from there to avoid wasting slots on isolated islands. Compute distances to all components. The disconnected-island test checks both the work on the main network and the routes on the islands. Two extra landmarks for walking and hiking and two for cycling use the fastest traversal of each full section, including the minimum slope, surface and crossing costs. The walking relaxation admits both modes and omits the extra hiking penalty for exposure. Taking the maximum of valid weight bounds preserves consistency. Only the unrestricted time bound is used for partial sections and deadlines. The ordinary two-stop search saves settled reverse labels and updates the remaining priorities when the start moves. A changed policy or destination invalidates that ordinary search.
6. **Optional index.** Contract low-cost vertices first, storing the two child arcs of every shortcut. A truncated witness search can add redundant shortcuts. It can never treat an unproved witness as a reason to drop a path. Stop contraction at a work threshold. Pack each remaining lane's incoming and outgoing arcs into adjacent ranges. Each direction keeps the weight, neighbouring lane and original arc index. Search the residual graph in both directions with opposite landmark potentials, including each frontier lane's actual cost to enter or leave the graph. Their potentials cancel where the searches meet. The doubled minimum queue keys bound the best remaining doubled cost. Unpack shortcuts into the original movements. The index caches full-section timing for its exact policy. Partial endpoints use the live evaluator. A changed snapshot needs a fresh check.
7. **Repeated destinations.** Each lane has at most one pending entry in a reverse or indexed queue. A lower cost updates that entry in place. With at least 10 ms of budget left, reroutes to the same destination can build a complete reverse tree in slices of up to 4,096 operations with a 1 ms work target. Initializing the lane labels and sweeping contracted lanes count toward this work. Until a complete tree is available the worker uses the two-ended search. An interrupted sweep cannot publish a partial tree.
8. **Changed conditions.** A prepared profile with no blocked elements or delays can be a lower bound for the same profile with new closures and delays. The actual first traversal uses the new snapshot. If every later traversal is still legal and costs exactly the same, no other path can have improved. Otherwise run forward search with current costs. Use a complete tree for that destination to guide up to 8,192 repair labels. If the repair reaches the limit, run ordinary search. Without a complete tree a known start lane can reuse settled live reverse labels for the current snapshot. If the best indexed path exceeds the response limit, a new closure or delay can still make a shorter path win. Retry with current costs. Do not reuse an index with an old restriction to reason about a reopening.
9. **Deadlines.** If the preferred route misses the appointment, compute minimum remaining time and minimum remaining weight separately for each lane and leg. Work backwards from the destination, carrying the cost of leaving each intermediate stop in the arrival lane. Ignore calendars only for lower bounds. Where a comfortable route is too slow, up to six more reverse searches trade time against weight at different rates. For any nonnegative rate `k` and remaining time `r`, a feasible suffix has weight at least `min(weight + k × time) − k × r`. Use the strongest bound to order the exact forward search. Round in integer units and allow arrival at the requested second.
10. **Schedules.** Use a detour as an upper bound only after checking it. Exclude a movement for an entire window only if its calendar prohibits it throughout the possible traversal times. Combine overlapping bans, overnight periods and monthly closures. Retain distinct arrival times while a later arrival could use a reopening. On a local network, propagate the last useful reopening back to each lane using the fastest possible crossing. On larger networks use the last reopening anywhere in the search. After every possible arrival has passed that point, an earlier and no more costly arrival with the same remaining options dominates a later one. Track full lane visits in each cyclic component, giving priority to restricted exits. Beyond 64 bits, retain additional gate visits in the path history. Full entries that can make the same turns with the same timing can share a bit. A missed change window can require a loop. There is no waiting action.
11. **[Traffic](traffic.md).** Keep the nominal instant and cumulative reserve separately. Replay each possible lane arrival through its own interval. If the preferred plan crosses a ban or exceeds its deadline, search again with those intervals. Only the reserved-clock pass can prune an arrival deadline with a reserve. If an unavoidable queue overlaps the entire remaining window for reaching the destination, the search can stop there. For a local trip with an appointment, work backwards from the deadline to bound how much traffic delay each entry can carry. Allow the earliest legal crossing and keep the most generous allowance across the exits.
12. **Pickups.** With a matching prepared index, extend the cheapest complete prefix to each legal stop lane in each direction. Preserve its costs, guidance and lane through the stop. The cheapest arrival at a pickup can be the wrong choice for the rest of the trip. Use a joint search if uncertainty or a position margin can cross the stop, a prefix exceeds the index shortcut budget, or an intermediate candidate exceeds the route length limit. Check the assembled route against the calendars and both traffic clocks.

### Approaches to scheduled openings

The router can follow a slower bridge or a winding avenue that reaches a road after it reopens. It should decline a trip that requires touring side streets to fill time. Access and the approach rule both constrain the result. A refusal can mean that the only available drives need a time-filling detour. Even on a fixed sequence of streets, a different sequence of lanes may cost less if it falls outside the approach rule.

1. **Find a bypass first.** Try up to 8,192 labels for a trip that needs no reopening. Only a verified route can tighten the time horizon. Keep its weight as a separate cost ceiling, since preferences and lane changes can add cost without advancing the clock. On the nominal clock, subtract unavoidable traffic on the start and end spans of each leg. This keeps a long queue from enlarging the area to search. First build the network that could reach the destination inside that horizon. If this discards streets and a road, lane or turn can reopen in time, rebuild the approach network using the trip bound. Otherwise the deadline could change which turns count as forced or which approaches are continuous.
2. **Bound the arrival times.** Build the legal lane transitions for each leg, including partial roads, uncertain lanes and the remaining position error. The forward pass may assume waiting solely to compute an optimistic arrival. The actual route has no waiting action. Calculate the first useful entry into each section across road, lane and turn bans. Track the earliest nominal time separately from the arrival with queues. An unavoidable queue on the way to a stop adds cost even in the nominal search, where it cannot advance the clock.
3. **Share equivalent work.** A full section with equal lane speeds, no local calendars and enough room to change between all lanes needs just one timing expansion. Restore the individual lane choices, costs and turn rules before scoring routes. Keep endpoints, partial sections and uncertain approaches separate.
4. **Identify continuous approaches.** Follow a fastest approach, a connecting street and an exit toward the next stop. Use signed turns and progress toward the stop to identify a continuous street, including bends and gaps between cross streets. A turn into a group of roads with no way back can continue an approach when it increases the distance from the origin and reduces the remaining distance. Keep lane splits on the same street, including turns affected by signals or lane speeds. On the final approach allow a fastest exit or a least-cost exit that reduces time to the stop. Two lane changes can cost more than the time saved at a signal. Start the next leg in the arrival lane. A mandatory turn, a restriction or an exit from a group of mutually reachable roads can require a new approach.
5. **Limit discretionary driving.** For each leg, measure the longest continuous approach `C` and the longest individual movement `T` in nominal travel time. A parallel block gets three movements. A longer approach gets its length plus a turn. At stop `j`, add `sum(3T) + max(0, max(C − 2T))` over legs through `j` to the direct arrival time. This counts the longest extra stretch once. A later leg cannot extend an earlier one.

   For the second and subsequent stops, also limit the opening to `max(D + sum(S), E + S_j)`. Here `D` is the direct arrival estimate across viable lanes, ignoring calendars. `E` is the earliest nominal finish accounting for earlier gates, excluding the stop’s own opening and accumulated traffic reserve. For each leg `S` is the larger of three times the longest single section’s travel time and the continuous approach length in milliseconds. The sum ends at leg `j`. A forced movement along a continuous approach includes its signal delay. A signal on an optional side street cannot add three delays at every pickup. Both tests limit how late a mandatory reopening can be. They allow a longer drive when access requires it.

   At an intermediate closure, measure which approaches can reach it without using the closed street. Carry a slower approach through forced links and staggered openings while it makes progress toward the stop. A bridge, its far bank and a traffic queue cannot add driving time before entering the bridge. If the only destination road is closed across the final allowance, keep arrivals that finish by the start of that continuous ban. A nonempty traversal can finish exactly at closing.
6. **Price the remaining trip.** Keep a separate minimum cost for bypasses. For each phase of an approach store up to 31 pairs of earliest useful entry and minimum remaining weight. When the list fills, combine the adjacent pair with the smallest product of time gap and weight gap. Retain its earlier time and lower weight. This can underestimate cost, so a cheaper arrival may reopen a settled state. Keep the original record for routes that already use it. Propagate final closings backwards to discard arrivals that have missed every exit. For multiple restrictions, also bound the earliest possible finish across later openings. On networks of up to 4,096 states and 32,768 movements, a reverse search trades the earliest possible start of a suffix against its price. An appointment gets a second table for elapsed time. Both searches exclude a return through a full lane required by every remaining path. If a table reaches its work allowance, the cheapest remaining queue entry bounds all unseen alternatives.
7. **Replay the route.** Check actual times, lane changes and traffic reserves. Reject a return if an earlier visit offered an equivalent exit at no greater cost and no later arrival. A missed lane change, a restriction or a required stop can still make a return necessary. If a return fails this check, search again with that junction's history on the affected leg. Start a new history after each stop. On small networks, an optimistic search can sometimes prove that past turns leave no route to the next stop. This proof allows waiting and ignores preferences. A saved set of blocked exits can rule out another branch only after checking each exit against the new history. An inconclusive probe leaves the branch in the main search.

### Traffic checks

Run `python3 -B test/georgia/contract.py`, `python3 -B test/georgia/traffic_inputs.py` and `python3 -B test/georgia/traffic.py build-georgia/valhalla_georgia`. The last command requires a CLI built with OpenSSL Crypto. Check that `ctest --test-dir build-georgia -N` lists `georgia_traffic`. The C and C++ test programs also check worker lifecycle and pinning without requiring OpenSSL.

The traffic suite compares both workers with explicit enumeration of all paths through eight synthetic networks, six motor profiles, stopovers, scheduled bans and inclusive arrival deadlines. The cyclic test compares a detour through a 9×9 grid with a control that explicitly blocks the conflicting road. A separate schema compatibility check, `python3 -B test/georgia/traffic_sql.py /path/to/collector/sql`, checks both SQL files against the reviewed digests. Run it separately for collector revisions `47a338f1` and `3f8fabe7`. It uses an in-memory database and synthetic rows to check the priority change, directional readings, masked closures and expiry. Ordinary builds need no database or access to a collector.

For the 9×9 trip at 08:00 with a mandatory 30-minute queue and a destination closed 08:30–09:00, expect `traffic_conflict` even without `arrive_by`. Moving the ban to an intermediate street leaves a legal bypass. The bridge, pickup and avenue tests guard against rejecting slow alternatives just because they arrive after reopening.

With OpenSSL and a Release build, run `cmake --build build-georgia --target run-georgia-approaches` separately from the short test suites. Compare ordinary and prepared workers with observed and unknown lanes. The 128×128 and 140×140 crossings take 255 and 279 roads respectively with no repeated junction. The test independently prices each surveyed movement for the observed lane. The 178×178 district has 252,048 lanes. Run all 132 large-grid queries including controls. The local tests cover an opening within a minute, a queue that spans a closure and a street that closes later. They exercise a short legal bypass with and without a pickup on the destination road. Other trips check a closed destination and a traffic conflict. On the bypass, a deadline of 2,005 seconds preserves the original plan. A 2,000-second deadline requires a faster, costlier route. At 1,995 seconds the traffic reserve rules out both.

The same target runs 66 local schedule checks across ordinary and prepared workers. On the 107-road map the router reaches the destination in 22 steps. Blocking road 40 explicitly gives the same instructions. Another trip rejects a 20-block circuit to a nearby closed destination. The controls keep longer approaches when roads are blocked or a pickup requires crossing the district. With roads 26 and 27 blocked, 582 seconds allows the preferred route, 581 requires a faster one and 580 leaves no legal arrival. A separate case moves the reserved finish across a closing by one millisecond.

Run `cmake --build build-georgia --target run-georgia-scaling` separately on a quiet host. It checks an appointment on a bicycle with an intermediate stop, moving fixes during destination reuse, a queued crossing, and trips with one and three pickups. It checks the 1 ms deadline separately and allows 5,000 ms for the largest requests. `georgia_limits` covers smaller counterexamples including staggered openings, long indexed candidates under closures, two-way bridge closures and deadlines straddling a lane change. For a route of duration `T`, adding a deadline at or after `T` must preserve the best available cost.

Run `python3 -B test/georgia/scaling.py build-georgia/valhalla_georgia --capacity` on a host with room for the graph and prepared index. It first checks a 499-road crossing with a queue and a timed closure. To exercise both input limits together it then streams 250,000 roads with four lanes each into a temporary survey. It checks four trips including a return via two pickups, independently replays the lane movements and compares the full replies across workers.

Visit counts are diagnostics. The search enforces cancellation, the request deadline and a 256 MiB limit on simultaneous scratch allocations. The graph, profile index, reusable worker storage and response have separate costs. Calendar histories can still grow rapidly. Treat `search_limit` and `deadline_exceeded` as inconclusive and keep all restrictions in force.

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

The Python oracle enumerates legal changes from the source survey and runs forward Dijkstra. It checks movement targets, lane options, individual change windows, weight and elapsed time. The schedule oracle enumerates alternative paths through timed junctions. On small single-lane cyclic maps, `cycles.py` enumerates paths within each leg and keeps the least weight for each exact arrival at a stop. Enumeration alone can admit a path that exceeds the driving allowance. In [the pedestrian pickup case](../../test/georgia/windows.py) on grid seed 6114, the direct walk to the pickup takes 159,825 ms. Going around the district to reach a destination after its 08:20 reopening adds 502,114 ms before the pickup. The router declines that circuit and allows the same streets when an extra stop on `r19` requires them. `corridors.py` checks multi-lane origins and closures. `fixes.py` compares measured and estimated widths on the same observations. `bends.py` exercises the outer lanes of bends beside a second street. The dense tests force residual graph searches, moving origins, disconnected goals and equal-cost ties. The overlay suite compares new closures against the oracle, removes them again, changes the profile and checks the route after reopening. These tests model survey validity and routing correctness separately.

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
