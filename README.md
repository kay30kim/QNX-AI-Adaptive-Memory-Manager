# memgov: RAM policies for QNX 8.0

**memgov keeps the processes that must not fail running when other processes leak or spike memory,
and keeps doing it when its own controllers fail.**

It is a resource manager on QNX 8.0 (`/dev/memgov`) that:

- gives every process a memory class;
- enforces it with QNX's own primitives (`RLIMIT_FREEMEM` tiers, `RLIMIT_DATA` caps and budgets, procmgr memory triggers);
- lets cooperative processes ask for memory before a large allocation, and takes idle memory back from
  others to make room, crediting only what their private memory really dropped (**verified reclaim**);
- streams every decision, with its reason and latency, to **memgov studio**.

memgov studio is a Windows tool that shows the system live, records and replays sessions, and plans
policies on a **fallback ladder**: an AI advisor slot, then a **MILP solver (HiGHS)** that gives every
process a RAM budget for the next 30 s, then memgov's own rules, then plain QNX. If a level hangs or
fails, control steps down within seconds; **memgov-guard** restarts memgov itself and puts back the
original limit of every process it touched. A preloaded **scenario battery** of ten automotive scenarios
runs on the target and checks itself, and a **capacity sweep** measures the smallest guest RAM each
strategy needs for the same work: **512 MiB with memgov instead of 768 MiB with fixed budgets (33% less)**. Nothing in the kernel is changed, and no DDK is used.

![memgov studio during the managed cockpit run](docs/img/memgov-studio.png)

For an interactive VM, manually started applications and this live dashboard,
follow the [manual demo guide](docs/manual-demo.md). It includes baseline/managed
scenario runs and an explicit **Ask AI once** button; starting Studio never
automatically calls a paid API. The Windows launcher uses the pure-Rust microlp
solver, so it does not require a C++ HiGHS build.

## Results

All numbers are exact values from sessions recorded on the same QNX 8.0 VM (1 GiB of RAM); the
sessions, reports and battery output are in [docs/sessions/](docs/sessions/).

### Digital cockpit, A/B

`cluster` (critical, 60 fps) needs a 4 MiB frame buffer every frame; `nav-cache` spikes to 160 MiB every
8 s; `media-indexer` leaks 20 MiB/s; at 25 s `ota-update` asks for 600 MiB at once.

| | memgov observing only (dry-run) | memgov enforcing, solver planning |
|---|---|---|
| Cluster frames lost to memory (allocation failed) | **1,774** of 3,570 | **0** of 3,574 |
| Minimum free RAM | 0.3 MiB (315,392 B) | 236.8 MiB (248,336,384 B) |
| Time at CRITICAL (< 12% free) | 33.0 s | 0.0 s |
| Leaking process | grew to 583.7 MiB | frozen at 84.7 MiB by memgov's leak rule, 4.0 s after it started |
| OTA download buffer | 327.2 MiB, then allocations failed | 481.5 MiB, then held at the LOW level |
| memgov CPU / RAM | 0.091% of one core / 3.0 MiB | 0.114% of one core / 3.0 MiB |
| Reaction latency (kernel trigger to limit applied), p50 / p99 | 31 / 60 µs (would-be) | 44 / 267 µs |
| All decisions incl. tier assignments that wait for the 500 ms tick, p50 / p99 | 39 / 4511 µs | 202 / 4708 µs |
| Late frames (timing, see below) | 54 | 124 |

Full report: [docs/sessions/report.md](docs/sessions/report.md).

Late frames (a frame ending after its 16.7 ms deadline) are timing, not memory: the cluster alone on
the VM already shows about one per second. They rise in the managed run once the OTA buffer holds RAM
at 75% use (51 before 25 s, 83 after, in an earlier identical run): allocating and touching 4 MiB per frame gets slower
when free RAM is low. In the baseline half of the frames fail at once, so they cannot be late. A
production cluster would preallocate its frame buffers.

### Scenario battery

`scripts\run-battery.ps1` ([scenarios/battery.json](scenarios/battery.json)). Each scenario restarts
memgov under memgov-guard, records a session, injects its faults and checks its expectations against the
recorded numbers.

| Scenario | What it checks | Result | Recorded numbers |
|---|---|---|---|
| `cockpit` (baseline + managed) | the A/B above | **PASS** | 1,774 → 0 frames lost; 33.0 → 0 s at CRITICAL |
| `slow-leak` (rules only + managed) | `hmi-app` (normal) leaks 5 MiB/s, below memgov's leak detector | **PASS** | rules only: 16.5 s at CRITICAL, min free 121.6 MiB; with the solver: 0.0 s, min free 168.1 MiB, 2 solver budgets |
| `bursty-apps` | nothing leaks; nav-cache, voice assistant and browser spike | **PASS** | 0 caps, voice assistant 0 failed allocations, min free 339.2 MiB |
| `ota-under-load` | 300 MiB map update + 450 MiB OTA while camera and browser hold memory | **PASS** | 0 s at CRITICAL, camera 0 failed allocations, min free 257.4 MiB |
| `slow-growth` | a logger growing 3 MiB/s legitimately | **PASS** | never capped, 0 failed allocations |
| `shm-gap` | a 20 MiB/s leak through shared memory | **PASS** | invisible to accounting (0.6 MiB private while holding 564 MiB of shared memory); not stopped by `RLIMIT_DATA`; stopped by the background `RLIMIT_FREEMEM` tier at 75% use; min free 251.9 MiB |
| `fallback-drill` | advisor, solver, studio and memgov fail in turn | **PASS** | 2 ladder fallbacks and 2 recoveries; 2 memgov lease fallbacks (released, expired); hung memgov restarted by memgov-guard, 5 limits cleared in 5.3 ms; 0 frames lost |
| `ota-footprint`, `ota-budget` | the same OTA image verified with a smaller buffer (program design; memgov budget) | **PASS** | same bytes and CRC; 6.98x less private RAM under the 2 MiB budget |
| `ram-contract` (plain, static, adaptive) | one service contract for three memory strategies | **PASS** at 1 GiB in all three | see "Smallest RAM for the same work" for 768 → 512 MiB |

