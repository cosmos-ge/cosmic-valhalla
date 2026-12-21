# Open routing targets

## [2026-12-20] 100× better navigation across all modes in Georgia

- **Status** `OPEN`
- **Diagnosis** `missing-check`
- **Model / Harness** Codex with Valhalla, independent synthetic oracles and offline package replay.
- **Goal** Improve both initial routes and reroutes without sacrificing lawful access or issuing unreachable manoeuvres.
- **Prompt used** Build Georgia-only offline routing for nine modes with surveyed lanes, turn geometry and signs. Exclude ferries and paid travel. Target a hundredfold gain in speed and accuracy.
- **Context** Engine `0d01a5a`, Linux x86-64, [three paired trials](docs/georgia/results.md) against the pinned backend actor. The [ARM64 replay](docs/georgia/checks.json) ran under emulation.
- **Failing check** The ratio of reference to prepared median latency fell below 100× for every mode on the shared grid with new destinations (9.77–21.37×) and some modes with a repeated goal (73.38–154.27×). The synthetic oracles cannot determine relative field accuracy against commercial products. There are no independently adjudicated real-world trips or device power results in this test set.
- **Next time, try** Collect reviewed junctions and held-out missed-turn drives, walks and rides with permission. Score illegal movements, missed exits, unnecessary detours, refused fixes and ETA error separately. Predeclare a baseline and denominator for each and compare equivalent tasks on the target devices. Include index setup time, memory, p95 latency and offline battery use. Follow the [release checks](docs/georgia/release.md#before-changing-the-live-router) before any traffic switch.
