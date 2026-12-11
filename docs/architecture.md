# Architecture: memgov

Status: **implemented and tested** on QNX 8.0.0 x86_64 (VirtualBox VM). The research behind every
choice is in [research.md](research.md). What changed from the approved proposal is listed in
[Changes from the proposal](#changes-from-the-proposal).

## Overview

The original Studio mock-advisor ladder below remains available. The subsequent
[live advisor](advisor/live-advisor.md) is a separate dedicated runner that uses
the same solver/simulator, the strict OpenAI contract, new guarded QNX batch
commands and the existing lease fallback. Its real API and synthetic actuator
validation must not be conflated with the archived Studio performance results.

```mermaid
flowchart LR
    subgraph QNX["QNX 8.0 target"]
        K["procnto<br/>RLIMIT_FREEMEM tiers, RLIMIT_DATA caps<br/>FREE_MEM / PRIVATE_MEM triggers<br/>PROCESS_CREATE / DEATH events"]
        GD["memgov-guard<br/>restarts memgov, clears stale limits"]
        subgraph MG["memgov: resource manager at /dev/memgov (root, one dispatch loop)"]
            O["Observer<br/>kernel triggers + 2 Hz timer pulse"]
            E["Policy engine (memgov_policy.h)<br/>classes, leak detector, levels, guards, lease"]
            A["Enforcer<br/>prlimit(), MsgDeliverEvent(), SIGTERM"]
            S["Telemetry ring<br/>NDJSON samples, events, decisions"]
        end
        SF[("/dev/shmem/memgov.state<br/>journal of limits in force")]
        C["memgovctl stream --commands"]
        W["workloads: cluster, camera (critical)<br/>nav-cache, voice (normal)<br/>indexer, OTA, browser, ... (background)"]
        K -- "pulses" --> O --> E --> A -- "prlimit" --> K
        A --> SF
        GD -- "status probe (TimerTimeout)" --> MG
        GD -. "on crash/hang: clear" .-> SF
        A -- "warning pulses" --> W
        W -- "devctl REPORT" --> S
        O --> S -- "blocking read()" --> C
        C -- "devctl SET_PROC / SET_TIER / LEASE" --> E
    end
    subgraph HOST["Windows host: memgov-studio (Rust)"]
        L["SSH link"] --> ST["Store + recorder"]
        ST --> UI["Local web UI"]
        ST --> LAD["Fallback ladder"]
        LAD --> ADV["AI advisor slot<br/>(external process; mock for now)"]
        LAD --> SOL["MILP solver (HiGHS)<br/>warm-started by the grid search"]
        ADV & SOL --> SIM["30 s simulation: one judge for every plan"]
        SIM --> G["Host guards"] --> L
        LAD -- "lease heartbeat 1 s" --> L
        BAT["Scenario battery runner"] --> L
    end
    C <-- "one persistent SSH session" --> L
```

Four layers, from fastest to slowest; each one keeps working if every layer above it fails:

| Layer | Reacts in | When the layer above fails |
|---|---|---|
| Kernel tiers (`RLIMIT_FREEMEM` per class) | at the allocation itself | they stay in procnto |
| memgov rules (freeze, warn, terminate) | kernel pulse ~4 µs after the allocation; decision applied p50 62 µs, p99 492 µs | memgov runs without any host; on a lost lease it undoes the host's changes |
| memgov-guard | detects a hung or dead memgov in about 1.5–2 s, clears its limits in 0.1–5.3 ms (measured), restarts it ~0.25 s later | — |
| Host planning (advisor, then MILP solver) | every 5 s | the ladder steps down; memgov's lease expires after 3 s |

## The fallback ladder

Who decides memgov's policies at any moment, from the top:

| Level | Runs | Steps down when | Effect of stepping down |
|---|---|---|---|
| 1. AI advisor | an external process on the host (NDJSON on stdin/stdout); the AI itself is pending, `advisor-mock` stands in | no answer within 2 s, an invalid plan, the process exits | the solver plans alone |
| 2. MILP solver | a thread in memgov-studio with a 1.5 s deadline (HiGHS time limit 0.8 s) | deadline missed, error, panic | the studio releases the lease: memgov undoes the controller's tiers and caps at once |
| 3. memgov rules | memgov on the target, always on as the safety net | — (memgov hangs or dies) | memgov-guard clears every limit and restarts memgov |
| 4. plain QNX | procnto only, between a memgov failure and its restart (or for good after too many restarts) | — | — |

The ladder is in [`control.rs`](../host/memgov-studio/src/control.rs) (`Ladder`, `run_with_deadline`).
After a step down, the level above is probed after 10 s, then 20, 40, up to 80 s; a probe that
answers moves control back up. The studio itself can hang: if the controller stops, the 1 s lease
heartbeat stops too, and memgov falls back by itself 3 s later. A crashed studio or a dropped SSH link
has the same effect.

### The control lease

`DCMD_MEMGOV_LEASE {ms, holder, mode}` ([`memgov_api.h`](../src/memgov/memgov_api.h)). The studio sends
`lease 3000 holder=studio mode=<advisor|solver>` every second through the existing link; `memgovctl`
reports only grants, releases and errors, so renewals do not flood the telemetry.

- The lease state and the fallback are portable code in [`memgov_policy.h`](../src/memgov/memgov_policy.h)
  (`mg_lease_update`, `mg_lease_expired`, `mg_fallback`), unit-tested on the host and on the target.
- memgov checks expiry on every 500 ms tick. On expiry or release it puts the class tiers back to the
  configured values and removes every cap with reason `remote`. Caps memgov set itself (leak,
  pressure) stay. The next tick's rules re-apply tiers to every process.
- Every sample carries `"control":{"lease":..,"holder":..,"mode":..,"ms_left":..,"fallbacks":..}`; grants
  and fallbacks are `event` records (`kind` `lease` / `fallback`).

### Crash safety: the journal and memgov-guard

- **Limit ownership.** Before its first change to a process's `RLIMIT_DATA` or `RLIMIT_FREEMEM`, memgov
  reads the soft limit the process had (again if someone else changed it since). memgov never loosens
  it: a stricter limit the process already had stays in force, and every restore (uncap, lease fallback,
  clean exit, recovery) puts back exactly that value, not "unlimited" (`enforce()` in `memgov.c`).
- **The journal** ([`memgov_state.h`](../src/memgov/memgov_state.h), version 3) is
  `/dev/shmem/memgov.state` (RAM: it survives a crash of memgov, not a reboot). Each line is one limit:
  PID, process start time, program, the value memgov applied and the original. A save writes one slot
  with a header and a CRC32 (`pwrite()`; `rename()` is not supported in `/dev/shmem` on our image), and
  saves alternate between two slots, so a save torn by a crash leaves the previous record readable.
  A new limit is journaled before it is applied; a restored one leaves the journal after.
- **Identity.** A recovery restores an entry only if the same process still has memgov's value: same
  PID, same program (`/proc/<pid>/exefile`) and same start time (`DCMD_PROC_INFO`,
  [`memgov_proc.h`](../src/memgov/memgov_proc.h)). A PID reused by another process, or a limit someone
  else changed since, is left alone. On QNX an `exec` keeps the PID and the limits but gives a new start
  time, so the identity is read when a limit is applied and again when memgov sees the exec; a limit on a
  process that exec'd unseen stays (fail closed). An unreadable journal is reported and nothing is touched.
- On a clean stop memgov restores its limits and deletes the journal. After a `SIGKILL` or a crash it
  remains: the next memgov start (`recover_stale_limits`, event `stale_limits_cleared` with found,
  restored, gone, changed-since and damaged-slot counts) or memgov-guard restores the originals.
- [`memgov-guard`](../src/memgov/memgov_guard.c) starts memgov as its child and checks it every 500 ms:
  - **exited**: `waitpid()`;
  - **hung**: a `DCMD_MEMGOV_STATUS` request bounded by `TimerTimeout(_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY)`
    on a probe thread, plus a watchdog for a reply that never comes;
  - **stalled**: memgov answers but its telemetry sequence stops advancing.

  It then kills memgov if needed, restores the journaled originals (same rules as above) and restarts memgov with
  `-R "<what happened>"`, which appears in the new start event. After 3 restarts in 60 s it stays in
  plain mode. Its status is one JSON line in `/dev/shmem/memgov-guard.status`, which the studio reads
  when the link drops.

## memgov (QNX, C)

[`src/memgov/memgov.c`](../src/memgov/memgov.c). One process, one thread and one dispatch loop. Everything
arrives as a message or a pulse on the same channel, so there are no locks.

### Observer

| Input | QNX mechanism | Use |
|---|---|---|
| Free RAM crossing 25/30/12/15% | `procmgr_value_notify_add(PROCMGR_VALUE_FREE_MEM \| TRIGGER_DOWN/UP)`, registered pulse | Pressure levels with hysteresis, decided on the trigger itself |
| A managed process growing 16 MiB | `procmgr_value_notify_add(PROCMGR_VALUE_PRIVATE_MEM \| TRIGGER_UP, pid)`, re-armed on every pulse | Extra samples during fast growth |
| Private memory per process | `procmgr_value_current()` on a `SIGEV_NONE` handle (~4.5 µs per read) | 2 Hz samples, leak detector, freeze values |
| Process creation, death, contiguous allocation failure | `procmgr_event_notify_add()` with `SIGEV_MAKE_UPDATEABLE` (the PID arrives in the pulse) | Process table, with no `/proc` polling |
| Program name after `exec` | `/proc/<pid>/exefile`, re-read for 3 s after creation | Classification by executable name |
| Sampling | `timer_create()` pulse, 500 ms by default | Samples, periodic rules, lease expiry |

On a free-memory or growth trigger, memgov re-reads the private memory of the managed processes before
deciding, so that a freeze uses what the process holds at that moment.

### Policy engine

[`src/memgov/memgov_policy.h`](../src/memgov/memgov_policy.h) is portable C99 with no QNX calls. The
same code is compiled for the target and for the host unit tests.

`mg_decide(config, state, processes, now) -> actions[]`:

- **Tiers.** Each class gets its `RLIMIT_FREEMEM` tier: critical and unmanaged none, normal 900, background 750 (tenths of a percent of RAM).
- **Leak detector.** At least 32 MiB of growth over 5 s, no drop larger than 256 KiB, and every third of the window growing at least half as fast as the average. On detection the process is frozen (`RLIMIT_DATA` = current usage + 1 MiB); the leak freeze is sticky.
- **Pressure.** At LOW background processes are frozen at their current usage; at CRITICAL normal processes too. Pressure freezes are lifted when the level is OK again, after a cooldown that doubles on each new freeze of the same process (5, 10, 20, 40, 80 s).
- **Last resort.** CRITICAL for 3 s after freezing: `SIGTERM` to the largest `killable` background process.
- **Budgets.** A rule can give a normal or background process a memory budget
  (`rule=ota-adaptive:background:budget=2`, in MiB). memgov applies it as an `RLIMIT_DATA` cap when the
  process appears (cap reason `budget`). It is a ceiling: a pressure freeze can tighten it and releases
  back to it, a remote cap can only be lower, and a lease fallback restores it instead of removing it.
  Planners leave it alone. A process learns its budget with `DCMD_MEMGOV_POLICY` and can size its
  working set to fit (see the RAM-reduction benchmark in the README).
- **Grants.** A grant raises a budget for a while: the ceiling is `budget + grant` (`mg_budget()`), so
  freezes, remote caps and fallbacks all work against it, and when the grant ends the ceiling comes
  back down to the budget (a cap below usage: the process keeps its memory but cannot grow).

### Admission and verified reclaim

A budget is permission to use memory, not memory, and a freeze stops growth without giving anything
back. Cooperative processes can therefore ask before a large allocation and give memory back on request:

1. **Request** (`DCMD_MEMGOV_REQUEST`): `bytes` wanted beyond what the process holds, a useful minimum,
   a timeout (10 ms–10 s) and how long the grant lasts.
2. **Headroom**: free RAM above the reserve (`grant.reserve_pct`, 15–20% of RAM, above the CRITICAL
   level), minus what earlier grants promised and is not in use yet, so the same free RAM is never
   granted twice (`mg_headroom()`). If it covers the request, memgov grants at once.
3. **Reclaim**: otherwise memgov asks processes that declared idle memory (REPORT item `reclaimable`):
   background before normal, never critical, protected or waiting ones, at most 4. It delivers
   `MEMGOV_EVENT_RECLAIM` on their subscription and holds the requester's reply (`_RESMGR_NOREPLY`).
   A donor reads what is asked (`DCMD_MEMGOV_RECLAIM_INFO`), releases idle memory (the tile services
   `munmap()` whole tiles; never memory in use) or refuses, and acknowledges (`DCMD_MEMGOV_RECLAIM_ACK`).
4. **Verification**: memgov reads the donor's private memory at the acknowledgement and credits
   `min(acknowledged, observed drop)` (`mg_credit()`): neither the acknowledgement nor a `free()` proves
   that RAM came back. A late acknowledgement for a finished request is recorded as stale.
5. **Grant**: when every donor answered, or at the timeout, memgov grants what the headroom allows now,
   if it is at least the minimum (`mg_grant_size()`), replies with `MsgReply()` and raises a budgeted
   requester's ceiling. A process without a budget is not capped: the grant is permission, and the memory
   was made free for it. `bytes = 0` gives a grant back; grants also end at expiry or process exit.

Bounded: one request per process, 4 waiting, 16 grants. Events: `grant_request`, `reclaim_request`,
`reclaim_ack`, `reclaim_timeout`, `grant`, `grant_denied`, `grant_end`. What this does not cover:
processes that do not cooperate (they keep the limits above), shared memory (not in private
accounting, so never credited), and memory a process holds but cannot release.

`mg_remote_set_proc()` and `mg_remote_set_tier()` are the guarded entry points for every remote request
(planner or operator): protected processes are never changed; the critical class is assigned by
configuration only and a critical process is never capped or demoted; tiers are clamped to their class
bounds and caps raised to `cap.min`; 5 s cooldown per process; at most 2 remote changes per second;
dry-run.

### Enforcer

| Action | QNX call |
|---|---|
| Tier | `prlimit(pid, RLIMIT_FREEMEM, …)`. Needs `PROCMGR_AID_RLIMIT_PEER`, which root has. |
| Freeze / budget / unfreeze | `prlimit(pid, RLIMIT_DATA, …)`. A cap below current usage blocks growth, keeps existing memory, and allocations fail with `ENOMEM` (verified on our build). A cap above current usage is a budget. Never above the soft limit the process had; restores put that value back. |
| Reclaim request | `MsgDeliverEvent()` on the donor's subscription with the value `MEMGOV_EVENT_RECLAIM`; the requester's reply is held and sent later with `MsgReply()`. |
| Warning | `MsgDeliverEvent(rcvid, event)` with the event each subscriber registered with `MsgRegisterEvent(event, fd)`; the value carries the level. |
| Terminate | `kill(pid, SIGTERM)` |

Each decision is recorded with its source (`rules`, `solver`, `advisor`, `manual`, `fallback`), trigger,
old and new values, reason, applied flag, errno, and latency. With `-n` (dry-run) nothing is applied, but
everything is decided and recorded. On `SIGTERM` memgov restores every limit it set (unless `-k`).

### `/dev/memgov`

Defined in [`src/memgov/memgov_api.h`](../src/memgov/memgov_api.h) (API version 3).

| Message | Who | Purpose |
|---|---|---|
| `read()` | anyone | Status table (`cat /dev/memgov`) |
| `devctl DCMD_MEMGOV_STATUS` | anyone | Level, totals, tiers, sequence, memgov's pid, lease |
| `devctl DCMD_MEMGOV_SUBSCRIBE` | anyone | Receive level warnings as a pulse |
| `devctl DCMD_MEMGOV_REPORT` | subscribers | Report released bytes and counters, which go into the telemetry |
| `devctl DCMD_MEMGOV_SET_PROC` / `SET_TIER` | root (or `control_uid`) | Guarded policy changes |
| `devctl DCMD_MEMGOV_LEASE` | root (or `control_uid`) | Hold, renew or release the control lease |
| `devctl DCMD_MEMGOV_POLICY` | anyone | The caller's own policy: class, tier, budget, cap in force, grant, level. memgov re-reads the caller's name and applies its rules first, so a process that asks right after `exec` gets its real class. In dry-run budget and cap read 0 |
| `devctl DCMD_MEMGOV_REQUEST` | managed processes, for themselves | Admission: ask for memory before a large allocation; the reply may be held while other processes release memory (see above). In dry-run everything is granted and nothing enforced |
| `devctl DCMD_MEMGOV_RECLAIM_INFO` / `_ACK` | subscribers | What memgov asks this process to release, and what it released (or a refusal) |
| `devctl DCMD_MEMGOV_STREAM`, then `read()` | anyone | NDJSON telemetry. Reads block until new records exist (the reply is deferred with `_RESMGR_NOREPLY` and sent with `MsgReplyv()`). |

### Telemetry

Exact integers in bytes and `CLOCK_MONOTONIC` ns:

```json
{"type":"sample","seq":48,"t_ns":3774968964515,"total":1073278976,"free":880959488,"level":"ok","dry_run":false,"tiers":{"normal":900,"background":750},"memgov":{"pid":3059737,"cpu_ns":5252520,"private":3047424},"control":{"lease":true,"holder":"studio","mode":"solver","ms_left":2412,"fallbacks":0},"procs":[{"pid":3637278,"name":"media-indexer","class":"background","private":87785472,"cap":88834048,"cap_reason":"leak","tier":750,"leak":1,"protected":0}]}
{"type":"event","seq":75,"t_ns":25114163885953,"kind":"fallback","pid":0,"holder":"studio","mode":"solver","lease_ms":3000,"held_ms":41526,"renewals":40,"reason":"lease expired: no renewal from studio for 3426 ms","tiers_reverted":1,"caps_removed":2,"fallbacks":1}
{"type":"decision","seq":101,"t_ns":3935430522246,"source":"rules","trigger":"tick","action":"cap","pid":3637278,"name":"media-indexer","class":"background","old":0,"new":87785472,"reason":"leak: +86040576 bytes in 4275 ms and still growing; frozen at current usage","applied":true,"dry_run":false,"error":"","trigger_t_ns":3935430210678,"latency_ns":311568}
```

memgov keeps the last 256 records in a static ring (2 MiB, preallocated). The studio asks for that
backlog when it reconnects and drops the records it already has (by memgov pid and sequence), so the
start event of a memgov that memgov-guard restarted is never missed.

## libmemgov, memgovctl and the workloads

- [`libmemgov.h`](../src/libmemgov/libmemgov.h): header-only C client (`memgov_connect`, `memgov_wait`,
  `memgov_report`, `memgov_my_policy`, `memgov_request`, `memgov_set_reclaimable`,
  `memgov_reclaim_info`, `memgov_reclaim_ack`); harmless no-ops when memgov is not running.
- [`memgovctl`](../src/memgov/memgovctl.c): `status`, `top`, `limits <pid>`, `set-proc`, `set-tier`, `lease`,
  `fault hang-memgov|kill-memgov|resume-memgov` (demo fault injection), and `stream [backlog] [--commands]`,
  the host link.
- Workloads ([`src/demo/`](../src/demo/)): `cluster` (critical renderer, 60 fps; `--prealloc N`
  allocates its frame buffers before anything else and reuses them), [`tile-service`](../src/demo/tile_service.c)
  (elastic cache service, installed as `map-tiles` and `media-thumbs`: answers never depend on the
  cache, only the CPU per answer does; policies `static`, `adaptive`, `greedy`), `nav-cache`
  (cooperative cache), `mem-hog` (leak or burst) and [`memload`](../src/demo/memload.c), one pattern per
  process: `steady`, `periodic`, `sawtooth`, `randomwalk`, `step`, `leak`, `shm-leak`.
  [`scripts/deploy.ps1`](../scripts/deploy.ps1) installs them under use-case names (`camera-pipeline`,
  `voice-assistant`, `telemetry-logger`, `browser`, `map-updater`, `plugin-host`, `ipc-broker`), and
  [`config/memgov-battery.conf`](../config/memgov-battery.conf) gives each name its class.

## memgov-studio (Windows, Rust)

[`host/memgov-studio`](../host/memgov-studio). Dependencies: `serde_json` and `good_lp` with HiGHS (MIT,
built from source with CMake; `--no-default-features --features microlp` builds a pure-Rust fallback).
The HTTP server uses `std::net`, and the UI is a single HTML page embedded in the binary.

- **Link.** One persistent `ssh root@target memgovctl stream --commands`; it reconnects every 2 s and
  reads memgov-guard's status when the link drops.
- **Store and recorder.** Every record is kept and written exactly as received. Studio records
  (`optimizer`, `control`, `fault`, `scenario`, `command`, `link`, `guard`) go into the same stream with
  the target time.
- **Planning** ([`main.rs`](../host/memgov-studio/src/main.rs) `cycle`), every 5 s on the ladder above.
- **UI.** Live charts (system memory stacked by process with tier and level lines and control-event
  ticks; private memory and caps per process; cluster frames lost), the fallback ladder with a
  who-was-in-control timeline and fault buttons, the planner comparison, the scenario battery, the
  planner bench, the decision log, the process table, light and dark themes.
- **Tools.** `report` (exact comparison of sessions), `optimize` (the planners offline over a recording),
  `bench`, `battery`, `plms` (PLMS `rlimits` export), `advisor-mock`.

### Model, simulation and cost ([`optimizer.rs`](../host/memgov-studio/src/optimizer.rs))

- **Model per managed process:** current usage, slope over the last 10 s (least squares, never
  negative, and only if every third of the window grows, as in memgov's leak rule: a cache filled in one
  second is not a trend), peak in a 60 s window (a peak 32 MiB above now is expected to come back), cap
  and who set it. A process held at its cap keeps the trend it had before reaching it (its demand is
  censored by the cap, not gone), and a cap is only offered for removal once usage is below it.
- **Plan:** normal and background tiers, plus `RLIMIT_DATA` caps for some normal/background processes
  (freeze = current + 1 MiB; a larger cap is a budget; 0 removes a cap a controller set).
- **Simulation:** 30 s in 1 s steps; memory is granted in class order (critical, normal, background), each
  class up to its tier, as procnto does with `RLIMIT_FREEMEM`.
- **Reserve:** 128 MiB, raised to memgov's CRITICAL exit level + 16 MiB (170 MiB on 1 GiB) so a forecast
  error of a few MiB does not land the system in CRITICAL.
- **Cost:** 1000 × critical deficit + 50 × MiB·s below the reserve + 10 × normal deficit
  + 1 × background deficit + 0.25 × the class weight for memory a planned cap holds back + 2 per change
  + 0.05 per tier tenth-percent below its maximum. A plan is proposed only if it saves at least 10 and 5%.
- **Proposals** are ordered (caps from tightest, tier tightening, tier relaxing, cap removals) and pass
  the host guards (bounds; never protected, critical, unmanaged or memgov-capped targets; 15 s cooldown;
  2 per cycle), then memgov's guards.

### MILP solver ([`solver.rs`](../host/memgov-studio/src/solver.rs))

Why a MILP: the choice is discrete (one budget level per process, one tier per class), the effects add
up linearly (memory held, refused memory, reserve shortfall), and the number of combinations grows as
(options per process)^(processes). The grid search enumerates 2^k freezes with k ≤ 3; the MILP decides
a budget for every process at once. HiGHS is the strongest open-source MILP solver (MIT license, used by
SciPy and JuMP).

| Variables | Meaning |
|---|---|
| `y[p,k]` binary | process p gets budget option k: keep what it has, no cap, or current + 1/8/32/64/128/256 MiB (only options that bind within 30 s) |
| `x[c,j]` binary | class c gets tier j (25-step grid within the class bounds) |
| `o_c[t]` | memory class c is refused at time t because the system is above its tier: `min(G_c, max(0, U_c − tier_c))`, two binaries and big-M bounds per point |
| `u[t]`, `z[t]` | reserve shortfall and memory nobody can get (charged as critical) |

- `held[p,t] = Σ_k a[p,k,t]·y[p,k]` with `a = min(wanted, budget)` precomputed, so every term is linear.
- Tiers are checked against the whole system's use, as `RLIMIT_FREEMEM` does; normal allocations see
  what background held at the previous point, as in the simulation.
- 10 time points (the middle second of each 3 s block, weighted by 3); the plan is then scored second
  by second by the simulation. At 1 s resolution the MILP objective matches the simulation within 10%
  (unit test).
- HiGHS is warm-started with the grid search's best plan (a complete initial solution, including every
  auxiliary variable), so the MILP is never worse than the grid in its own model, and a time limit can
  only cut improvements. Binaries whose value the bounds already decide are not created.