Each row of the first seven links to a recorded session in [docs/sessions/battery/](docs/sessions/battery/)
(`stream.ndjson`, exact CSVs, `scenario.json` with the checks, workload logs). **Final validation with
the submission binaries (2026-11-30): 10/10 scenarios PASS, 12 judged runs**
([summary](docs/sessions/battery-validation/battery.md), raw sessions in
`docs/sessions/battery-validation/validation-sessions.zip`).

### Bare metal (Huawei laptop, 7122 MiB)

The same binaries and scripts on a physical Ryzen 5 3500U laptop booted from USB: **48/48 integration
checks and 10/10 battery scenarios PASS** (12 judged runs). The pressure scenarios scale their sizes with RAM
(x6.95; see *Bare metal and other RAM sizes*). In the cockpit A/B the cluster lost **1,733 of 3,600** frames
to memory without enforcement and **0** with memgov. Time at CRITICAL fell from 33.0 s to 0, and no frame
was late in either run. Evidence and the differences from the VM are in
[docs/sessions/baremetal-huawei/](docs/sessions/baremetal-huawei/). The same USB image in QEMU (2 GiB,
x1.99) also passed 48/48. Its cockpit A/B lost 1,576 frames without memgov and 0 with it
([docs/sessions/qemu-usb-image/](docs/sessions/qemu-usb-image/)).

### Smallest RAM for the same work: 768 → 512 MiB

Two elastic services (`map-tiles`, `media-thumbs`) each need a 192 MiB cache, at different times; the
critical `cluster` preallocates its frame buffers before anything else. Every strategy runs the same
binaries and the same open-loop work: 750 requests, and the same answers in all 26 runs (one checksum
per service). One contract judges them all: every request answered, mean CPU per answer at most 0.5 ms
(a cache miss costs about 4 ms), no frame lost to memory, never CRITICAL, nothing killed, no reclaim
credited beyond what was released. For each size the VM was reconfigured and rebooted
(`scripts\ram-sweep.ps1`), with two counterbalanced rounds.

| Guest RAM (QNX reports) | plain QNX (memgov observes) | fixed budgets for each peak | memgov grants + verified reclaim |
|---|---|---|---|
| 1024 MiB (1023.6) | PASS 2/2 | PASS 2/2 | PASS 2/2 |
| 768 MiB (767.6) | PASS 2/2 | PASS 2/2 | PASS 2/2 |
| 640 MiB (639.6) | FAIL 0/2: 37–39 s at CRITICAL | FAIL 0/2: 39 s at CRITICAL | **PASS 2/2** |
| 512 MiB (511.6) | not run | FAIL 0/2: 40 s at CRITICAL, 14–24 ms CPU per answer | **PASS 2/2** |
| 448 MiB (447.6) | not run | FAIL 0/2 | FAIL 1/2 (1.1–1.3 ms CPU per answer; never CRITICAL) |

**Smallest RAM that met the contract in every run: 768 MiB with fixed budgets, 512 MiB with memgov,
33.3% less guest RAM for the same work.**

Per memgov run at 512 MiB:
- **RAM:** peak RAM in use was 435 MiB; the fixed budgets needed 585 MiB at 768 MiB.
- **Grants:** 10, of which 8 came after the idle service released memory.
- **Reclaim credit:** 1,128–1,168 MiB credited per run, exactly what was acknowledged and observed; over-credit 0.
- **Timing:** a reclaim was answered in 127–148 ms (p50); a grant waited at most 166 ms. There were no timeouts and no refusals.
- **Cost:** memgov used 0.30% of one core, and no frame was lost to memory.

What this is not:
- **Real hardware.** It is one VirtualBox VM.
- **Simultaneous peaks.** The demand alternates by design: memgov exploits that the peaks do not
  overlap, and two services busy at the same time would not fit either way.
- **Non-cooperative processes.** Both services cooperate.

The evidence is in [docs/sessions/ram-sweep/](docs/sessions/ram-sweep/):
- [capacity.md](docs/sessions/ram-sweep/capacity.md);
- per size, `vm.json` and the battery results;
- all 26 raw sessions in `ram-sweep-sessions.zip`.

`memgov-studio verify` re-judges the raw sessions to the same verdicts.

### Less RAM for the same work: x → x/y

Three different things can make a system use less RAM. The battery measures each one separately, with
the work done checked (same bytes and CRC, same frames), so a saving is never reported without what it
cost:

