# Georgia routing measurements

On the shared street grid, the ratio of pinned Valhalla to prepared Georgia median latency ranged from **9.77× to 21.37×** for new destinations and **73.38× to 154.27×** for reroutes to one fixed destination. These synthetic desktop results leave the 100× target open. No public navigation service, phone or field trip was measured.

## What was timed

The [paired benchmark](verification.md#paired-benchmark) ran at `0d01a5a518430965a975e56c84c2c935327ebb37` on one Intel Core i9-12900KF core under Linux x86-64. Each of three trials used the same 400 requests per case after 12 warmups. The 38,400 measured groups each had four synchronous calls, in rotating order. Every call includes JSON parsing and returning directions with encoded geometry. The two Georgia workers had to return byte-identical replies. The actors optimize different costs. Speed and distance alone cannot establish route quality.

* **Pinned** uses the backend's Valhalla revision. **Fork** uses ordinary Valhalla in this checkout. **Unprepared** and **Prepared** use the Georgia lane router. Only the last worker builds the optional profile index.
* The tables give the median across trials of each latency statistic. Times are p50 unless labelled p95. The ratio divides pinned p50 by prepared p50 per trial, then takes the median. Open and preparation times are outside those calls. The preparation column shows the one-time cost for that profile. Both workloads share it.
* A new destination means 400 different goals. In the fixed-goal workload the Georgia engine gets `reroute: true`. All four workers receive a fresh request from each sampled start. Positions are sampled independently. Tree hits count measured calls that could use a completed reverse tree. Ranges show run-to-run variation. Index maintenance calls stay in the timing samples.

## All modes on one street grid

The same 40,400 directed residential sections have one lane per direction and a 40 km/h limit. They allow all nine modes. Several modes can therefore choose identical routes. Use the district tests for bus access, vehicle clearance, crossing safety and hiking difficulty.

### New destinations

| Case | Pinned µs | Fork µs | Unprepared µs | Prepared p50 / p95 µs | Ratio | Preparation ms | Tree hits / 400 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 6,488.3 | 6,567.1 | 1,328.3 | 329.1 / 1,064 | 19.71× | 109.0 | 0 |
| taxi | 8,000.2 | 8,038.5 | 1,532.8 | 374.4 / 1,098 | 21.37× | 127.8 | 0 |
| bus | 6,782.3 | 6,757.7 | 1,225.3 | 338.8 / 977.5 | 20.02× | 117.8 | 0 |
| truck | 7,762.4 | 8,063.4 | 1,562.0 | 401.8 / 1,147 | 19.32× | 132.2 | 0 |
| motorcycle | 8,158.9 | 8,184.9 | 1,590.5 | 382.8 / 1,074 | 21.21× | 128.9 | 0 |
| moped | 6,309.3 | 6,532.1 | 1,419.3 | 364.0 / 986.0 | 18.16× | 100.6 | 0 |
| bicycle | 5,623.6 | 5,692.8 | 2,029.1 | 409.2 / 1,136 | 14.15× | 119.9 | 0 |
| pedestrian | 4,041.0 | 4,015.5 | 2,115.8 | 392.2 / 1,229 | 10.52× | 136.1 | 0 |
| hiking | 4,035.9 | 4,097.2 | 2,092.1 | 413.0 / 1,254 | 9.77× | 131.6 | 0 |

### Same destination

| Case | Pinned µs | Fork µs | Unprepared µs | Prepared p50 / p95 µs | Ratio | Preparation ms | Tree hits / 400 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 8,815.1 | 8,971.1 | 70.5 | 57.1 / 77.8 | 154.27× | 109.0 | 398 |
| taxi | 8,308.5 | 8,408.1 | 68.8 | 56.2 / 77.9 | 147.81× | 127.8 | 398 |
| bus | 7,616.2 | 7,737.0 | 66.0 | 52.6 / 77.7 | 144.83× | 117.8 | 398 |
| truck | 8,407.2 | 8,836.4 | 74.8 | 60.5 / 81.1 | 138.93× | 132.2 | 398 |
| motorcycle | 6,622.4 | 6,676.0 | 58.7 | 49.1 / 72.9 | 134.81× | 128.9 | 398 |
| moped | 7,217.1 | 7,173.9 | 66.0 | 53.6 / 78.2 | 134.66× | 100.6 | 398 |
| bicycle | 6,212.5 | 6,235.6 | 79.6 | 55.2 / 78.2 | 113.11× | 119.9 | 398 |
| pedestrian | 4,287.1 | 4,304.6 | 83.1 | 57.2 / 78.3 | 74.95× | 136.1 | 398 |
| hiking | 4,052.0 | 4,083.1 | 82.1 | 55.2 / 79.0 | 73.38× | 131.6 | 398 |

The Georgia opening cost includes parsing and validating the lane survey. The shared graph took 437.9–600.9 ms to open across the nine profiles. Valhalla can load tiles lazily, so its open time alone gives an incomplete picture. After preparation, the first car call took 1380.9 µs.

## Cars on mixed grids

Single and arterial use different starts on the same network. The two-lane arterial starts have no observed lane. Valhalla sees signal nodes. The survey has no signal delay in this workload and includes lane-to-lane restrictions absent from the source grid for Valhalla. The shortest case changes the objective of both Valhalla actors only.

### New destinations on mixed roads

| Case | Pinned µs | Fork µs | Unprepared µs | Prepared p50 / p95 µs | Ratio | Preparation ms | Tree hits / 400 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 41 × 41 single | 3,043.1 | 2,926.4 | 244.8 | 90.7 / 134.9 | 33.83× | 11.8 | 0 |
| 41 × 41 arterial | 2,945.6 | 2,865.3 | 241.9 | 126.2 / 190.6 | 23.15× | 11.1 | 0 |
| 101 × 101 single | 6,994.8 | 7,070.6 | 1,211.7 | 152.2 / 286.0 | 45.97× | 89.9 | 0 |
| 101 × 101 arterial | 8,406.0 | 8,407.8 | 1,144.0 | 275.9 / 496.3 | 29.44× | 119.0 | 0 |
| 151 × 151 single | 12,475.1 | 12,630.3 | 2,755.8 | 224.7 / 675.3 | 55.01× | 293.0 | 0 |
| 151 × 151 arterial | 12,835.3 | 13,019.5 | 2,791.8 | 388.5 / 1,004 | 31.00× | 301.3 | 0 |
| 101 × 101 single, shortest | 5,828.5 | 5,605.1 | 1,387.8 | 168.1 / 324.1 | 37.11× | 109.9 | 0 |

### Same destination on mixed roads

| Case | Pinned µs | Fork µs | Unprepared µs | Prepared p50 / p95 µs | Ratio | Preparation ms | Tree hits / 400 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 41 × 41 single | 2,872.0 | 2,748.2 | 88.2 | 54.5 / 75.7 | 49.53× | 11.8 | 400 |
| 41 × 41 arterial | 2,954.2 | 2,844.3 | 227.9 | 64.9 / 87.8 | 43.79× | 11.1 | 400 |
| 101 × 101 single | 8,313.0 | 8,204.0 | 87.1 | 73.6 / 98.8 | 113.06× | 89.9 | 400 |
| 101 × 101 arterial | 8,889.5 | 8,888.8 | 975.7 | 87.9 / 109.8 | 96.28× | 119.0 | 400 |
| 151 × 151 single | 13,066.9 | 13,223.8 | 111.5 | 86.4 / 120.1 | 146.04× | 293.0 | 384–386 |
| 151 × 151 arterial | 11,586.3 | 11,673.8 | 3,558.7 | 98.3 / 127.4 | 117.83× | 301.3 | 382–387 |
| 101 × 101 single, shortest | 6,460.0 | 6,448.9 | 89.1 | 71.6 / 98.7 | 90.09× | 109.9 | 400 |

## Differences in route length and geometry

For cars on the shared grid, the median absolute route length difference from the pinned reference was 13.5% for new goals and 27.4% for the fixed goal. The largest reduction in the fixed-goal set was 55.8%. Similar lengths can still come from different paths.

Here each speed ratio is the median of the individual pinned / prepared time ratios. Compare all 400 pairs against the subset with at most 1% length difference. Each count is for one trial. The subsets were identical across trials.

| Case | New, all | Within 1% | New, subset | Fixed, all | Within 1% | Fixed, subset |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| auto | 19.19× | 129 | 24.86× | 151.51× | 121 | 159.72× |
| taxi | 20.37× | 129 | 26.29× | 145.71× | 121 | 150.09× |
| bus | 19.71× | 129 | 25.56× | 141.61× | 121 | 147.80× |
| truck | 18.91× | 240 | 20.32× | 136.97× | 229 | 136.33× |
| motorcycle | 20.47× | 129 | 24.74× | 130.63× | 121 | 139.05× |
| moped | 17.93× | 146 | 21.90× | 130.84× | 140 | 136.26× |
| bicycle | 14.13× | 387 | 14.14× | 112.14× | 390 | 111.70× |
| pedestrian | 9.95× | 400 | 9.95× | 76.17× | 400 | 76.17× |
| hiking | 9.90× | 400 | 9.90× | 75.23× | 400 | 75.23× |
| 41 × 41 single | 33.39× | 279 | 34.54× | 49.47× | 343 | 49.45× |
| 41 × 41 arterial | 23.04× | 251 | 22.99× | 42.83× | 280 | 43.61× |
| 101 × 101 single | 45.91× | 206 | 50.04× | 112.28× | 276 | 113.40× |
| 101 × 101 arterial | 28.74× | 214 | 28.50× | 97.28× | 244 | 98.29× |
| 151 × 151 single | 50.66× | 186 | 58.23× | 140.33× | 155 | 129.97× |
| 151 × 151 arterial | 29.47× | 170 | 29.36× | 117.39× | 150 | 106.50× |
| 101 × 101 single, shortest | 35.38× | 381 | 35.33× | 88.49× | 391 | 89.08× |

The two ordinary Valhalla actors returned different truck replies on 400/400 new and 400/400 fixed-goal requests. Encoded shapes differed on 128 and 119 respectively. Parsed replies agreed for the other measured cases. Both actors default to `low_class_factor = 1.5`. The [pinned code](https://github.com/valhalla/valhalla/blob/a60c7cbfc83e073f50887cd27e0109d02e6b64e5/src/sif/truckcost.cc#L352) adds the whole factor on residential and lower road classes. This fork [subtracts one](../../src/sif/truckcost.cc#L363) first. In a separate [control](../../test/georgia/truck_control.py), setting 2.5 on the newer ordinary actor reproduced all 800 parsed reference replies. The benchmark and router defaults are unchanged. Review truck costs on surveyed roads before switching providers.

## Reroutes with changing conditions

This test compares only the two Georgia workers after the prepared worker has completed its destination tree. An independent worker first finds the clear path. One quarter of requests block its middle road and apply a sampled delay. Another quarter delay the middle road. Half delay a sampled road that may be off the path. For each mode and event, each worker runs first exactly half the time. All 5,400 paired probes across three trials had to match on the full decoded reply. The number of repairs includes checks that still selected the same sections.

### Blocked middle road

| Mode | Unprepared µs | Prepared p50 / p95 µs | Ratio | Repairs | Changed paths |
| --- | ---: | ---: | ---: | ---: | ---: |
| auto | 525.9 | 119.5 / 181.4 | 4.67× | 50/50 | 50/50 |
| taxi | 523.3 | 109.1 / 164.6 | 4.80× | 50/50 | 50/50 |
| bus | 678.1 | 111.9 / 192.5 | 5.78× | 50/50 | 50/50 |
| truck | 621.3 | 116.2 / 181.0 | 5.35× | 50/50 | 50/50 |
| motorcycle | 511.0 | 119.6 / 199.3 | 4.50× | 50/50 | 50/50 |
| moped | 561.6 | 115.3 / 176.2 | 4.87× | 50/50 | 50/50 |
| bicycle | 626.1 | 118.2 / 184.6 | 5.27× | 50/50 | 50/50 |
| pedestrian | 700.2 | 116.3 / 175.8 | 6.02× | 50/50 | 50/50 |
| hiking | 588.4 | 117.2 / 192.7 | 5.29× | 50/50 | 50/50 |

### Delayed middle road

| Mode | Unprepared µs | Prepared p50 / p95 µs | Ratio | Repairs | Changed paths |
| --- | ---: | ---: | ---: | ---: | ---: |
| auto | 410.6 | 100.7 / 158.5 | 4.00× | 50/50 | 50/50 |
| taxi | 389.0 | 110.3 / 173.8 | 3.53× | 50/50 | 50/50 |
| bus | 479.1 | 111.6 / 175.0 | 4.29× | 50/50 | 50/50 |
| truck | 427.5 | 106.7 / 171.2 | 4.01× | 50/50 | 50/50 |
| motorcycle | 401.1 | 101.8 / 168.6 | 3.94× | 50/50 | 50/50 |
| moped | 402.6 | 107.9 / 160.8 | 3.73× | 50/50 | 50/50 |
| bicycle | 471.1 | 105.7 / 158.4 | 4.20× | 50/50 | 49/50 |
| pedestrian | 460.4 | 105.0 / 171.5 | 4.39× | 50/50 | 47/50 |
| hiking | 426.5 | 112.9 / 171.5 | 3.90× | 50/50 | 47/50 |

### Delay on a sampled road

| Mode | Unprepared µs | Prepared p50 / p95 µs | Ratio | Repairs | Changed paths |
| --- | ---: | ---: | ---: | ---: | ---: |
| auto | 500.8 | 70.9 / 98.5 | 7.06× | 1/100 | 0/100 |
| taxi | 528.3 | 67.3 / 101.8 | 7.85× | 1/100 | 0/100 |
| bus | 610.6 | 68.9 / 103.4 | 8.86× | 1/100 | 0/100 |
| truck | 595.8 | 73.4 / 102.7 | 8.12× | 1/100 | 0/100 |
| motorcycle | 496.9 | 69.2 / 101.6 | 7.23× | 1/100 | 0/100 |
| moped | 480.7 | 64.0 / 103.3 | 7.51× | 1/100 | 0/100 |
| bicycle | 658.5 | 70.8 / 104.1 | 9.20× | 1/100 | 0/100 |
| pedestrian | 612.0 | 71.2 / 105.1 | 8.60× | 1/100 | 0/100 |
| hiking | 652.1 | 71.0 / 98.1 | 9.18× | 1/100 | 0/100 |

## Data

[Measurements](measurements.json) include binary and input hashes, trial windows, preparation, distance diagnostics and reuse. The `us` rows follow `actors` order and give p50, p95 and p99 in microseconds. The last statistic is sensitive to scheduling on this shared machine. `open_us` and `first_call_us` follow the same actor order. Ratio triples list minimum, median and maximum across trials. The `prepared` counters list varying values in trial order. Paired request hashes include warmups. `faster` counts measured pairs across all trials. See the [release checks](release.md#before-changing-the-live-router) for the remaining field work.

## Lane decisions and reroutes

The [synthetic Vake junction](../../test/georgia/fixtures/vake.json) puts the signed park exit in a bus lane. When that turn is open, an eligible taxi in lane 2 at 57% of the approach has 0.67 m left to begin a 41.67 m change within the dashed line. Move the start forward by 1% of the section and the correct advice depends on what is known about the vehicle.

| At 58% of the approach | Decision | Remaining distance |
| --- | --- | ---: |
| Eligible taxi in lane 2 | Continue to the loop | 576 m |
| Eligible taxi already in lane 3 | Yield to buses and turn right | 327 m |
| Eligible taxi with no lane observation | Request the lane | — |
| Car in lane 2 | Continue to the loop | 576 m |

The positions are exact offsets for testing. A moving GPS fix has an additional uncertainty margin. These numbers illustrate why an approaching turn cannot be chosen from a vehicle type alone.

The [acceptance sweep](../../test/georgia/acceptance.py) matched the expected decision at all 7,200 combinations of position, permission, lane observation and turn closure. Both workers returned 932 direct turns, 3,302 bypasses, 888 requests for a lane and 2,078 refusals. Refusals include starts on lanes unavailable to that vehicle. Neither worker marked a forbidden lane active.

### Resolving nearby roads

The [junction test](../../test/georgia/fixes.py) compares the same 72,000 observations across 24 rotations, with and without heading and lane information. An ambiguous result asks for more evidence. The [bend test](../../test/georgia/bends.py) adds position noise within the declared accuracy radius beside a disconnected service road. It queries both destinations to catch an incorrect match that might otherwise look like an unreachable goal.

| Evidence | Correct road | Ambiguous | No snap | Wrong road |
| --- | ---: | ---: | ---: | ---: |
| Junction, estimated widths | 27,706 | 41,572 | 2,722 | 0 |
| Junction, measured boundaries | 41,720 | 30,280 | 0 | 0 |
| Bend, all observations | 84,226 | 95,759 | 15 | 0 |
| Bend, lane number known, half of the observations | 42,094 | 47,897 | 9 | 0 |
| Same half with independent lane count too | 74,560 | 15,431 | 9 | 0 |

Measured widths resolved 14,014 additional junction observations. These are synthetic observations. Collect separate field evidence for actual receiver errors and independently observed lane counts.

### Search and guidance checks

The [verification record](checks.json) captures results from the [reproduction commands](verification.md#reproduce-the-checks). The original full checks used `6f679e0`, with the same routing sources as `0d01a5a`. The Vake sweep has its own test digest. The Linux checks included 15 standalone tests in release, unity and AddressSanitizer plus UndefinedBehaviorSanitizer builds. The native checks included the same 15 tests, 138 targeted engine tests and 41 Python tool tests. The shared native build with sanitizers also passed all 15 tests and four Georgia tile tests. The fresh 41 × 41 and 17 × 17 builds had identical archive and reply hashes across the static and shared builds.

| Check | Cases | Outcome |
| --- | ---: | --- |
| Independent lane search oracle | 108,000 per worker | Ordinary and prepared searches matched the oracle, including 54,000 reroutes and 10,800 trips with intermediate stops per worker |
| Timed alternatives | 184,320 | 38,760 routes and 145,560 expected refusals |
| Small cyclic networks | 32,440 | 6,248 routes across eight seeds |
| Multi-lane corridors | 45,000 | 42,030 routes, 113 lane requests and 2,857 unreachable |
| Dense networks | 2,475 | Checked two-ended search, reuse, disconnected goals and recovery |
| Changed snapshots | 5,040 | 3,081 repairs, 630 unchanged paths and 1,329 unreachable |

Counts overlap across variants. They measure agreement with the specified models. Large cyclic searches with changing restrictions can still exhaust temporary storage or run past the deadline. Neither result proves that a route is impossible.

### Search budgets on larger districts

The [scaling test](../../test/georgia/scaling.py) ran on Linux x86-64 in Release mode with a five-second request budget. These counts are for a known starting lane. Both workers returned identical driving instructions and costs. All but the million-lane case also exercised unknown starting lanes. The million-lane test used a declared starting lane.

| Synthetic trip | Lanes | Ordinary labels settled | Prepared labels settled | Ordinary peak scratch (MiB) |
| --- | ---: | ---: | ---: | ---: |
| One pickup | 178,800 | 334,392 | 1,466 | 24.1 |
| Bicycle pickup with an arrival deadline | 203,520 | 2,420,333 | — | 43.6 |
| Queue and scheduled closure | 334,560 | 1,004,198 | 708,160 | 188.6 |
| Three pickups | 385,440 | 1,472,235 | 4,211 | 100.8 |
| Longer queued crossing | 498,000 | 1,706,796 | 1,263,370 | 246.3 |
| Return via two pickups | 1,000,000 | 1,263,606 | 1,358,981 | 175.1 |

The bicycle count includes the reverse searches that bound time and route cost. The trip met its 7,228-second appointment. The solver refused the 7,159-second deadline. On the one-pickup map, repeated moving fixes to a single destination eventually used the completed reverse tree. Each call spent at most 4,096 operations building it.

On the 252,048-lane district, all local bypass and appointment checks settled at most 565 labels. Two separate 128×128 and 140×140 crossings used 255 and 279 roads without repeating a junction. Their scores include 18 and 54 lane changes respectively and a 30-minute queue.

Scratch measures simultaneous allocations charged to the request. The resident graph, prepared index, worker caches and response add to process memory. The tests also exercise cancellation and the deadline independently. Visit counts do not predict phone latency. The tests use synthetic traffic and roads.

### Offline equivalence and memory

The tile-checked native actor and the standalone CLI agreed on 9,084 replies, including 20 expected refusals. The only normalized field was `tile_binding`. The same replay passed on an AArch64 Linux build under QEMU 10.2.1. All 15 standalone test programs passed under emulation, including the C interface and concurrent workers. The emulated run establishes output compatibility on this corpus. It supplies no phone latency, power or memory measurements.

Each topology below ran in fresh Linux x86-64 processes with one auto profile and 824 calls. The standalone workers had to agree on the digest of the returned directions. The package column gives the size of the offline survey. Peak RSS includes parsing and verification. Resident memory after the last response can be lower.

| Topology | Directed sections | Package MiB | Ordinary peak MiB | Prepared peak MiB |
| --- | ---: | ---: | ---: | ---: |
| Mixed 41 | 4,400 | 1.83 | 20.4 | 21.9 |
| Mixed 101 | 27,000 | 11.36 | 83.0 | 83.7 |
| Shared 101 | 40,400 | 19.55 | 119.1 | 118.3 |
| Mixed 151 | 60,600 | 25.69 | 172.0 | 172.1 |
| Shared 200 | 159,200 | 77.74 | 444.0 | 444.1 |

The 200 × 200 grid was a separate scale check. It is excluded from the three-trial comparisons. That single auto run took 528 ms to prepare. For 400 new goals, prepared p50 was 1.57 ms and p95 was 5.93 ms. For one repeated goal, p50 was 0.086 ms and p95 was 1.78 ms. The destination tree was ready for 361 of the 400 measured calls. Budget for peak memory on the intended device, including package swaps. A disk size limit alone is insufficient.

### Rebuilding Georgia

The original [regional comparison](verification.md#regional-edge-identity) used the same Georgia extract for the pinned build and two independent fork builds. Both fork builds produced the same 376 tiles, archive and way-to-edge export. The pinned version produced 1,147,087 mappings for 274,989 ways. The fork produced 1,147,077 for 274,988 ways.

**Rebind the lane survey and closures before any switch.** In the original car index, 964,300 of 965,408 numeric IDs shared between versions referred to another way or direction. Even a matching way and direction can cover a different segment.

The [extended comparison](binding-results.json) at `376ce4f` built the same extract twice per engine with four build threads. The two fork builds again produced identical bytes. The older engine assigned different IDs between builds. Both readers returned identical exports on each individual archive. Archive digests below are abbreviated.

| Older archive vs fork `d0d6cb6f` | Shared car IDs assigned to another way or direction | Unique directed shapes with a different ID, all modes |
| --- | ---: | ---: |
| `bfb75ec2` | 964,201 of 965,302 | 1,377,912 of 1,378,390 |
| `5faa24bd` | 964,323 of 965,642 | 1,377,915 of 1,378,390 |

The columns count different things. The car index compares the meaning of an **ID**. The all-mode scan compares the ID of a **way and ordered shape**. It read 1,378,398 directed base edges per older archive and 1,378,412 from the fork. Four keys were ambiguous in each. The fork added 14 keys and lost none. Geometry alone says nothing about changes in access, signs, turns, speed or connectivity. Use the [exact deployed archive](release.md#replacing-an-existing-valhalla-graph) for any migration.

The synthetic migration test changed or removed all 5,488 edge numbers across the two smaller grids. The draft tool recovered the correct numbers without changing the lane rules. The rebuilt packages replayed 988 queries. Separate checks covered bus-only roads, cycleways, footpaths, a curved way split at an intersection and a tiny road with two indistinguishable directions. That last case produced a review issue and no draft. A private car grant on the bus-only road failed native validation.

These checks supply no real lane surveys or proof of countrywide offline routing capacity.
