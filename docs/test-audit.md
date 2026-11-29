# Test and benchmark audit

Date: 2026-11-29. Every test and benchmark in the repository, what it is meant to show, what it
actually measures, how it could pass when it should not, and what guards against that. Findings that
changed a measurement are listed first; each one was fixed in the code and is covered by a test.

## Findings that changed a measurement

| # | Finding | Effect before | Fix | Guarded by |
|---|---|---|---|---|
| A1 | "Decision latency p99" mixed kernel-triggered reactions with tick decisions (tier assignments when workloads appear wait for the 500 ms tick) | Published p99 of 4.5–15 ms described the tick, not how fast memgov reacts | New **reaction latency**: only decisions started by a kernel trigger (`free_trigger`, `growth_trigger`), trigger to limit applied. Archived runs: p50 31–88 µs, p99 60–639 µs | `report::tests::reaction_latency_counts_only_kernel_triggers…` |
| A2 | memgov CPU was last minus first sample; after a memgov restart the counter starts over | Undercounted, then (first fix) unknown for any run with a restart | Summed per memgov lifetime, lifetimes counted | same test |
| A3 | The planner's 30 s forecast had never been checked against what happened | Unknown model quality | **Forecast error**: predicted minimum free RAM for the plan in force vs the minimum actually sampled in the next 30 s | `report::tests::forecast_error_compares…` |
| A4 | A missing counter counted as zero (`failed_allocations.x == 0` passed if x never reported) | A workload that never ran could "pass" (it happened: `hmi-app` exited on a usage error and `slow-leak` still passed three of its four checks) | Missing measurement = unknown = fail; every listed workload must be observed; activity checks (`peak_reported_held.*`) prove each load really happened | `scenario::tests::lookup_and_evaluate…`, `a_green_counter_requires…` |
| A5 | Cluster counters came from the telemetry stream, which stops while memgov is restarted | The drill under-reported 1,036 frames | Counters come from the renderer's own terminal log; the stream count stays for audit | `report::tests::recorded_cockpit_and_controller_restart…` |
| A6 | ssh and log-copy failures were ignored | A run could be judged on partial evidence | They fail the run | `ssh_run` returns the remote exit status |
| A7 | `ota-footprint` showed a 10.87x RAM reduction, but the saving comes from the verifier's design (whole buffer vs 256 KiB stream), not from memgov | Risk of claiming it as a memgov result | Kept as an instrument check (memgov measures private RAM exactly, identical to the byte over 4 rounds). Added `ota-budget`, where the **same program** uses less RAM **because memgov gives it a budget** | `ota-budget` scenario, 3 VM checks in `test-memgov.ps1` |
| A8 | Single runs, no order control | Order effects (cache warm-up, VM state) could bias an A/B | `--repeat N` rotates mode order per round; `paired.json` reports within-round differences and factors; scenarios can declare a pass criterion that must hold in every round | `experiment::tests::*` |

## Inventory

| Test or benchmark | Objective | What it measures | How it could pass wrongly | Guard | Last result |
|---|---|---|---|---|---|
| `tests/memgov_policy_test.c` (host gcc and target qcc) | The policy engine decides correctly | Actions from synthetic observations: config, classes, levels, leak vs spike vs jump vs slow growth, freezes and backoff, termination, remote guards, lease and fallback, budgets | Synthetic time; decisions are not applied | Same code runs on QNX; effects checked in the VM tests | `MEMGOV_POLICY_TEST_PASS` on both |
| `cargo test` (memgov-studio, 42 + 1 ignored diagnostic) | Host logic is right | Simulator, grid, MILP (never worse than the grid, never caps critical or memgov-capped processes, objective vs simulation, 40 processes in time), ladder and deadlines, advisor validation, scenario judging, paired statistics, footprint parsing, report metrics, archived sessions re-judged from raw evidence | Tests on synthetic data only | One test re-judges every archived VM session (`rejudges_every_archived_scenario_from_raw_evidence`) | 42 passed |
| `scripts/test-memgov.ps1` (VM, 30 checks) | memgov works on QNX | Registration, leak freeze of another user's process, every guard, host disconnect, limits restored, lease expiry and release, crash recovery, memgov-guard on hang and kill, budgets and `DCMD_MEMGOV_POLICY` | Timing-based waits could hide a slow path | Each check reads the effect (allocations failing, limits restored, new pid), not only a log line | 30 passed |
| Scenario battery (`scenarios/battery.json`, 9 scenarios) | End-to-end outcomes on the target | Recorded sessions judged by expectations | Workload not running; partial evidence; wrong mode | A4–A6: mode recorded, workloads observed, durations, activity checks, raw-evidence re-judging with `verify` | 9/9 PASS (validation run) |
| `memgov-studio verify` | Anyone can re-judge a recorded run | Re-reads saved scenario definition, stream and terminal logs | — | Fails on any inconsistency (counters, clocks, gaps) | archived sessions pass |
| Paired comparisons (`--repeat`, `paired.json`) | A/B differences are not order artifacts | Within-round difference and factor on the scenario's metric, plus companion metrics | Few rounds | Report complete/attempted pairs and min/max, not only the median | ota-budget 4/4 pairs |
| `memgov-studio bench` (8 synthetic cases) | How good the planners' choices are | Plans scored by the planner's own simulation | It cannot show real-world benefit: the model judges itself | Real benefit is measured by `slow-leak` (rules only vs managed) and the forecast error (A3) | MILP ≤ grid in every case |
| `ota-footprint` | memgov measures private RAM exactly | Two verifier implementations, same bytes and CRC, private RAM per PID while the buffer is resident | Could be read as a memgov saving (A7) | Labeled as an instrument check | 4/4 identical: 8,949,760 vs 823,296 B |
| `ota-budget` | memgov reduces the RAM of a budget-aware process doing the same work | Same program, baseline (no budget) vs managed (2 MiB budget): private RAM, buffer, service time, CRC | A smaller buffer could be slower | Service time reported next to the saving (`also`) | 4/4 pairs, 6.98x, no measurable time cost |
| Workload lab (Python, 41 tests; `test-memory-workload.py`, 48 cases on QNX) | Earlier cache/pool work behaves | Application buffer bytes, latency, throughput, cleanup | Application bytes are not process RAM | Report note says so; process RAM is measured by `ota-*` | 41 passed (host) |
| `src/probes/qnx_primitives_probe.c` | Research facts about QNX 8.0 | Verified behaviours behind docs/research.md | Single run | Evidence log committed | see docs/evidence |

