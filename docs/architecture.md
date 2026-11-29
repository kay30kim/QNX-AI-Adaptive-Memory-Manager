# Architecture: memgov, a RAM policy service for QNX 8.0

Status: **proposed, not implemented**. Awaiting approval at the Phase 1 checkpoint (2026-11-29).
Every design choice here comes from [research.md](research.md).

## Goal

Keep critical processes running when other processes leak or spike, on one QNX 8.0 system, with
no kernel changes and no DDK. memgov does this by assigning every process a memory policy, enforcing
it with QNX's own primitives, warning cooperative processes, and recording everything for the host
tools that tune it.

## Overview

```mermaid
flowchart LR
    subgraph QNX["QNX 8.0 target"]
        K["procnto (kernel + process manager)<br/>RLIMIT_FREEMEM tiers, RLIMIT_DATA caps<br/>FREE_MEM / PRIVATE_MEM triggers<br/>PROCESS_CREATE / DEATH events"]
        subgraph MG["memgov (resource manager, /dev/memgov)"]
            O["Observer<br/>event-driven + 2 Hz sampler"]
            E["Policy engine<br/>classes, leak detector,<br/>pressure levels, guards"]
            A["Enforcer<br/>prlimit(), warnings, last-resort SIGTERM"]
            S["Stream<br/>NDJSON: samples, events, decisions"]
        end
        C["memgovctl<br/>stream / status / set"]
        W1["cluster (critical)"]
        W2["nav-cache (normal, libmemgov)"]
        W3["media-indexer (background, leaks)"]
        K -->|pulses| O --> E --> A -->|prlimit| K
        A -->|warning pulses| W2
        O --> S --> C
        C -->|devctl SET_POLICY| E
    end
    subgraph HOST["Windows host"]
        V["memgov-viewer<br/>live charts, record, replay"]
        OPT["Optimizer (pluggable)<br/>heuristic (default) / Claude API / local LLM"]
        G["Guards + decision log<br/>dry-run"]
        V --> OPT --> G
    end
    C <-->|"one persistent SSH session<br/>NDJSON out, JSON commands in"| V
    G -->|validated proposals| V
```

There are three layers, from fastest to slowest:

1. **Kernel tiers (`RLIMIT_FREEMEM`):** zero latency and nothing to fail. The reserve for critical
   processes holds even if memgov or the host dies.
2. **memgov rules:** caps, warnings and the leak detector run within micro- to milliseconds of a kernel trigger.
3. **Host optimizer:** runs every few seconds, only *proposes* class and bound changes, and is never
   in the real-time loop.

## Policy model: classes with bounded parameters

| Class | Typical process | `RLIMIT_FREEMEM` tier (default) | `RLIMIT_DATA` cap | Under pressure | Last resort |
|---|---|---|---|---|---|
| `critical` | cluster renderer | unlimited | none | informed only | never touched |
| `normal` | navigation cache | 900 (allocations fail above 90% system use) | optional, within `[min, max]` | warned at LOW | none |
| `background` | media indexer, logger | 750 (fails above 75%) | bounded; frozen at current usage when a leak is detected | warned first; frozen at LOW | `SIGTERM`, only if marked `killable` |

The tiers are a reserve ladder enforced by the kernel. On the 1 GiB VM (about 180 MiB used at idle):

- Background processes stop growing when the system reaches 768 MiB used.
- Normal processes stop at 921 MiB.
- The last ~100 MiB is left for critical processes.

The optimizer can move a tier only within its class's bounds: normal 850–950, background 600–850.

## memgov (QNX, C)

One process: a resource manager built on `dispatch_*` / `resmgr_*`, with a single-threaded dispatch loop.
Pulses from the kernel and from a timer arrive in that same loop, so the code needs no locks.

### Observer

