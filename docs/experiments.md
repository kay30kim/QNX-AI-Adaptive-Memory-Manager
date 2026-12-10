# Experiments: learned rules, distributed supervision, network failure

Every number in this document is an exact value computed from memgov's own telemetry by
`memgov-learn-report`, or read from the supervisor's event log. Each run's raw data is kept under
`measurements/learning/<run>/`, which is not committed. A run directory holds:

* `stream.ndjson`: memgov's stream;
* `supervisor.ndjson`: the supervisor's event log;
* `scenario.log`: the workload's markers;
* `kb/`: the knowledge base at the end;
* `cpu.txt`: CPU times;
* `report.md` and `report.json`: the report.

## Setup

| | |
|---|---|
| Target | bare metal: Huawei laptop, Ryzen 5 3500U, QNX OS 8.0.0 booted from USB, 7122 MiB visible to QNX (`qnx-amd.local`) |
| PC | Windows 11, same LAN; the supervisor is built with MinGW gcc 16.1 |
| memgov policy | [`config/memgov-learned.conf`](../config/memgov-learned.conf): LOW below 25 % free (exit 30 %), CRITICAL below 12 % (exit 15 %); the tile services have a 16 MiB budget and run on grants |
| Workload | [`scripts/target/burst-scenario.sh`](../scripts/target/burst-scenario.sh), described below |
| Harness | [`tools/experiments/run-learning.ps1`](../tools/experiments/run-learning.ps1) `-Mode <m>`; one fresh knowledge base per run unless `-Kb` names one |

### The workload: a recurring incident

**Fill.** `hmi-app` holds RAM for the whole run. The harness sizes it so that free RAM before each
burst is about 36 % (3358 MiB on this target).

**Each iteration:**

1. Two cooperative tile services, `map-tiles` and `media-thumbs`, fill a 384 MiB cache each. They
   serve a short busy phase, then stay idle with the cache declared reclaimable.
2. 10 s later `map-updater` starts. 2 s after its start it jumps to 1024 MiB for 12 s.
3. The iteration ends; the next one starts 20 s later.

Without help, the burst takes free RAM from about 36 % to about 21 %, below memgov's LOW threshold
(25 %), for about 12 s. memgov's own policy reacts to LOW: it warns, and tightens tiers. It never
asks the idle caches for their memory, because it has no reason to before pressure. Asking earlier
is what a learned rule can do.

### What is measured, per iteration (`memgov-learn-report`)

An iteration starts at the `map-updater` start that memgov records, and lasts 30 s.

| Column | Meaning |
|---|---|
| min free | the lowest free RAM memgov sampled (2 Hz), and its share of total |
| LOW ms / CRIT ms | time memgov spent at LOW / CRITICAL (from its level decisions) |
| rule | `fired` (active rule acted), `would` (shadow rule would have acted), `-` |
| credited | MiB that donors released and memgov verified (its private-memory drop), within the iteration |
| fails | allocation failures reported by `map-updater` |

## Modes

| Mode | Where the supervisor runs | AI | Network | What it shows |
|---|---|---|---|---|
| plain | none (memgov alone) | — | — | the baseline: what memgov's policy does without learning |
| rules | none: memgov loads a ruleset learned earlier | — | none | the target keeps and applies validated rules with no agent, supervisor or PC |
| A | on the target | none | none | the full learning loop on one machine |
| C | on the PC, over ssh | none | LAN | the same loop, distributed |
| D | on the PC, killed after iteration 4 | none | lost | network failure: the target keeps the rules it validated |
| E | on the PC | none | link process killed (SIGKILL) | link loss: how fast the lease is released and taken back |
| F | on the PC | none | link process stalled (SIGSTOP) | a hung link: lease expiry, fencing of the stale controller |
| B | on the PC | OpenAI | LAN | AI consultation |

## Results

Unless stated otherwise:

* each run has 10 iterations, with a fresh knowledge base;
* the planner is off (`plan=0`), so that every proactive reclaim comes from a learned rule; the
  planner is measured on its own below;
* all runs use the same fill (3358 MiB), donors (2 × 384 MiB) and burst (1024 MiB).