| Benchmark | What causes the saving | Same work? | Result (QNX private RAM, exact bytes) |
|---|---|---|---|
| `ram-contract`, capacity sweep (above) | **memgov.** Grants move an idle service's verified-released cache to the busy one | yes: 750 requests, same checksums in all 26 runs | smallest guest RAM 768 → 512 MiB (**33.3% less**); peak RAM in use 585 → 435 MiB |
| `ota-budget`, 4 paired rounds | **memgov.** The same budget-aware verifier asks memgov for its policy (`DCMD_MEMGOV_POLICY`); without enforcement it gets no budget and buffers the whole 8 MiB image, with memgov its rule gives it 2 MiB and it sizes its buffer to fit | yes: 8,388,645 bytes, CRC 3953109707, every round | 8,949,760 → 1,282,048 B, **6.98x less**, identical in 4/4 rounds; service time 20.3 → 16.0 ms (median, VM noise) |
| `cockpit`, A/B | **memgov.** The leak is frozen and the OTA burst held at LOW | more: on-time frames 48.8% → 96.5% | peak RAM of normal + background processes 821 → 583 MiB (**1.41x**), peak RAM in use 1,023 → 787 MiB |
| `ota-footprint`, 4 rounds | **the program's design** (whole buffer vs 256 KiB stream); memgov only measures it | yes: same bytes and CRC | 8,949,760 → 823,296 B (10.87x), identical in 4/4 rounds |

`ota-footprint` is kept as an instrument check: two processes with known buffers are measured to the
byte. The memgov results are `ota-budget` and the cockpit. To keep working on RAM reduction, add a
scenario with a `paired` block (metric, `better: lower`, `min_factor`, companion metrics in `also`) and
run it with `--repeat`; see [docs/test-audit.md](docs/test-audit.md).

### Planner bench

`memgov-studio bench` scores every planner's plan with the same 30 s simulation (lower cost is better;
full table in [docs/sessions/bench.md](docs/sessions/bench.md)). The MILP is warm-started with the grid
search, so it is never worse; it wins when a budget beats a freeze or when several processes grow at once.

| Case | Current policy | Grid search | MILP (HiGHS) | MILP time |
|---|---|---|---|---|
| A background leak at 20 MiB/s | 4,167.5 | 2,323.5 | **789.0** | 88 ms, optimal |
| Map update and browser growing 8 MiB/s each | 4,992.5 | 1,851.0 | **1,382.0** | 398 ms, optimal |
| 12 processes, some growing | 59,541.0 (reserve broken) | 30,641.8 | **8,339.8** | 411 ms, 0.5% gap |
| 41 processes, many growing | 261,478.5 | 260,083.8 | **220,913.3** | 0.83 s, time limit |
| Nothing grows | 7.5 | 4.0 | 4.0 | 1.9 ms, optimal |

## The problem

QNX 8.0 has no answer for memory overload between processes. We checked this against the SDP 8.0 docs
and on the target; see [docs/research.md](docs/research.md).

- **All memory is wired.** `malloc()` takes physical RAM at once and `MAP_LAZY` is ignored. A leak
  consumes real RAM the moment it allocates.
- **No OOM killer, no pressure levels.** Whoever allocates next gets `ENOMEM`, and that can be the
  instrument cluster.
- **No memory cgroups.** There are only per-process limits, plus a crude system-wide tier
  (`RLIMIT_FREEMEM`) that nothing manages.
- **No history.** `pidin` and `/proc/vm/stats` are snapshots, and per-process `/proc` files are root-only.

QNX answers interference *between* VMs with its hypervisor. memgov covers interference *inside* one
QNX system: a mixed-criticality cockpit, a robot or a medical device where critical and best-effort
processes share one RAM pool.

## What we built

| Part | Runs on | What it does |
|---|---|---|
| [`src/memgov/memgov.c`](src/memgov/memgov.c) | QNX 8.0 (root) | Resource manager at `/dev/memgov`: observes, decides, enforces, streams NDJSON; admission and verified reclaim; control lease; exact limit ownership |
| [`src/memgov/memgov_guard.c`](src/memgov/memgov_guard.c) | QNX 8.0 (root) | Supervisor: detects a dead, hung or stalled memgov, restores the original limits it left behind, restarts it |
| [`src/memgov/memgov_policy.h`](src/memgov/memgov_policy.h) | QNX and host | Portable policy engine: classes, leak detector, pressure levels, budgets and grants, guards, lease and fallback |
| [`src/memgov/memgov_state.h`](src/memgov/memgov_state.h), [`memgov_proc.h`](src/memgov/memgov_proc.h) | QNX and host / QNX | Journal of limits in force (CRC, two slots, original values) and process identity (PID, program, start time) |
| [`src/memgov/memgovctl.c`](src/memgov/memgovctl.c) | QNX 8.0 | CLI: `status`, `top`, `limits`, `stream` (host link), `set-proc`, `set-tier`, `lease`, `fault` |
| [`src/libmemgov/libmemgov.h`](src/libmemgov/libmemgov.h) | QNX 8.0 | Client library: pressure warnings, own policy, admission requests, reclaim requests and acknowledgements |
| [`src/demo/`](src/demo/) | QNX 8.0 | Workloads: `cluster`, `tile-service` (elastic), `nav-cache`, `mem-hog`, `ota-verify`, and `memload` (7 RAM patterns) installed as automotive use cases |
| [`host/memgov-studio/`](host/memgov-studio/) | Windows | Rust: live UI, fallback ladder, MILP solver, advisor slot, scenario battery, capacity analysis, bench, record/replay, `report`, `verify`, PLMS export |
| [`scenarios/battery.json`](scenarios/battery.json) | — | 10 preloaded scenarios with workloads, timed faults and expectations |
| [`src/agent/memgov_agent.c`](src/agent/memgov_agent.c) | QNX 8.0 (root) | memgov-agent: evidence (accounting identity, `/dev/shmem` owners, orphan candidates), incidents, deterministic investigator, knowledge base, rule outcomes, protocol endpoint (`--link`) |
| [`src/supervisor/memgov_supervisor.c`](src/supervisor/memgov_supervisor.c) | QNX or Windows (same C) | memgov-supervisor: fenced lease client (primary/standby/observer), forecaster, planner, rule miner, verification pipeline, AI gate and providers |
| [`src/memgov/memgov_rules.h`](src/memgov/memgov_rules.h) | QNX and host | Learned-rule language: parser, evaluator, target-side activation guard and demotion |
| [`src/tools/memgov_learn_report.c`](src/tools/memgov_learn_report.c) | Windows | Exact per-iteration metrics of a learning run |