- **System free memory, event-driven:** `procmgr_value_notify_add(FREE_MEM | TRIGGER_DOWN/UP)`
  sets level boundaries with hysteresis. LOW is entered below 25% free and left above 30%. CRITICAL is
  entered below 12% and left above 15%. Measured: the pulse arrives ~4 µs after the allocation that
  crosses the boundary, and the trigger repeats on every crossing.
- **Per-process growth, event-driven:** a `PRIVATE_MEM | TRIGGER_UP` trigger for each non-critical
  process, re-armed at current usage + step. A fast leak is seen as it happens, not at the next sample.
- **Process discovery:** `PROCESS_CREATE` / `PROCESS_DEATH` events with the pid in the pulse.
  The process name comes from `/proc/<pid>/exefile`, which needs root.
- **2 Hz sampler (timer pulse):** `procmgr_value_current()` for free memory and each tracked pid
  (~4.5 µs each), plus `/proc/vm/stats` once per tick (~30 µs). All values are exact integers in bytes,
  timestamped with `CLOCK_MONOTONIC` ns and numbered with a sequence number.
- **Self-cost:** every sample includes memgov's own CPU time (`CLOCK_PROCESS_CPUTIME_ID`) and private memory.

### Policy engine (portable C, unit-tested on the host)

The engine is a pure function, `decide(snapshot, config, state) -> actions[]`. It has no QNX calls,
so the same code is compiled with MinGW gcc for host unit tests and with qcc for the target.

- **Class assignment:**
  - By executable-name rules in the config, e.g. `cluster=critical` and `*indexer*=background`.
  - Unknown processes default to `normal`.
  - Can be overridden by `SET_POLICY`.
- **Leak detector:** a process grew ≥ G MiB within W s with no decrease, and it is not critical.
  The engine freezes it: `RLIMIT_DATA` = current usage + 1 MiB. This works on a running process
  because a limit below or at current usage is accepted and only blocks new growth (verified).
- **Pressure actions:**
  - LOW: warn all subscribers and freeze background processes at current usage.
  - CRITICAL: also freeze normal processes.
  - CRITICAL still present T s after the freezes: `SIGTERM` the largest `killable` background process.
- **Guards** (authoritative, and applied to every source including the host optimizer):
  - A protected list is never changed: `procnto`, `sshd*`, `io-sock`, `devc-*`, `memgov`, and every config-critical process.
  - Caps and tiers are clamped to the class bounds.
  - At most 2 changes per second in total, with a 5 s cooldown per process.
  - The `critical` class can only be assigned by config, never by a remote proposal.
- **Dry-run:** `--dry-run`, or a per-request flag, computes and logs "would apply" without calling `prlimit()` or `kill()`.
- **Every decision is logged:** `{t_ns, source: rules|host|manual, pid, action, old, new, reason, applied}`.

### Enforcer

- Calls `prlimit(pid, RLIMIT_FREEMEM, …)` and `prlimit(pid, RLIMIT_DATA, …)`. It needs
  `PROCMGR_AID_RLIMIT_PEER`, which root has by default.
- Sends warning pulses (`MsgDeliverEvent`) to subscribed clients. The pulse value carries level and sequence.
- Sends `SIGTERM` (`PROCMGR_AID_SIGNAL`), only to `killable` background processes.
- Measures latency for each decision: trigger pulse received → `prlimit()` returned.
- Privileges: memgov starts as root. It keeps only `RLIMIT_PEER`, `SIGNAL`, `PATHSPACE` and
  `XPROCESS_QUERY` with `procmgr_ability()` and locks them. Whether it can then drop to a non-root
  uid is still to be verified.

### API: `/dev/memgov`