- Time limit 0.8 s, MIP gap 0.5%, one thread. On the 8 preloaded bench cases: 1.4–370 ms when optimal;
  the 12- and 41-process cases stop at the gap or the time limit with a better plan than the grid.

### Advisor slot ([`advisor.rs`](../host/memgov-studio/src/advisor.rs))

- **Protocol.** One `{"type":"observation"}` line per cycle (models, tiers, bounds, reserve, horizon, cost
  weights, the rules a plan must follow); one `{"type":"plan","plan":{tier_normal, tier_background,
  caps:[{pid,cap}]},"explanation":"..."}` line back within 2 s.
- **Checks.** The plan is validated (bounds, only cappable processes, caps ≥ 4 MiB), scored by the
  simulation, and compared with the solver's plan: when the solver's is cheaper by more than 5% (and 10
  cost units) the solver overrules the advisor. Then the same host and memgov guards apply.
- **Advisors.** `memgov-studio advisor-mock` answers with the grid search and can be told to hang, so
  the slot, its deadline, the overruling and the fallback are exercised end to end. Any program that
  speaks this protocol is an advisor (`--advisor "<command>"`, or `--advisor-command <JSON argv>` for one
  user-triggered request per **Ask AI once** click). The OpenAI advisor
  ([`host/studio_openai_advisor.py`](../host/studio_openai_advisor.py), contract in
  [advisor-contract.md](advisor/advisor-contract.md)) is one such program; its measured results are in
  [multi-app-benchmark.md](advisor/multi-app-benchmark.md).