### How it uses QNX

Every item below is in the code; the file and function are given so reviewers can check them.

- **Resource manager and message passing.**
  - `/dev/memgov` is registered with `resmgr_attach()`, with custom `io_read` and `io_devctl` handlers (`memgov.c`: `main`, `mg_read`, `mg_devctl`).
  - The telemetry stream is a blocking `read()` that is replied to later with `MsgReplyv()` (`stream_reply`).
  - All inputs arrive in one dispatch loop (`dispatch_block`/`dispatch_handler`), so the service needs no locks.
  - The control lease is a `devctl` (`DCMD_MEMGOV_LEASE`); its expiry is checked on the timer pulse (`on_tick_work`, `lease_fallback`).
  - An admission request (`DCMD_MEMGOV_REQUEST`) that must wait for other processes to release memory is held with `_RESMGR_NOREPLY` and answered later with `MsgReply()` (`grant_request`, `grant_finish_held`).
- **Kernel memory triggers.**
  - `procmgr_value_notify_add(PROCMGR_VALUE_FREE_MEM | TRIGGER_DOWN/UP)` sets the pressure-level boundaries (`arm_level_triggers`).
  - `PROCMGR_VALUE_PRIVATE_MEM | TRIGGER_UP` catches fast growth in each process (`arm_grow`).
  - `procmgr_value_current()` gives exact private memory per PID (`value_now`).
- **Process events.** `procmgr_event_notify_add(PROCMGR_EVENT_PROCESS_CREATE / _DEATH / _CONTIG_ALLOC_FAIL)`
  with `SIGEV_MAKE_UPDATEABLE`, so the pulse carries the PID (`arm_process_events`).
- **Registered events and pulses.** `MsgRegisterEvent(…, SYSMGR_COID)` for kernel events, `pulse_attach()`,
  and a `timer_create()` pulse for 2 Hz sampling (`make_pulse`, `start_timer`).
  - Clients register their warning event on their memgov connection and memgov delivers it with `MsgDeliverEvent()` (`libmemgov.h`: `memgov_connect`; `memgov.c`: `notify_subscribers`). The same event, with the value `MEMGOV_EVENT_RECLAIM`, asks a donor to release memory (`grant_ask_donors`).
- **Resource limits on other processes.**
  - `prlimit()` with `PROCMGR_AID_RLIMIT_PEER` sets `RLIMIT_FREEMEM` class tiers, which the kernel enforces at allocation time, and `RLIMIT_DATA` caps and budgets (`enforce`). memgov reads each process's own soft limit first, never loosens it and restores exactly that value.
  - We verified on the target that a cap at or below current usage freezes growth without killing (research finding 4).
- **Kernel timeouts for supervision.** memgov-guard bounds its status `devctl()` with
  `TimerTimeout(_NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY)`, so a stopped memgov is detected in exactly the
  timeout; it starts memgov with `posix_spawn()` (`memgov_guard.c`: `probe_thread`, `spawn_memgov`).
- **RAM-backed journal and process identity.** Limits in force, with each process's original values,
  are journaled in `/dev/shmem/memgov.state` (CRC32, two alternating slots, written before a limit is
  applied). A recovery restores an entry only on the same process: PID, program and start time from
  `DCMD_PROC_INFO` on `/proc/<pid>/ctl` (`memgov_state.h`, `memgov_proc.h`).
- **Priorities.** memgov and the cluster run with `SCHED_RR`/`SCHED_FIFO` priorities (`pthread_setschedparam`).
- **Build.** qcc / `gcc_ntox86_64` from SDP 8.0 ([`scripts/build-qnx.ps1`](scripts/build-qnx.ps1)).
- **Launch-time policies.** `memgov-studio plms` exports the tuned classes as PLMS `rlimits` lines
  ([example](docs/sessions/plms-rlimits.txt)).

### Policy model: classes with bounded parameters

| Class | Example | Kernel tier (`RLIMIT_FREEMEM`) | Cap (`RLIMIT_DATA`) | Under pressure |
|---|---|---|---|---|
| critical | `cluster`, `camera-pipeline` | none | never | never touched |
| normal | `nav-cache`, `voice-assistant`, `hmi-app` | 90% (planner: 85–95%) | budget from its rule or the planner (a rule budget is a ceiling); frozen if it leaks or at CRITICAL | warned; frozen at CRITICAL |
| background | `media-indexer`, `ota-update`, `browser`, ... | 75% (planner: 60–85%) | budget from its rule or the planner (a rule budget is a ceiling); frozen when it leaks or at LOW | frozen; `SIGTERM` if `killable` and CRITICAL persists |
| unmanaged / protected | system daemons, `sshd` | untouched | never | observed only |

Classes come from executable-name rules ([`config/memgov-battery.conf`](config/memgov-battery.conf)).

