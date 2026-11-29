# Architecture: memgov

Status: **implemented and tested** on QNX 8.0.0 x86_64 (VirtualBox VM). The research behind every
choice is in [research.md](research.md). The proposal approved on 2026-11-29 changed in four places
(see [Changes from the proposal](#changes-from-the-proposal)).

## Overview

```mermaid
flowchart LR
    subgraph QNX["QNX 8.0 target"]
        K["procnto<br/>RLIMIT_FREEMEM tiers, RLIMIT_DATA caps<br/>FREE_MEM / PRIVATE_MEM triggers<br/>PROCESS_CREATE / DEATH events"]
        subgraph MG["memgov: resource manager at /dev/memgov (root, one dispatch loop)"]
            O["Observer<br/>kernel triggers + 2 Hz timer pulse"]
            E["Policy engine (memgov_policy.h)<br/>classes, leak detector, levels, guards"]
            A["Enforcer<br/>prlimit(), MsgDeliverEvent(), SIGTERM"]
            S["Telemetry ring<br/>NDJSON samples, events, decisions"]
        end
        C["memgovctl stream --commands"]
        W1["cluster (critical)"]
        W2["nav-cache (normal, libmemgov)"]
        W3["media-indexer / ota-update (background)"]
        K -- "pulses" --> O --> E --> A -- "prlimit" --> K
        A -- "warning pulses" --> W2
        W1 & W2 & W3 -- "devctl REPORT" --> S
        O --> S -- "blocking read()" --> C
        C -- "devctl SET_PROC / SET_TIER" --> E
    end
    subgraph HOST["Windows host: memgov-studio (Rust)"]
        L["SSH link"] --> ST["Store + recorder<br/>stream.ndjson, system.csv, processes.csv"]
        ST --> UI["Local web UI"]
        ST --> OPT["Optimizer<br/>model + 30 s simulation over policy sets"]
        OPT --> G["Host guards"] --> L
    end
    C <-- "one persistent SSH session" --> L
```

There are three layers, from fastest to slowest:

| Layer | Reacts in | Survives if the layer above fails |
|---|---|---|
| Kernel tiers (`RLIMIT_FREEMEM` per class) | at the allocation itself | yes: they stay in procnto |
| memgov rules (freeze, warn, terminate) | kernel pulse ~4 µs after the allocation; decision applied p50 62 µs, p99 492 µs (managed run) | yes: memgov runs without any host |
| Host optimizer (tiers, predictive freezes) | every 5 s | yes: the rules and tiers keep working |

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
| Sampling | `timer_create()` pulse, 500 ms by default | Samples and periodic rules |

On a free-memory or growth trigger, memgov re-reads the private memory of the managed processes before
deciding, so that a freeze uses what the process holds at that moment.

### Policy engine

[`src/memgov/memgov_policy.h`](../src/memgov/memgov_policy.h) is portable C99 with no QNX calls. The
same code is compiled for the target and for the host unit tests. It provides:

`mg_decide(config, state, processes, now) -> actions[]`, which works as follows:

- **Tiers.** Each class gets its `RLIMIT_FREEMEM` tier: critical and unmanaged none, normal 900, background 750 (tenths of a percent of RAM).
- **Leak detector.**
  - A leak is at least 32 MiB of growth over 5 s, with no drop larger than 256 KiB, and every third of the window growing at least half as fast as the average.
  - On detection the process is frozen: `RLIMIT_DATA` = current usage + 1 MiB.
  - The leak freeze is sticky.
- **Pressure.**
  - At LOW: background processes are frozen at their current usage.
  - At CRITICAL: normal processes are frozen too.
  - Pressure freezes are lifted when the level is OK again, after a cooldown that doubles on each new freeze of the same process (5, 10, 20, 40, 80 s).
- **Last resort.** CRITICAL for 3 s after freezing: `SIGTERM` to the largest `killable` background process.

`mg_remote_set_proc()` and `mg_remote_set_tier()` are the guarded entry points for every remote request
(optimizer or operator). They enforce these rules:

- protected processes are never changed;
- the critical class is assigned by configuration only, and a critical process is never capped or demoted;
- tiers are clamped to their class bounds and caps are raised to `cap.min`;
- 5 s cooldown per process;
- at most 2 remote changes per second;
- dry-run.

### Enforcer

| Action | QNX call |
|---|---|
| Tier | `prlimit(pid, RLIMIT_FREEMEM, …)`. Needs `PROCMGR_AID_RLIMIT_PEER`, which root has. |
| Freeze / unfreeze | `prlimit(pid, RLIMIT_DATA, …)`. A cap below current usage blocks growth, keeps existing memory, and allocations fail with `ENOMEM` (verified on our build). |
| Warning | `MsgDeliverEvent(rcvid, event)` with the event each subscriber registered with `MsgRegisterEvent(event, fd)`; the value carries the level. |
| Terminate | `kill(pid, SIGTERM)` |

Each decision is recorded with its source, trigger, old and new values, reason, applied flag, errno, and
latency from trigger to applied. With `-n` (dry-run) nothing is applied, but everything is decided and
recorded. On `SIGTERM` memgov restores every limit it set (unless `-k`).

### `/dev/memgov`

Defined in [`src/memgov/memgov_api.h`](../src/memgov/memgov_api.h).

| Message | Who | Purpose |
|---|---|---|
| `read()` | anyone | Status table (`cat /dev/memgov`) |
| `devctl DCMD_MEMGOV_STATUS` | anyone | Level, totals, tiers, sequence |
| `devctl DCMD_MEMGOV_SUBSCRIBE` | anyone | Receive level warnings as a pulse |
| `devctl DCMD_MEMGOV_REPORT` | subscribers | Report released bytes and counters, which go into the telemetry |
| `devctl DCMD_MEMGOV_SET_PROC` / `SET_TIER` | root (or `control_uid`) | Guarded policy changes |
| `devctl DCMD_MEMGOV_STREAM`, then `read()` | anyone | NDJSON telemetry. Reads block until new records exist (the reply is deferred with `_RESMGR_NOREPLY` and sent with `MsgReplyv()`). |

### Telemetry

There are three record types, with exact integers in bytes and `CLOCK_MONOTONIC` ns:

```json
{"type":"sample","seq":48,"t_ns":3774968964515,"total":1073278976,"free":880959488,"level":"ok","dry_run":false,"tiers":{"normal":900,"background":750},"memgov":{"pid":3059737,"cpu_ns":5252520,"private":3047424},"procs":[{"pid":3637278,"name":"media-indexer","class":"background","private":87785472,"cap":88834048,"tier":750,"leak":1,"protected":0}]}
{"type":"event","seq":46,"t_ns":3774975807935,"kind":"process_exec","pid":3121176,"name":"memgovctl","class":"unmanaged","private":688128,"protected":1,"old_name":"sh"}
{"type":"decision","seq":101,"t_ns":3935430522246,"source":"rules","trigger":"tick","action":"cap","pid":3637278,"name":"media-indexer","class":"background","old":0,"new":87785472,"reason":"leak: +86040576 bytes in 4275 ms and still growing; frozen at current usage","applied":true,"dry_run":false,"error":"","trigger_t_ns":3935430210678,"latency_ns":311568}
```

memgov keeps the last 256 records in a static ring (2 MiB, preallocated), so a reader that connects late
can ask for a backlog.

## libmemgov and memgovctl

- [`libmemgov.h`](../src/libmemgov/libmemgov.h) is a header-only C client:
  - `memgov_connect()` creates a private channel, registers a pulse event on the memgov connection and subscribes;
  - `memgov_wait(timeout)` returns the new level when a warning arrives;
  - `memgov_report()` reports released bytes and counters.
- If memgov is not running, the calls are harmless no-ops.
- [`memgovctl`](../src/memgov/memgovctl.c) provides:
  - `status`;
  - `top`, a text view on the target;
  - `set-proc` and `set-tier`;
  - `stream [backlog] [--commands]`, which copies NDJSON to stdout and runs command lines from stdin. This is the host link. It ends with an `{"type":"end"}` record when memgov stops.

## memgov-studio (Windows, Rust)

[`host/memgov-studio`](../host/memgov-studio). Its only dependency is `serde_json`. The HTTP server uses
`std::net`, and the UI is a single HTML page embedded in the binary.

- **Link.** One persistent `ssh root@target memgovctl stream 0 --commands`, which reconnects every 3 s if it drops.
- **Store and recorder.**
  - Every record is kept and written exactly as received.
  - `system.csv` and `processes.csv` are derived from the samples, with exact integers.
  - Studio records (`optimizer`, `command`, `link`) go into the same stream with the target time.
- **UI.** Live charts (system memory stacked by process with tier and level lines, private memory and caps per process, cluster frames lost), the decision log, the process table, the optimizer panel, manual tier changes and freezes, and light and dark themes.
- **Replay.** `replay <session> --speed N` paces the stream by `t_ns`.
- **Optimizer.** [`src/optimizer.rs`](../host/memgov-studio/src/optimizer.rs) runs every 5 s:
  - It fits a model per managed process: current usage, slope over 10 s, peak in a 60 s window, and cap.
  - It simulates 30 s at 1 s steps for every policy set (normal tier 850–950 in steps of 25, background tier 600–850 in steps of 50, and freeze or not for up to 3 growing background processes). Memory is granted in class order up to each tier.
  - The cost is 1000 × critical deficit + 50 × MiB·s below the 128 MiB reserve + 10 × normal deficit + background deficit + 2 per change + 0.05 per tier tenth-percent below its maximum.
  - A plan is proposed only if it saves at least 10 cost units and 5%.
  - Proposals are ordered freezes, then tightening, then relaxing. They then pass the host guards (bounds, no protected, critical or unmanaged target, 15 s cooldown per target, 2 per cycle) and memgov's guards.
- **Tools.**
  - `report` compares sessions with exact numbers.
  - `optimize` runs the optimizer offline over a recording.
  - `plms` exports the tuned classes as PLMS `rlimits` lines.

## AI advisor design (not implemented)

The optimizer is the reference "advisor". An AI advisor (Claude API or a local model through Ollama or
LM Studio) would plug in at the same point, and the safety envelope would not change:

1. **Input.** The `Observation` the optimizer already builds: process models, tiers, bounds and level, serialized as compact JSON.
2. **Output.** The same `Proposal` list: `set-tier` and `set-proc` lines, each with a reason. It is parsed strictly, and anything else is discarded.
3. **Off the real-time path.** It runs on the host, at most every few seconds, with a timeout (for example 3 s for an API, 10 s for a local model). On a timeout, error or invalid output, the deterministic optimizer's proposal is used instead.
4. **Same guards.** Host guards, then memgov's guards. The AI can never touch protected or critical processes or leave the class bounds, and every proposal is logged with its source and verdict. Dry-run is available.
5. **Evaluation.** Use `memgov-studio optimize` over recorded sessions to compare the AI's proposals with the optimizer's, offline and repeatably, before any of them is sent live.

## Changes from the proposal

| Proposal | Implemented | Why |
|---|---|---|
| Python host viewer | Rust (`memgov-studio`, one dependency) | Requested: something more efficient than Python |
| Claude, Codex and local-model backends | Deterministic predictive optimizer; AI kept as the design above | Requested: AI theoretical for now |
| Device nodes `/dev/memgov/{policy,stream,ctl}` | One node `/dev/memgov` with `devctl` modes | Simpler; `cat /dev/memgov` still works |
| Leak rule: "still growing in the last third" | Every third of the window must grow | On the target, a cache filled late in the window was frozen as a leak; a regression test now covers it |
| — | Refresh usage on triggers; backoff on repeated freezes | Found on the target: freezes used 500 ms old usage, and a burst caused freeze/unfreeze cycles |

## Tests

| Level | File | Covers |
|---|---|---|
| Engine, host and target | [`tests/memgov_policy_test.c`](../tests/memgov_policy_test.c) | Config parsing and validation, glob rules, classification, hysteresis, tiers, leak vs spike vs jump vs slow growth, pressure freeze and release, backoff, sticky leak caps, termination, every remote guard |
| Studio | `cargo test` | Optimizer behaviour (relax when quiet, contain growth, protect the reserve, never trade critical demand), proposal order, host guards, NDJSON parsing, recorder and CSV exactness, store paging, UTC stamps, percentiles |
| Integration on the VM | [`scripts/test-memgov.ps1`](../scripts/test-memgov.ps1) | 18 checks over SSH |
| End to end | [`scripts/demo.ps1`](../scripts/demo.ps1) | A/B scenario with recorded sessions |
