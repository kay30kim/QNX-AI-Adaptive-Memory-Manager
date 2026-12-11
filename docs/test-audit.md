# Test and benchmark audit

Date: 2026-11-29, updated 2026-11-30 (A9–A15). Every test and benchmark in the repository, what it is meant to show, what it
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
| A9 | Restores (uncap, fallback, exit, recovery) set the soft limit to unlimited (or the hard limit), not to what the process had | "limits restored" was true only for processes without their own limit; one launched with a 400 MiB `RLIMIT_DATA` lost it | memgov reads the original soft limit before its first change, never loosens it, restores exactly it; the journal stores it | VM: 400 MiB and 32 MiB processes through clean stop, SIGKILL, memgov-guard |
| A10 | memgov-guard cleared journaled limits by PID without checking the program; nothing checked process identity | A reused PID could have its limits changed | Recovery needs same PID, program and start time, and memgov's value still in force; unreadable journal: nothing touched | VM: journal entry with another start time is not touched, the right one is; torn journal reported |
| A11 | QNX gives a process a new start time at `exec` (measured: +24 ms), so a start time read at fork never matches later | The first identity check declared a live process "gone" (existing crash-recovery check failed) | Identity is read when a limit is applied and again when memgov sees the exec | same VM checks, crash-recovery check |
| A12 | The journal was written after a limit was applied, in place with `O_TRUNC` | A crash between the two left a limit nobody would undo; a torn write lost the record | Write-ahead, CRC32, two alternating slots | `memgov_policy_test` journal tests (torn newest slot falls back to the previous one) |
| A13 | The minimum-RAM experiment's first contract used a 5 ms end-to-end deadline | It would have measured VirtualBox: an idle probe wakes 2.5 ms late at p50, 12–20 ms at p95, 40 ms max | The contract judges CPU per answer (mean service time; a cache miss costs ~4 ms); end-to-end latency is reported, not judged | `tile_service_mean_us.*` in `ram-contract`; probe numbers in this file |
| A15 | VirtualBox backs guest RAM lazily: right after a boot, the first touch of each page is slow | The first sweep run after each reboot failed its contract for the VM's reason (192 MiB cache filled in 2.0 s instead of 0.8 s, service p99 72 ms) while the next run passed | `ram-sweep.ps1` touches 85% of the free RAM once after each boot, before measuring; the effect is a host artefact, absent on real hardware | sweep log line "touched N MiB of guest RAM once" |
| A14 | A planner that missed its deadline was left running, one more thread per miss; the injected solver hang slept 30 s whatever happened | Unbounded threads under a persistent hang | At most 2 hung planner threads; beyond that the call fails at once (ladder steps down). The injected hang ends when the fault is cleared | `control::tests::hung_planners_cannot_pile_up_threads` |

## Inventory