| Call | Who | Purpose |
|---|---|---|
| `devctl DCMD_MEMGOV_SUBSCRIBE` (name, `sigevent`) | any process | Receive LOW / CRITICAL / OK warning pulses. The event is registered with `MsgRegisterEvent(ev, fd)`. |
| `devctl DCMD_MEMGOV_REPORT` (bytes released) | subscribers | Report cooperation; it appears in the stream |
| `devctl DCMD_MEMGOV_GET_STATUS` / `GET_POLICY` | any process | Level, totals, a process's class, tier and cap |
| `devctl DCMD_MEMGOV_SET_POLICY` (pid or name, class, cap, dry-run, reason) | root or the control group | Assign a policy; the guards apply |
| `read /dev/memgov` | any process | Human-readable status (`cat /dev/memgov`) |
| `read /dev/memgov/stream` | control group | Blocking NDJSON stream: one sample per tick, plus events and decisions |

Any process can be observed and limited. Processes that subscribe also get warnings and can cooperate.

## libmemgov (C)

A small `libmemgov.h` / `.c`:

- `memgov_open()`
- `memgov_subscribe(chid_or_coid, code)` returns the level through the pulse value
- `memgov_level()`
- `memgov_report(bytes)`
- `memgov_close()`

The demo workload `nav-cache` uses it to drop its cache at LOW.

## memgovctl (QNX CLI)

- `memgovctl status`: one snapshot.
- `memgovctl top`: text mode inside QNX, refreshed every 500 ms. This covers the "text mode in QNX" item cheaply.
- `memgovctl set <pid|name> <class> [cap]`.
- `memgovctl stream`: copies `/dev/memgov/stream` to stdout and accepts JSON commands on stdin. This is the host link.

## Host link: why SSH and not a new TCP port

Your brief proposed a TCP stream. I recommend a single persistent SSH session running `memgovctl stream`:

- **Security:** it is authenticated and encrypted for free. A new listening TCP port on a target that
  accepts policy commands would need its own authentication, which is a bad look for a safety-themed
  project and extra work.
- **Fit:** it reuses what already works. The dashboard already keeps one persistent SSH session
  (`GuestProbe`), and the VirtualBox host-only network reaches it.
- **Cost:** one `sshd-session` plus one small `memgovctl`, both measured and shown in the stream.
- **Versus today:** it replaces the file + SSH + 200 ms polling scheme, with no policy file and no
  per-change SSH command.
- **Swappable:** the protocol is NDJSON either way, so a TCP transport can be added later without
  changing the viewer.

Stream records (exact integers, bytes, ns):

```json
{"type":"sample","seq":812,"t_ns":405123456789,"total":1073278976,"free":885141504,"level":"ok","memgov":{"cpu_ns":1234567,"private":561152},"procs":[{"pid":1564697,"name":"cluster","class":"critical","private":34115584,"tier":null,"cap":null}]}
{"type":"event","t_ns":405123999000,"kind":"process_death","pid":1564697}
{"type":"decision","t_ns":405124000000,"source":"rules","pid":1600001,"action":"freeze","old_cap":null,"new_cap":210763776,"reason":"leak: +48 MiB in 5.0 s, no decrease","applied":true,"latency_ns":61000}
```

## memgov-viewer (Windows host)

The stack is open (see the questions). My recommendation:

- **Core:** Python 3, standard library only, with `asyncio` for the SSH transport, recorder, replay and optimizer runner.
- **UI:** a local web page served by the same process, using Server-Sent Events and one static HTML file
  with charts drawn on a canvas. It needs no npm build or CDN and works offline.
- **Why:** it is easy to unit test, matches the existing Python analysis scripts, and looks good in the video.

Features:

- **Live view:**
  - Total and free RAM, with the LOW and CRITICAL lines.
  - Each process's usage against its cap and tier.
  - Pressure level.
  - A timeline of policy decisions with their reasons.
- **Recording:**
  - `sessions/<UTC timestamp>-<name>/meta.json`: VM, versions, git commit, config, class table.
  - `stream.ndjson`: every record, plus the host receive time.
  - `samples.csv` export with exact values for the existing analysis scripts.