### Baseline (plain): memgov alone

`learn-20261209-152031-plain`

| it | min free MiB (%) | LOW ms | CRIT ms | rule | credited MiB | fails |
|---:|---:|---:|---:|:---:|---:|---:|
| 1 | 1473 (20.7%) | 12000 | 0 | - | 0 | 0 |
| 2 | 1473 (20.7%) | 12000 | 0 | - | 0 | 0 |
| 3 | 1473 (20.7%) | 12000 | 0 | - | 0 | 0 |
| 4 | 1473 (20.7%) | 12000 | 0 | - | 0 | 0 |
| 5 | 1473 (20.7%) | 11500 | 0 | - | 0 | 0 |
| 6 | 1473 (20.7%) | 11499 | 0 | - | 0 | 0 |
| 7 | 1473 (20.7%) | 12000 | 0 | - | 0 | 0 |
| 8 | 1473 (20.7%) | 11999 | 0 | - | 0 | 0 |
| 9 | 1476 (20.7%) | 11499 | 0 | - | 0 | 0 |
| 10 | 1473 (20.7%) | 12000 | 0 | - | 0 | 0 |

10 of 10 iterations entered LOW, for 118 497 ms in total. None reached CRITICAL. No allocation
failed: the burst fits, but it leaves the system under pressure for 12 s each time. memgov never
asked the idle caches for memory, because nothing asked it to make room.

### A: the whole loop on the target (no network, no AI)

`learn-20261209-151007-A-noplan-r2`

| it | min free MiB (%) | LOW ms | CRIT ms | rule | credited MiB | fails |
|---:|---:|---:|---:|:---:|---:|---:|
| 1 | 1464 (20.5%) | 12000 | 0 | - | 0 | 0 |
| 2 | 1464 (20.5%) | 12000 | 0 | - | 0 | 0 |
| 3 | 1471 (20.6%) | 11499 | 0 | would (shadow) | 0 | 0 |
| 4 | 2237 (31.4%) | 0 | 0 | fired | 768 | 0 |
| 5 | 2237 (31.4%) | 0 | 0 | fired | 759 | 0 |
| 6 | 2237 (31.4%) | 0 | 0 | fired | 724 | 0 |
| 7 | 2237 (31.4%) | 0 | 0 | fired | 768 | 0 |
| 8 | 2237 (31.4%) | 0 | 0 | fired | 757 | 0 |
| 9 | 2237 (31.4%) | 0 | 0 | fired | 768 | 0 |
| 10 | 2237 (31.4%) | 0 | 0 | fired | 737 | 0 |

What happened, from the supervisor's log:

1. **Iterations 1 and 2.** Each iteration is an incident. The investigator names it
   `demand_burst:map-updater:level_low`, with confidence 95: "map-updater started 1999 ms before and
   grew 1026 MiB".
2. **After incident 2** (support 2), the miner proposes
   `when started(map-updater,5000) then reclaim(m*s,768) cooldown 24`.
   * `m*s` is the least general glob that covers both idle donors (`map-tiles`, `media-thumbs`).
   * 768 MiB is what they held reclaimable.
   * 24 s is half the 48 s between the two incidents.

   The rule passes grammar, static safety and replay (2 of 2 incidents) and is deployed in shadow
   (ruleset 1, persisted on the target).
3. **Iteration 3.** memgov reports `rule_would_fire` 500 ms after map-updater's start. The incident
   follows 1586 ms later, so the agent records a hit. The supervisor promotes the rule (1 hit,
   0 false alarms, Wilson lower bound 0.207) and memgov accepts it as active: it has fired in shadow
   here (ruleset 2).
4. **Iterations 4 to 10.** The rule acts every time.

   | Step | Time after map-updater's start |
   |---|---|
   | rule fires | 499.4–500.8 ms |
   | both donors' verified releases acknowledged | 534.5–537.2 ms |
   | the burst first appears in a memgov sample | 1999–2500 ms |

   Free RAM bottoms out at 31.4 % instead of 20.5 %, and memgov never enters LOW. The agent reports
   each active firing as `no_incident` (7 of 7).