### Scenario battery ([`scenario.rs`](../host/memgov-studio/src/scenario.rs), [`scenarios/battery.json`](../scenarios/battery.json))

Each scenario lists its workloads (with arguments and start delays), its config, timed faults and
expectations on recorded metrics (`cluster_frames_lost_to_memory`, `min_free_bytes`, `time_critical_ns`,
`caps_by_process.<name>`, `failed_allocations.<name>`, `caps_by_class.<class>`, `control_fallbacks`,
`lease_fallbacks`, `memgov_restarts`, ...). Running one: stop leftovers, start memgov under memgov-guard
(dry-run for a baseline), wait until the link streams from the new memgov, record, start the workloads
as `qnxuser`, inject the faults on time, stop, copy the workload logs into the session, evaluate. The
battery is embedded in the executable and can be run from the UI or with `memgov-studio battery`.

A scenario can define its own modes as variants of a base mode (`baseline`, `rules`, `managed`), each
with its memgov config, workload variables and whether the expectations judge it; `ram-contract` judges
`plain`, `static` and `adaptive` with one service contract. `tools/experiments/ram-sweep.ps1` runs it at several
guest RAM sizes (the VM is reconfigured and rebooted for each, and what QNX reports is recorded), and
`memgov-studio capacity` finds the lowest size at which every run of each strategy met the contract,
keeping infrastructure errors apart from policy failures
([`capacity.rs`](../host/memgov-studio/src/capacity.rs)).