| Test or benchmark | Objective | What it measures | How it could pass wrongly | Guard | Last result |
|---|---|---|---|---|---|
| `tests/memgov_policy_test.c` (host gcc and target qcc) | The policy engine decides correctly | Actions from synthetic observations: config, classes, levels, leak vs spike vs jump vs slow growth, freezes and backoff, termination, remote guards, lease and fallback, budgets | Synthetic time; decisions are not applied | Same code runs on QNX; effects checked in the VM tests | `MEMGOV_POLICY_TEST_PASS` on both |
| `cargo test` (memgov-studio and the shadow evaluator, 87 + 2 ignored diagnostics) | Host logic is right | Simulator, grid, MILP (never worse than the grid, never caps critical or memgov-capped processes, objective vs simulation, 40 processes in time), ladder and deadlines, advisor validation, scenario judging, paired statistics, footprint parsing, report metrics, archived sessions re-judged from raw evidence | Tests on synthetic data only | One test re-judges every archived VM session (`rejudges_every_archived_scenario_from_raw_evidence`) | 87 passed |
| `scripts/test-memgov.ps1` (VM, 48 checks) | memgov works on QNX | Registration, leak freeze of another user's process, every guard, host disconnect, limits restored, lease expiry and release, crash recovery, memgov-guard on hang and kill, budgets and `DCMD_MEMGOV_POLICY`, original limits (clean stop, crash, guard), PID reuse, torn journal, admission with verified reclaim between two real processes | Timing-based waits could hide a slow path | Each check reads the effect from the kernel (`memgovctl limits`: soft/hard limit, start time) or from the telemetry ledger (credited = min(acked, observed)), not only a log line | 48 passed on x86-64 (VM, QEMU, laptop) and on QNX 8.0 `aarch64le` in QEMU ([evidence](sessions/qemu-aarch64/)) |
| Scenario battery (`scenarios/battery.json`, 10 scenarios) | End-to-end outcomes on the target | Recorded sessions judged by expectations | Workload not running; partial evidence; wrong mode | A4–A6: mode recorded, workloads observed, durations, activity checks, raw-evidence re-judging with `verify` | 10/10 PASS (validation run, 2026-11-30) |
| `memgov-studio verify` | Anyone can re-judge a recorded run | Re-reads saved scenario definition, stream and terminal logs | — | Fails on any inconsistency (counters, clocks, gaps) | archived sessions pass |
| Paired comparisons (`--repeat`, `paired.json`) | A/B differences are not order artifacts | Within-round difference and factor on the scenario's metric, plus companion metrics | Few rounds | Report complete/attempted pairs and min/max, not only the median | ota-budget 4/4 pairs |
| `memgov-studio bench` (8 synthetic cases) | How good the planners' choices are | Plans scored by the planner's own simulation | It cannot show real-world benefit: the model judges itself | Real benefit is measured by `slow-leak` (rules only vs managed) and the forecast error (A3) | MILP ≤ grid in every case |
| `ota-footprint` | memgov measures private RAM exactly | Two verifier implementations, same bytes and CRC, private RAM per PID while the buffer is resident | Could be read as a memgov saving (A7) | Labeled as an instrument check | 4/4 identical: 8,949,760 vs 823,296 B |
| `ota-budget` | memgov reduces the RAM of a budget-aware process doing the same work | Same program, baseline (no budget) vs managed (2 MiB budget): private RAM, buffer, service time, CRC | A smaller buffer could be slower | Service time reported next to the saving (`also`) | 4/4 pairs, 6.98x, no measurable time cost |
| `ram-contract` (3 modes, one contract) | Same useful work with less RAM: static budgets vs memgov grants and verified reclaim | Per service: requests answered vs scheduled, checksum of all answers, mean CPU per answer; cluster frames lost to memory, preallocation; time at CRITICAL; terminations; reclaim over-credit | A strategy could "save" RAM by dropping work, or a fast VM could hide misses | Work is fixed (open loop, every request answered, deterministic checksum); misses cost real CPU; plain/static/adaptive run the same binaries; the protocol ledger is checked for over-credit | all 3 pass at 1 GiB; capacity sweep below |
| Capacity sweep (`ram-sweep.ps1`, `memgov-studio capacity`) | The smallest guest RAM each strategy needs | `ram-contract` at each size, VM reconfigured and rebooted, QNX-reported RAM recorded; lowest size where every run passed | Cherry-picked seeds or ignored errors; a cold VM failing for its own reason (A15) | Every run kept; infrastructure errors make a size unproven, not a pass; non-monotonic results flagged; RAM touched once after each boot; `verify` re-judges all 26 raw sessions to the same verdicts | static 768 MiB, adaptive 512 MiB (33.3% less); 448 MiB adaptive 1/2 |
| C cache workload (`memory_workload`; `tests/bounded_cache.c`, `buffer_pool.c`, `workload_telemetry.c`; `scripts/advisor/test-memory-workload.py` on QNX) | The cache and pool that the AI-advisor experiments control behave | Application buffer bytes, latency, throughput, cleanup | Application bytes are not process RAM | Reports say so; process RAM is measured by `ota-*` and the advisor benchmarks | 52 cases on QNX, including four original C++ request fingerprints |
| AI-advisor suite (Python, `tests/test_*.py`, 13 files) | The OpenAI advisor path is safe and its benchmarks are honest | Request/candidate contract and strict validation, shadow comparison, guarded live trials and rollback, multi-app coordination, benchmark grouping, power audit, manual Studio adapter | API answers are replayed, not live | Fixtures include malformed and hostile answers; the key never reaches the guest | 151 passed |
| `memgov_rules_test`, `memgov_agent_test`, `memgov_platform_test` (host gcc and target qcc) | Rule language, agent and target identification | Grammar and evaluation, activation and demotion; strict JSON, knowledge-base CRC, investigator; classification of probes recorded on the laptop and in QEMU | Synthetic and recorded inputs | The same code runs on QNX | all three PASS |
| `tools/research/qnx_primitives_probe.c` | Research facts about QNX 8.0 | Verified behaviours behind docs/research.md | Single run | Evidence log committed | see docs/evidence |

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