Totals: 3 of 10 iterations at LOW (35 499 ms), against 10 of 10 (118 497 ms) in the baseline. All 3
were the learning iterations.

**First attempt, kept because it found a defect** (`learn-20261209-145944-A-noplan`). The miner
then used a fixed 60 s cooldown. The burst recurred every 48 s, so after promotion the active rule
was still in cooldown at every other start: it acted in iterations 5, 7 and 9 (no LOW, 31.4 % free)
and missed 4, 6, 8 and 10 (LOW, 20.5 % free). That is 7 of 10 iterations at LOW, 82 998 ms. The
miner now derives the cooldown from the observed recurrence (commit c8a2db1); the run above uses
that version.

### rules: the learned ruleset alone, no agent, no supervisor, no PC

`learn-20261209-153001-rules` starts memgov with the knowledge base that run A left on the target
(`-r kb/ruleset.mgr`) and nothing else: no agent, no supervisor, no network.

| it | min free MiB (%) | LOW ms | CRIT ms | rule | credited MiB | fails |
|---:|---:|---:|---:|:---:|---:|---:|
| 1 | 2247 (31.5%) | 0 | 0 | fired | 747 | 0 |
| 2 | 2247 (31.5%) | 0 | 0 | fired | 757 | 0 |
| 3 | 2246 (31.5%) | 0 | 0 | fired | 768 | 0 |
| 4 | 2246 (31.5%) | 0 | 0 | fired | 768 | 0 |
| 5 | 2247 (31.5%) | 0 | 0 | fired | 768 | 0 |
| 6 | 2246 (31.5%) | 0 | 0 | fired | 768 | 0 |
| 7 | 2246 (31.5%) | 0 | 0 | fired | 768 | 0 |
| 8 | 2246 (31.5%) | 0 | 0 | fired | 768 | 0 |
| 9 | 2247 (31.5%) | 0 | 0 | fired | 756 | 0 |
| 10 | 2246 (31.5%) | 0 | 0 | fired | 768 | 0 |

0 of 10 iterations at LOW. The rule fired in all 10, 499.6–500.0 ms after the start. The ruleset
is a CRC-checked file, and memgov loads it as active, because the rule was validated on this target
before it was persisted. This is the autonomy the platform is built for: what was learned keeps
working on a target that has nothing else running.

### C: the same loop with the supervisor on the PC (no AI)

`learn-20261209-153946-C`: memgov-supervisor runs on the Windows PC (MinGW build) and reaches the
agent over `ssh root@qnx-amd.local memgov-agent --link`.

* Iterations 1–3 (learning): LOW for 11 999–12 000 ms each, minimum 1490–1507 MiB (20.9–21.2 %).
* After incident 2 the miner proposes the same rule, sized from this run's donors:
  `reclaim(m*s,729)`.
* In iteration 3 the rule fires in shadow, then it is promoted.
* Iterations 4–10: the rule fires every time, 729 MiB credited each time. The minimum is
  2198–2234 MiB (30.9–31.4 %), with no LOW.

Totals: 3 of 10 at LOW (35 499 ms). That is the same outcome as A: where the supervisor runs does
not change what is learned.

### D: the PC is lost after iteration 4

`learn-20261209-154924-D`: the same setup as C. After iteration 4 the harness kills the PC side, the
supervisor and its ssh link, with no goodbye. Iterations 5–10 then run with no supervisor anywhere.

* The rule was learned and promoted in iterations 1–3, as in C.
* When the link closed, the agent released the PC's lease. memgov logged `fallback`: "lease released
  by sup-pc (primary)", after 196 renewals, and returned to its own policy.
* Iterations 5–10: the rule kept firing (6 of 6, 720–726 MiB credited). Minimum 2203–2245 MiB
  (30.9–31.5 %), no LOW.

The validated rule lives in memgov and in the target's knowledge base, not in the supervisor, so
losing the network changes nothing for the incidents that were already learned. Learning a new rule
would wait until a supervisor is back. (The report's "fallback after" column for the `pc_lost`
marker has no meaning: that marker has no target timestamp.)