- **Replay:** `--replay <dir> --speed N`, with A/B sessions side by side.
- **Optimizer interface:** `propose(observation_window) -> [ {target, class, tier, cap, reason} ]`, with three backends:
  1. `heuristic`: deterministic, the default. It works like the on-target rules but tunes tiers
     and bounds over longer windows.
  2. `claude`: the Claude API, with the key from an environment variable. Model and SDK are chosen at
     implementation time from current Anthropic documentation.
  3. `openai-compatible`: one adapter that covers Ollama and LM Studio on Windows (both serve the
     OpenAI-style `/v1/chat/completions`), and also the OpenAI API if a key is given.
- **Safety:**
  - A proposal must be valid JSON and pass the host-side guards, which mirror memgov's.
  - It is then sent as `SET_POLICY` with its reason. memgov re-applies its own guards.
  - A timeout (3 s for the API, 10 s for local models), invalid output or an error falls back to `heuristic`.
  - Every proposal is logged with its source, the guard verdict and the reason.
  - `--dry-run` sends nothing.

## Demo workloads (QNX)

| Program | Class | Behaviour |
|---|---|---|
| `cluster` | critical | Every 16 ms it allocates and frees a frame buffer. It counts missed frames and `ENOMEM` failures. |
| `media-indexer` | background | Leaks N MiB/s until stopped |
| `nav-cache` | normal | Spikes like the AM workload. Subscribes with libmemgov and drops its cache at LOW. |

`memory-am` and `policy-am.py` stay as they are.

## A/B scenario and measurements

- **A, memgov off:** the leak consumes RAM until `cluster`'s per-frame allocation fails, giving
  missed frames or an exit.
- **B, memgov on:** the leak is frozen, `nav-cache` releases its cache, and `cluster` keeps its frame rate.

Both runs are recorded with the same seeds and durations, and the viewer replays them side by side.

Measured and reported:

- memgov CPU and RAM.
- Trigger-to-applied latency for each decision.
- End-to-end latency from the leaking allocation to the freeze. The workloads log their allocation
  times with the same `CLOCK_MONOTONIC`.
- Missed frames in A vs B.

## Tests

- **Host:**
  - Policy engine unit tests (C, MinGW gcc): classes, leak detector, hysteresis, guards, rate limit, dry-run.
  - Python tests for the guards, optimizer fallback and timeouts, recorder and replay.
- **VM (over SSH):** an integration script that:
  - starts memgov and the workloads;
  - asserts on the stream (freeze happens, critical stays up, guards reject a forbidden proposal, host disconnect is harmless);
  - stops everything.
- **One script:** `scripts/demo.ps1` builds, uploads, starts memgov as root, starts the workloads and
  the viewer, and records a session.

## Repository changes

Existing files that would change (to be confirmed before editing):

- `README.md`: the scope section says "control of arbitrary third-party processes" is out of the MVP, which no longer holds. Add build, run, record and replay instructions.
- `.gitignore`: add `sessions/`, but keep one example session under `docs/sessions/`.

New files:

- `src/memgov/`, `src/libmemgov/`, `src/memgovctl/`
- `src/demo/`
- `host/memgov-viewer/`, with one launcher in `src-host/` so the existing menu can start it
- `tests/`
- `scripts/demo.ps1`

## Milestones (deadline Dec 15, 14:00 EST)

| Date | Done when |
|---|---|
| Dec 1 | memgov observer + `/dev/memgov` + stream + `memgovctl stream`, checked against `pidin` as root |
| Dec 3 | Policy engine + guards + dry-run with host unit tests; enforcement; libmemgov; the three workloads |
| Dec 5 | Viewer: live view, recording, replay, heuristic optimizer |
| Dec 7 | Claude and local backends with timeouts and fallback; A/B script; `scripts/demo.ps1` |
| Dec 9 | Measurements, integration tests, recorded example session |
| Dec 11 | README, docs, 2–3 min demo script and video |
| Dec 12–14 | Buffer and submission checks |