## Changes from the proposal

| Proposal | Implemented | Why |
|---|---|---|
| Python host viewer | Rust (`memgov-studio`) | Requested: something more efficient than Python |
| Claude, Codex and local-model backends | MILP solver + grid heuristic; the AI is an advisor slot with a mock | Requested: AI theoretical for now, a solver instead |
| Device nodes `/dev/memgov/{policy,stream,ctl}` | One node `/dev/memgov` with `devctl` modes | Simpler; `cat /dev/memgov` still works |
| Leak rule: "still growing in the last third" | Every third of the window must grow | On the target, a cache filled late in the window was frozen as a leak; a regression test covers it |
| — | Refresh usage on triggers; backoff on repeated freezes | Found on the target: freezes used 500 ms old usage, and a burst caused freeze/unfreeze cycles |
| — | Control lease, state file, memgov-guard | Requested fallback chain; also fixes "processes stay frozen if memgov is killed" |
| — | 8 KiB buffer for the start event | Found by the battery: a config with 11 rules overflowed the 1 KiB record |
| — | Sustained-growth slopes, censored demand at a cap, reserve above CRITICAL | Found by the battery: a 1 s cache fill read as 65 MiB/s; a leak held at its budget looked flat and the solver removed the cap; a 128 MiB reserve sits on the CRITICAL boundary |
| — | Exact limit ownership, journal v3, process identity | Engineering review: recovery set limits to unlimited instead of the original, and memgov-guard cleared limits by PID only |
| — | Admission requests and verified reclaim between processes | Engineering review: budgets and freezes alone cannot move memory from an idle process to one that needs it |
| — | At most 2 hung planner threads | Engineering review: a planner that kept missing its deadline left one thread behind each time |