- **Leaks.** At least 32 MiB in 5 s, never dropping, and every third of the window growing. Spikes and one-off jumps are not leaks.
- **Pressure levels.** LOW below 25% free and back above 30%; CRITICAL below 12% and back above 15%.
- **Unfreezing.** Each new freeze of the same process doubles its wait before unfreezing.
- **Guards.** Every request goes through the same guards: protected processes are never changed; the critical class is set by configuration only; tiers stay within their bounds; 5 s cooldown per process; at most 2 remote changes per second; dry-run.
- **Admission and grants.** A grant raises a budget for a while (ceiling = budget + grant). memgov
  grants from free RAM above the reserve (`grant.reserve_pct`), minus what earlier grants promised and is
  not used yet; if that is not enough it asks idle cooperative processes to release memory and credits
  only `min(acknowledged, observed private-memory drop)`. Details: [docs/architecture.md](docs/architecture.md#admission-and-verified-reclaim).

### Planning on a fallback ladder (host)

| Level | Who decides | Steps down when | What happens then |
|---|---|---|---|
| 1. AI advisor | an external program speaking NDJSON; **the AI model is not built yet**, `memgov-studio advisor-mock` stands in | no answer in 2 s, invalid plan | the solver plans alone |
| 2. Solver | MILP (HiGHS), 1.5 s deadline | hang, error, panic | the studio releases its lease; memgov undoes the host's tiers and caps |
| 3. memgov rules | memgov on the target | memgov hangs or dies | memgov-guard clears every limit and restarts memgov |
| 4. plain QNX | procnto only | — | — |

- **The lease.** The studio renews a 3 s lease every second. If the studio hangs, crashes or loses the
  link, memgov falls back by itself 3 s later. Probes climb back up after 10 s (doubling up to 80 s).
- **The solver.** Every 5 s it chooses a RAM budget for every normal and background process and both
  class tiers in one MILP over the next 30 s: memory held per class, memory refused at a tier, reserve
  shortfall and the budgets' own cost are all linear. Cost: memory the critical class could not get
  (×1000), MiB·s below the reserve (×50; 128 MiB, raised to memgov's CRITICAL exit + 16 MiB), normal deficit (×10), background deficit (×1), memory a
  budget holds back (a quarter of its class weight), 2 per change. Warm-started with the grid search;
  0.8 s time limit. Why HiGHS: [research (e)](docs/research.md#e-planner-which-solver-and-why).
- **One judge.** Every plan, from the advisor, the solver or the grid, is scored by the same simulation;
  the solver overrules the advisor when its own plan is clearly cheaper; host guards, then memgov's guards.
- **Fault injection** (UI buttons and scenario `faults`): `advisor-hang`, `solver-hang`, `solver-error`,
  `studio-hang <s>`, `memgov-hang` (SIGSTOP), `memgov-kill` (SIGKILL), `clear`.

![The fallback drill: who was in control, second by second](docs/img/memgov-studio-ladder.png)

Design details: [docs/architecture.md](docs/architecture.md).

### Learning and distributed supervision (target, PC or both)

memgov-agent, on the target, turns memgov's decisions into investigated incidents. Each incident gets
a fixed cause, its evidence and a stable fingerprint, and goes into a CRC-checked knowledge base.
memgov-supervisor is one C program that runs on the target or on a PC; `link=` in its configuration is
the only difference. It mines recurring incidents into rules in a small bounded language, for example
`when started(map-updater,5000) then reclaim(m*s,768)`. Every rule, whether it comes from an operator,
the miner or an AI model, goes through the same steps: grammar, static safety, replay on recorded
incidents, shadow on the target, then promotion on measured hits. memgov activates a rule only after
it has fired in shadow on that target, demotes it on its own when it misbehaves, and keeps every
validated rule when the PC goes away. Control from the PC is fenced: a lease with epoch and nonce,
commands with a basis time and a TTL. AI consultation (OpenAI through the existing integration) is
optional and stays outside the control loop: it may explain an incident, ask for typed probes and
propose rules, nothing else.

[docs/platform.md](docs/platform.md) covers design, deployment configurations and the safety
analysis. [docs/protocol.md](docs/protocol.md) is the communication contract.
[docs/experiments.md](docs/experiments.md) has the measured results on bare metal.

## Build and run

**Tested setup**

| | |
|---|---|
| QNX | QNX OS 8.0.0 (build 2026/10/30), x86_64 |
| Target | VirtualBox VM, 2 vCPUs, 1 GiB RAM, host-only network. Also bare metal: Huawei laptop, Ryzen 5 3500U, 8 GB (QNX sees 7122 MiB), booted from USB, and the same image in QEMU (see *Bare metal and other RAM sizes*). |
| Toolchain | QNX SDP 8.0, `qcc -Vgcc_ntox86_64` (GCC 12.2), static binaries |
| Host | Windows 11, PowerShell 5.1, OpenSSH client, Rust 1.96, CMake and a C++ compiler (MSVC) for HiGHS, LLVM (libclang) for its bindings, MinGW gcc (host unit tests) |

Without CMake: `cargo build --release --no-default-features --features microlp` builds the studio with
a pure-Rust MILP solver instead of HiGHS (slower, same model).

**Target access.** memgov must run as root (`prlimit()` on other processes and per-process `/proc` need it).
The scripts use key-based SSH as `root` and as `qnxuser`. To install your key for root once:

```powershell
scp ~/.ssh/id_ed25519.pub qnxuser@<vm-ip>:/tmp/root-key.pub
ssh -t qnxuser@<vm-ip> "su root -c 'mkdir -p /data/home/root/.ssh && cat /tmp/root-key.pub >> /data/home/root/.ssh/authorized_keys && chmod 700 /data/home/root/.ssh && chmod 600 /data/home/root/.ssh/authorized_keys'"
```

**One command each**

```powershell
scripts\deploy.ps1 -HostAddress <vm-ip>                 # build (qcc + cargo) and install on the VM
scripts\demo.ps1 -Scenario both -HostAddress <vm-ip> -Open    # cockpit A/B, recorded, with the comparison report
scripts\run-battery.ps1 -HostAddress <vm-ip> -Open      # all 10 scenarios, checked; summary in sessions\<UTC>-battery\
scripts\test-memgov.ps1 -HostAddress <vm-ip>            # 48 integration checks over SSH
scripts\ram-sweep.ps1 -Capacities 1024,768,640,512      # minimum guest RAM per strategy (reboots the VM per size)
```

**Bare metal and other RAM sizes.** The same scripts run on a physical x86_64 PC booted from the QNX
8.0 USB image built in `..\qnx_amd_image` (`.\flash.ps1` there). That image already has root and qnxuser
key login, `/data/home/root` and `awk`, and announces itself as `qnx-amd.local`. Nothing limits the RAM.

```powershell
ssh-keygen -R qnx-amd.local      # once after each reflash (new host key), then accept the new key:
ssh -o StrictHostKeyChecking=accept-new root@qnx-amd.local true
scripts\deploy.ps1 -HostAddress qnx-amd.local
scripts\test-memgov.ps1 -HostAddress qnx-amd.local -NoBuild
scripts\run-battery.ps1 -HostAddress qnx-amd.local -NoBuild -NoDeploy
```

The same image also runs in QEMU (`..\qnx_amd_image\qemu.ps1`, TCG, SSH forwarded to 127.0.0.1:22433). With an
`~/.ssh/config` entry `Host qnx-qemu` (HostName 127.0.0.1, Port 22433), use `-HostAddress qnx-qemu`. Pass
`-Port 22433` to run-battery.ps1, because memgov-studio sets the SSH port itself.

Battery sizes are written for 1 GiB (`ram_scaling` in [scenarios/battery.json](scenarios/battery.json)).
On a target with more RAM, every scenario marked `scale_with_ram` multiplies its size arguments, memgov's
`leak.growth_mib` and its byte expectations by RAM / 1 GiB, so each load is the same share of RAM
(x6.95 on a laptop where QNX sees 7122 MiB). The factor is saved in each session's `meta.json` (`ram`)
and shown in the battery table. On the 1 GiB VM, and at the smaller sizes of the RAM sweep, the factor is
1 and nothing changes. The OTA scenarios and `ram-contract` keep fixed sizes. On a large machine
`ram-contract` passes trivially, so the 768 → 512 MiB capacity result needs the VM sweep.
`test-memgov.ps1` sizes its grant reserve from the free RAM it measures, so the reclaim check works at any size.

**Step by step**

```powershell
scripts\build-qnx.ps1                                     # memgov, memgov-guard, memgovctl, workloads, target tests -> .build\qnx
cd host\memgov-studio; $env:LIBCLANG_PATH='C:\Program Files\LLVM\bin'; cargo build --release; cd ..\..
scripts\deploy.ps1 -HostAddress <vm-ip> -NoBuild
ssh root@<vm-ip> "cd /data/home/root/memgov; (nohup ./memgov-guard -- ./memgov -c memgov-battery.conf > /tmp/memgov-guard.log 2>&1 < /dev/null &)"
host\memgov-studio\target\release\memgov-studio.exe live --host <vm-ip> --advisor mock --record my-run --open
```

In the UI: inject faults from the fallback-ladder panel, run any scenario from the battery panel, and
run the planner bench. On the target, `cat /dev/memgov` prints the status table, `memgovctl top`
refreshes it, `memgovctl lease 3000 mode=test` holds the lease by hand, and `memgov -n` runs in dry-run.

**Record and replay.** `live --record <name>` (and every scenario) writes `sessions/<UTC>-<name>/`:
`meta.json`; `stream.ndjson`, every record exactly as received; `system.csv` and `processes.csv` with
exact bytes and ns; `summary.json`; for scenarios also `scenario.json` and the workload logs.

```powershell
memgov-studio replay docs\sessions\battery\cockpit-managed --speed 2 --open
memgov-studio report docs\sessions\battery\cockpit-baseline docs\sessions\battery\cockpit-managed
memgov-studio optimize docs\sessions\battery\cockpit-managed           # what the planners would do, offline
memgov-studio bench                                                    # planners on the preloaded synthetic cases
memgov-studio plms config\memgov-battery.conf --session docs\sessions\battery\cockpit-managed
```

## Repeatable cockpit benchmark

On November 29 we ran two complete pairs on the 1 GiB QNX 8.0 x86_64 VM. Reversing the order
gave a second measurement of the same workload. Each managed run spent 0 s at CRITICAL.

| Round and execution order | Baseline on time | Managed on time | Paired gain |
|---|---:|---:|---:|
| 1 · baseline then managed | 1,714 / 3,547 (48.32%) | 3,487 / 3,568 (97.73%) | +49.41 pp |
| 2 · managed then baseline | 1,749 / 3,548 (49.30%) | 3,476 / 3,552 (97.86%) | +48.56 pp |

Median gain on these two pairs was **48.99 percentage points**. The [four recordings and pair manifest](docs/sessions/cockpit-paired-2026-11-29.zip)
contain the raw evidence needed by `verify`. After extraction, pass its four `sessions/` directories
to Studio. The recordings were made with the benchmark changes in the working tree on top of
`5a874cf`. The sample covers this VM and workload.

Run the same 60-second workload twice per round on the project VM. The battery rotates the
mode order each round. For two modes this gives baseline/managed, then managed/baseline.
Each pair has its own two recordings. Allow roughly 2.5 minutes per cockpit pair.

```powershell
.\scripts\run-battery.ps1 -Only cockpit -Repeat 4 -HostAddress <vm-ip>
```

The primary metric is the percentage of **attempted frames delivered on time**:
`100 × (attempts − allocation failures − late frames) / attempts`. The renderer counts these
failure modes separately. Slots skipped when the renderer resynchronizes are outside this denominator.
`paired.json` in the printed battery output directory contains the per-round percentages,
session paths, and median/minimum/maximum **within-round** differences in percentage points.
It also counts attempted and complete pairs. Failed policy checks remain visible even when
their measurements are usable. An infrastructure or policy failure returns a nonzero exit status.
Use `-Only slow-leak` to compare rules alone against the planner with the same procedure.

Recheck the shipped QNX recordings offline after building Studio:

```powershell
$studio = '.\host\memgov-studio\target\release\memgov-studio.exe'
$runs = (Get-ChildItem .\docs\sessions\battery -Directory).FullName
& $studio verify @runs
& $studio report .\docs\sessions\battery\fallback-drill-managed
```

`verify` reads each saved scenario definition, raw stream and final cluster log. It checks
the recorded enforcement mode, workload presence and run duration before applying the managed
scenario's expectations. Missing failure counters cannot satisfy a zero-failures expectation.
For pressure-duration checks, a sampling gap longer than three advertised intervals makes the
duration unverifiable. `report` shows both the workload's terminal frame count and the last
count received by Studio, so a controller restart cannot silently shorten the reported result.
Live recordings without a terminal log can still be inspected with `report`.

## Tests

| Command | What it checks | Last result |
|---|---|---|
| `gcc -std=gnu11 tests\memgov_policy_test.c -o t.exe; .\t.exe` | Policy engine on the host: config, classes, levels, leak vs spike vs jump, freezes, backoff, termination, every guard, lease and fallback, budgets and grants, verified credit and headroom, the journal (torn slots, old format, restore rule) | `MEMGOV_POLICY_TEST_PASS` |
| `.build\qnx\memgov_policy_test` on the target | The same tests built with qcc | `MEMGOV_POLICY_TEST_PASS` |
| `cd host\memgov-studio; cargo test --release` | Simulation and grid, sustained growth and censored demand, MILP (never worse than the grid, keeps a budget on a pinned leak, never caps critical or memgov-capped processes, objective vs simulation, 40 processes in time), ladder, deadlines and the hung-thread limit, advisor validation, scenario expectations and mode variants, paired scheduling, factors and companion metrics, footprint parsing, elastic services and the reclaim ledger, capacity analysis, reaction latency, per-lifetime CPU, forecast error, archived-session verification, bench, recorder exactness | 45 passed, 1 diagnostic ignored |
| `scripts\test-memgov.ps1 -HostAddress <vm-ip>` | On the VM over SSH: start, leak freeze of another user's process, each guard, host disconnect, limits restored, lease expiry and release, crash recovery, memgov-guard on hang and kill, budgets and `DCMD_MEMGOV_POLICY`, original limits kept and restored (clean stop, crash, guard), PID reuse, torn journal, admission with verified reclaim between two real processes | 48 passed, 0 failed |
| `scripts\build-host.ps1` | Builds memgov-supervisor, memgov-learn-report and the two tests below with MinGW gcc, then runs the tests | both pass |
| `memgov_rules_test` (host and target) | Rule language: grammar and its limits, evaluation of every condition, shadow vs active, activation guard, cooldown, flapping and zero-credit demotion, ruleset file CRC | `MEMGOV_RULES_TEST_PASS` |
| `memgov_agent_test` (host and target) | Strict JSON reader (good and malformed documents), knowledge-base CRC and damage, line splitter, Wilson bound, investigator on every cause and its determinism | `MEMGOV_AGENT_TEST_PASS` |
| `scripts\run-learning.ps1 -Mode <m>` | A learning experiment on the target (plain, rules, A–F); report from `memgov-learn-report` | [docs/experiments.md](docs/experiments.md) |
| `scripts\run-battery.ps1` | 10 scenarios end to end | table above |
| `scripts\ram-sweep.ps1` | `ram-contract` at several guest RAM sizes, then `memgov-studio capacity` | see "Smallest RAM for the same work" |

What each one measures, how it could pass wrongly, and the guard against it:
[docs/test-audit.md](docs/test-audit.md).

## Limitations

- **The AI advisor is a slot, not an AI yet.** The protocol, deadline, overruling by the solver and the
  fallback work and are tested with a mock that answers with the grid heuristic.
- **Platform coverage.** Tested on one x86_64 VirtualBox VM. Not yet on QEMU or real hardware.
- **Shared memory is invisible to per-process accounting.** A process that leaks through `shm_open` +
  `MAP_SHARED` shows almost no private memory and `RLIMIT_DATA` does not cap it (verified with an 8 MiB
  cap: the leak kept growing). The class tier (`RLIMIT_FREEMEM`) does stop it, so background
  shared-memory leaks are contained; a critical or unmanaged one would not be (scenario `shm-gap`).
- **Lowering a limit below usage.** The 8.0 docs say this should fail with `EINVAL`, but our build accepts it for `RLIMIT_DATA` and `RLIMIT_AS`. memgov relies on the observed behaviour (a freeze that blocks growth without reclaiming); on a build that refuses, the fallback is a cap at current usage.
- **Freezing cannot reclaim memory.** A frozen process keeps what it holds. Only cooperative release (verified reclaim, libmemgov) or termination give memory back. A process that does not cooperate keeps the limits above and nothing more.
- **What is credited.** Reclaim credit is the drop in a donor's private memory (QNX's `PRIVATE_MEM`), never what it claims; private memory is not total physical RAM, shared memory is not attributed to anyone and is never credited, and the grant is still limited by the free RAM sampled at that moment.
- **The journal lives in RAM** (`/dev/shmem`): it survives a crash of memgov, not a reboot (after a reboot no limit is left). A process that exec'd after its last journal save is not recognized and keeps memgov's limit (fail closed).
- **Timing on this VM.** VirtualBox wakes timers 2.5 ms late at p50 and 12–20 ms at p95 with nothing running (measured), so millisecond deadlines measure the VM. The minimum-RAM contract judges CPU per answer; end-to-end latency is reported, not judged. VirtualBox also backs guest RAM lazily, so the sweep touches most of the free RAM once after each boot before measuring.
- **Simple, explainable models.** Demand is sustained linear growth plus a recurring peak; a random walk or a step is not forecast. The MILP uses 3 s time points and a 0.8 s limit; its plan is always re-scored second by second.
- **Root.** memgov and memgov-guard need root. Processes memgov did not see start get their class within one 500 ms tick of exec.
- **PLMS export is untested.** `plms` is not installed on our VM image, so the generated lines were not loaded by PLMS.

## Repository layout

```
src/memgov/        memgov (resource manager), memgov-guard, memgovctl, policy engine, /dev/memgov API
src/libmemgov/     client library (header-only C)
src/demo/          workloads: cluster, tile-service (elastic), nav-cache, mem-hog, memload, ota-verify (whole / stream / budget-aware)
src/probes/        qnx_primitives_probe.c: the research probe behind docs/research.md
src/agent/         memgov-agent (evidence, incidents, knowledge base, protocol endpoint), memgov_invest.h (investigator)
src/supervisor/    memgov-supervisor (portable C11: QNX and Windows)
src/common/        mg_json.h (bounded JSON), mg_util.h (atomic CRC files, time, lines)
src/tools/         memgov-learn-report
host/memgov-studio Rust host tool (web UI in web/index.html)
config/            memgov policies (cockpit demo, scenario battery, minimum-RAM static/elastic, test fixtures)
scenarios/         battery.json: the preloaded scenarios
scripts/           build-qnx, deploy, demo, run-battery, ram-sweep, test-memgov (+ earlier workload scripts)
tests/             memgov_policy_test.c (+ earlier workload tests)
docs/              research, architecture, demo script, submission notes, sessions/ (recordings), img/
docs/workload-lab.md  the earlier workload, cache, pool and AI-pipeline work (previous README)
```

## Documentation

- [docs/multi-app-benchmark.md](docs/multi-app-benchmark.md): Step 15's three-app repeated comparison under steady, burst and memory-pressure loads, plus a 10-minute run per mode. Run `scripts/benchmark-multi-advisor.ps1` to build, boot QEMU automatically and open the comparison charts.
- [docs/multi-app-advisor.md](docs/multi-app-advisor.md): Step 16 joint solver/OpenAI control across three QNX applications, per-app RAM/cache bars, critical-app protection and whole-policy recovery. Run `scripts/run-multi-advisor.ps1` to build, boot an isolated VM and open the live view.
- [docs/policy-benchmark.md](docs/policy-benchmark.md): Step 15 matched QNX rules/solver/OpenAI measurements, live browser dashboard, RAM/latency charts, API accounting, and explicit evidence limits.
- [docs/live-advisor.md](docs/live-advisor.md): Step 14 solver-first live QNX control, asynchronous OpenAI proposals, guarded trials, rollback, and an updating local status page.
- [docs/qnx-shadow-comparison.md](docs/qnx-shadow-comparison.md): Step 13 captured/recorded QNX comparison, shared Rust scoring, and the original 16-step roadmap; no proposed policy is applied by that command.
- [docs/openai-shadow.md](docs/openai-shadow.md): one-shot OpenAI shadow requests, key setup, offline tests and audit reports; no policy application.
- [docs/advisor-contract.md](docs/advisor-contract.md): offline AI request/candidate contract, strict validation and synthetic examples (no API calls or policy application).
- [docs/cache-memgov.md](docs/cache-memgov.md): opt-in C++ cache budget/reclaim integration and standalone QNX tests.
- [docs/research.md](docs/research.md): QNX 8.0 memory primitives verified on the target, the policy model, and the solver choice.
- [docs/architecture.md](docs/architecture.md): design, fallback ladder, lease, memgov-guard, MILP formulation, advisor protocol, API.
- [docs/platform.md](docs/platform.md): the agent, the supervisor, deployment configurations A–D, evidence, the knowledge base, rule learning and verification, AI consultation, the safety analysis and the status of each part.
- [docs/protocol.md](docs/protocol.md): the target–supervisor protocol (mgp/1): framing, sequence numbers, idempotency, fenced leases, timeouts, backpressure, reconciliation.
- [docs/experiments.md](docs/experiments.md): learning experiments on bare metal (modes plain, rules, A–F), exact values.
- [docs/demo-script.md](docs/demo-script.md): the video script (under 3 minutes).
- [docs/submission.md](docs/submission.md): Devpost category, judging criteria, requirements checklist and self-assessment.
- [docs/test-audit.md](docs/test-audit.md): every test and benchmark, what it measures, and the findings that changed a measurement.
- [docs/sessions/](docs/sessions/): recorded sessions of the battery, the capacity sweep, reports, bench, PLMS export.

## License

MIT; see [LICENSE](LICENSE).