## What the new metrics show on the archived runs

| Session | Peak RAM in use | Peak RAM of normal + background | On-time frames | Reaction p50 / p99 | Forecast error, median (bias) |
|---|---|---|---|---|---|
| cockpit, baseline | 1,023.3 MiB | 821.2 MiB | 48.80% | 31 / 60 µs | 452 MiB (optimistic) |
| cockpit, managed | 786.7 MiB | 582.8 MiB | 96.53% | 44 / 267 µs | 336 MiB (optimistic) |
| slow-leak, rules only | 902.0 MiB | 649.8 MiB | 95.97% | 43 / 246 µs | no planner |
| slow-leak, managed | 855.4 MiB | 603.7 MiB | 96.81% | 53 / 93 µs | 2.5 MiB (+1.6) |
| fallback drill | 804.2 MiB | 592.6 MiB | 96.48% | 88 / 639 µs | 72 MiB (pessimistic) |

Reading:

- **RAM.** With the same workload, memgov cut the peak RAM held by non-critical processes by 1.41x in
  the cockpit (821 → 583 MiB) while doubling the frames delivered on time. That memory was a leak and
  an oversized burst, not useful work.
- **Forecast.** The planner is accurate on trends (2.5 MiB median error on the slow leak) and blind to
  unannounced bursts (the 600 MiB OTA appears at once in the cockpit). That is by design: bursts are
  stopped by kernel tiers and memgov's rules, below the planner. An admission-control API (a process
  announces a large allocation before making it) would let the planner see bursts coming; it is the
  next improvement proposed, not built.

## Final validation run (all 9 scenarios, final binaries)

`memgov-studio battery` with every scenario once, after the budget and policy-API changes:
**9/9 PASS, exit 0** ([summary](sessions/battery-validation/battery.md),
[paired results](sessions/battery-validation/paired.json); the full sessions are kept locally, the
archived set in `sessions/battery/` is the earlier identical-scenario run the README tables use).

| Pair | Primary metric | Companion metrics |
|---|---|---|
| cockpit, baseline vs managed | on-time frames 2.01x (+48.48 pp) | non-critical peak RAM 867 → 617 MB; peak RAM in use 1,073 → 821 MB; CRITICAL 31.0 → 0 s |
| ota-budget, baseline vs managed | private RAM 6.98x lower, PASS (min factor 3) | buffer 8,388,645 → 720,896 B; service 26.1 → 18.0 ms |
| slow-leak, rules only vs managed | CRITICAL 15.5 → 0 s | min free 128 → 175 MB; non-critical peak 688 → 641 MB; on-time frames 96.22% → 91.80% |

The last number is a caution, not a result: in the archived run of the same pair it went the other way
(95.97% → 96.81%). Single runs on this VM move the on-time share by several points; no frame was lost
to memory in either run. Use `--repeat` before reading anything into timing on a single pair.

## Known limits that remain

- One VM (1 GiB, 2 vCPU). Timing metrics (late frames, service time) carry VirtualBox noise; compare
  within pairs.
- The bench is self-referential (A3 is the real-data check).
- Two cockpit pairs and four ota-budget pairs: enough to show the effect on this VM, not a
  distribution across hardware.