## Tests

| Level | File | Covers |
|---|---|---|
| Engine, host and target | [`tests/memgov_policy_test.c`](../tests/memgov_policy_test.c) | Config, glob rules, classification, hysteresis, tiers, leak vs spike vs jump vs slow growth, pressure freeze and release, backoff, sticky leak caps, termination, every remote guard, lease grant/renew/expiry/release and fallback, budgets, grants, verified credit and headroom, the journal (format, torn slots, old format, restore rule) |
| Studio | `cargo test` (45 tests) | Simulation and grid search, MILP (quiet, leak, never worse than the grid, never caps critical or memgov-capped processes, objective vs simulation, 40 processes within the time limit), ladder (fail, probe, backoff), deadlines (hang, panic, error) and the hung-thread limit, advisor validation, scenario file and expectations, paired statistics, elastic services and the reclaim ledger, capacity analysis, bench, recorder exactness |
| Integration on the VM | [`scripts/test-memgov.ps1`](../scripts/test-memgov.ps1) | 48 checks over SSH, including lease expiry and release, crash recovery, memgov-guard, budgets and `DCMD_MEMGOV_POLICY`, original limits, PID reuse, torn journal, and admission with verified reclaim between two real processes |
| Scenarios on the VM | [`scripts/run-battery.ps1`](../scripts/run-battery.ps1) | 10 scenarios, recorded, checked, re-judged offline with `verify`; `--repeat N` for paired rounds |
| Minimum RAM | [`tools/experiments/ram-sweep.ps1`](../tools/experiments/ram-sweep.ps1) | `ram-contract` at several guest RAM sizes; `memgov-studio capacity` |

What each test measures, how it could pass wrongly and what guards against it: [test-audit.md](test-audit.md).