## Final validation run (all 10 scenarios, final binaries)

`memgov-studio battery` with every scenario once, on 2026-11-30 after the journal, verified-reclaim,
limiter and sweep changes (commit `70edd5d`), right after the capacity sweep restored the VM to 1 GiB:
**10/10 scenarios PASS (12 judged runs), exit 0**. The summary is in
[battery.md](sessions/battery-validation/battery.md) and the paired results in
[paired.json](sessions/battery-validation/paired.json). All 15 raw sessions are in
`validation-sessions.zip`. The archived set in `sessions/battery/` is the earlier identical-scenario run
that the README cockpit tables use.

| Pair | Primary metric | Companion metrics |
|---|---|---|
| cockpit, baseline vs managed | on-time frames 2.00x (+43.36 pp) | non-critical peak RAM 874 → 624 MB; peak RAM in use 1,073 → 825 MB; CRITICAL 31.5 → 0 s |
| ota-budget, baseline vs managed | private RAM 6.98x lower, PASS (min factor 3) | buffer 8,388,645 → 720,896 B; service 41.0 → 39.7 ms |
| slow-leak, rules only vs managed | CRITICAL 14.0 → 0 s | min free 127 → 174 MB; non-critical peak 694 → 648 MB; on-time frames 83.6% → 84.0% |
| ram-contract at 1 GiB, plain / static vs adaptive | all three pass; same peak RAM (no reclaim is needed when RAM is plentiful) | mean CPU per answer 82–96 µs in every mode |

On-time frame shares move by several points between single runs on this VM (slow-leak: 96% in the
archived run, 84% here, with no frame lost to memory in either), so timing is compared within pairs
and with `--repeat`.

## Minimum RAM: capacity sweep (2026-11-30)

`tools\experiments\ram-sweep.ps1 -Capacities 1024,768,640,512,448 -Repeat 2`, final binaries (commit `ce23b34`
plus the sweep script fixes), 26 runs, summary in [sessions/ram-sweep/capacity.md](sessions/ram-sweep/capacity.md).

| Check | Result |
|---|---|
| Same useful work | 750 requests answered in every run; one checksum per service across all 26 runs |
| Smallest RAM, every run passing | plain 768 MiB, static 768 MiB, adaptive 512 MiB: 33.3% less |
| Why the reference fails at 640 and 512 MiB | 37–40 s at CRITICAL; at 512 MiB 14–24 ms CPU per answer (allocations refused at the tier, misses recomputed) |
| Protocol invariant | acknowledged = observed = credited in every reclaim; over-credit 0; 0 timeouts, 0 refusals, 0 denied grants |
| Adaptive boundary | 448 MiB passes 1 of 2 rounds (CPU per answer 1.1–1.3 ms, never CRITICAL): the busy cache no longer fits above the reserve |
| Offline re-judging | `memgov-studio verify` on the 26 raw sessions gives the same verdicts |

## Known limits that remain

- One VM (1 GiB, 2 vCPU). Timing metrics (late frames, service time) carry VirtualBox noise; compare
  within pairs.
- The bench is self-referential (A3 is the real-data check).
- Two cockpit pairs and four ota-budget pairs: enough to show the effect on this VM, not a
  distribution across hardware. The capacity sweep has two rounds per size.
- The capacity sweep uses a workload whose demand alternates by design and two cooperative services;
  it shows what verified reclaim buys when peaks do not overlap, not a saving for every workload.
