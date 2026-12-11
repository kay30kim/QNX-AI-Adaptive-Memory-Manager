# memgov: RAM policies for QNX 8.0

**memgov keeps the processes that must not fail running when other processes leak or spike memory,
and keeps doing it when its own controllers fail.**

On QNX 8.0 every allocation takes physical RAM at once and there is no OOM killer: when one process
leaks, the next allocation anywhere fails, even in the instrument cluster. memgov is a resource
manager (`/dev/memgov`) that:

- gives every process a memory class;
- enforces it with QNX's own primitives (`RLIMIT_FREEMEM` tiers, `RLIMIT_DATA` caps and budgets, procmgr memory triggers);
- lets cooperative processes ask for memory before a large allocation, and takes idle memory back from
  others to make room, crediting only what their private memory really dropped (**verified reclaim**);
- streams every decision, with its reason and latency, to **memgov studio**.

memgov studio, on the host, shows the system live, records and replays sessions, and plans policies on
a **fallback ladder**: an AI advisor (OpenAI), then a **MILP solver (HiGHS)** that gives every process a
RAM budget for the next 30 s, then memgov's own rules, then plain QNX. If a level hangs or fails,
control steps down within seconds, and **memgov-guard** restarts memgov itself and puts back the
original limit of every process it touched. Nothing in the kernel is changed, and no DDK is used.

| Result | Without memgov | With memgov |
|---|---|---|
| Digital cockpit: cluster frames lost to failed allocations | 1,774 of 3,570 | **0** of 3,574 |
| Smallest guest RAM that runs the same work (capacity sweep) | 768 MiB (fixed budgets) | **512 MiB (33% less)** |
| Same OTA image verified by a budget-aware process | 8,949,760 B private RAM | **1,282,048 B (6.98x less)** |

The same binaries pass the same checks on a VirtualBox VM, in QEMU and on a physical laptop. Built for
64-bit Arm (`aarch64le`, the architecture of most automotive SoCs), the same sources pass the 48 checks
and the cockpit A/B on QNX 8.0 for Arm in QEMU.

![memgov studio during the managed cockpit run](docs/img/memgov-studio.png)

**Where to look:** the QNX code is [`src/memgov/memgov.c`](src/memgov/memgov.c) and
[`memgov_guard.c`](src/memgov/memgov_guard.c) ([how it uses QNX](#how-it-uses-qnx)); the evidence is in
[docs/sessions/](docs/sessions/) (raw streams and exact CSVs, re-judged by `memgov-studio verify`); the
target image and its boot customization are in [image/](image/); the AI advisor is in
[docs/advisor/](docs/advisor/).

## Quick start

```powershell
powershell -ExecutionPolicy Bypass -File scripts\demo.ps1
```

One command builds everything, boots a private QEMU guest from the QNX image, deploys memgov, checks
that memgov identifies the guest as QEMU, runs the unit and integration tests, the cockpit A/B and the
controller-failure drill, restarts the guest, and writes `sessions\demo-<stamp>\demo-report.md`. It
needs Windows, the QNX SDP 8.0, QEMU, Rust and the QNX image, built once from the BSP with
`image\build-image.ps1 -Build -Validate` ([image/](image/)); no administrator rights, VirtualBox,
hardware or AI credentials.

To drive it by hand, with applications started from the QNX shell and an **Ask AI once** button, follow
the [manual demo](docs/manual-demo.md). Starting Studio never calls a paid API.

## Results

All numbers are exact values from recorded sessions; the sessions, reports and battery output are in
[docs/sessions/](docs/sessions/).

### Digital cockpit, A/B (1 GiB VM)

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

Full report: [docs/sessions/report.md](docs/sessions/report.md). Two more counterbalanced pairs
(baseline first, then managed first) raised the share of attempted frames delivered on time from
48.32% to 97.73% and from 49.30% to 97.86%: a median gain of **48.99 percentage points**
([recordings](docs/sessions/cockpit-paired-2026-11-29.zip)).

Late frames (a frame ending after its 16.7 ms deadline) are timing, not memory: the cluster alone on
the VM already shows about one per second. They rise in the managed run once the OTA buffer holds RAM
at 75% use, because allocating and touching 4 MiB per frame gets slower when free RAM is low. In the
baseline half of the frames fail at once, so they cannot be late. A production cluster would
preallocate its frame buffers.

### Scenario battery

`scripts\run-battery.ps1` runs [scenarios/battery.json](scenarios/battery.json). Each scenario restarts
memgov under memgov-guard, records a session, injects its faults and checks its expectations against
the recorded numbers.

| Scenario | What it checks | Result | Recorded numbers |
|---|---|---|---|
| `cockpit` (baseline + managed) | the A/B above | **PASS** | 1,774 → 0 frames lost; 33.0 → 0 s at CRITICAL |
| `slow-leak` (rules only + managed) | `hmi-app` (normal) leaks 5 MiB/s, below memgov's leak detector | **PASS** | rules only: 16.5 s at CRITICAL, min free 121.6 MiB; with the solver: 0.0 s, min free 168.1 MiB, 2 solver budgets |
| `bursty-apps` | nothing leaks; nav-cache, voice assistant and browser spike | **PASS** | 0 caps, voice assistant 0 failed allocations, min free 339.2 MiB |
| `ota-under-load` | 300 MiB map update + 450 MiB OTA while camera and browser hold memory | **PASS** | 0 s at CRITICAL, camera 0 failed allocations, min free 257.4 MiB |
| `slow-growth` | a logger growing 3 MiB/s legitimately | **PASS** | never capped, 0 failed allocations |
| `shm-gap` | a 20 MiB/s leak through shared memory | **PASS** | invisible to accounting (0.6 MiB private while holding 564 MiB shared); not stopped by `RLIMIT_DATA`; stopped by the background `RLIMIT_FREEMEM` tier at 75% use; min free 251.9 MiB |
| `fallback-drill` | advisor, solver, studio and memgov fail in turn | **PASS** | 2 ladder fallbacks and 2 recoveries; 2 memgov lease fallbacks (released, expired); hung memgov restarted by memgov-guard, 5 limits cleared in 5.3 ms; 0 frames lost |
| `ota-footprint`, `ota-budget` | the same OTA image verified with a smaller buffer (program design; memgov budget) | **PASS** | same bytes and CRC; 6.98x less private RAM under the 2 MiB budget |
| `ram-contract` (plain, static, adaptive) | one service contract for three memory strategies | **PASS** at 1 GiB in all three | see the capacity sweep below |

Each of the first seven rows links to a session in [docs/sessions/battery/](docs/sessions/battery/)
(`stream.ndjson`, exact CSVs, `scenario.json` with the checks, workload logs). Final validation with the
submission binaries (2026-11-30): **10/10 scenarios PASS, 12 judged runs**
([summary](docs/sessions/battery-validation/battery.md)).

### Bare metal and QEMU

On a physical Ryzen 5 3500U laptop booted from a QNX 8.0 USB image (QNX sees 7122 MiB), the same
binaries and scripts passed **48/48 integration checks and 10/10 battery scenarios** (12 judged runs).
The pressure scenarios scale their sizes with RAM (x6.95). In the cockpit A/B the cluster lost **1,733
of 3,600** frames to memory without enforcement and **0** with memgov, time at CRITICAL fell from 33.0 s
to 0, and no frame was late in either run ([evidence](docs/sessions/baremetal-huawei/)). The same image
in QEMU (2 GiB, x1.99) also passed 48/48, and its cockpit A/B lost 1,576 frames without memgov and 0 with
it ([evidence](docs/sessions/qemu-usb-image/)). memgov records where it runs in every session
(`memgov-identify`: CPUID hypervisor bit and signature, PCI IDs, RAM).

On 64-bit Arm, the same sources built with `gcc_ntoaarch64le` ran on QNX 8.0 `aarch64le` in QEMU:
two emulated Cortex-A57 cores and 2 GiB, from an image made with the SDP's `mkqnximage`
([image/qemu-aarch64/](image/qemu-aarch64/)).
- **Integration checks:** 48/48 passed.
- **Cockpit A/B:** the cluster lost **1,711 of 3,586** frames without memgov and **0** with it.
- **Controller-failure drill:** passed in 2 of 3 runs. The failure is a margin in the drill, explained
  with the [evidence](docs/sessions/qemu-aarch64/).
- **Timing:** emulation gives no Arm timing, and no Arm board has been tested.

### Smallest RAM for the same work: 768 → 512 MiB

Two elastic services (`map-tiles`, `media-thumbs`) each need a 192 MiB cache, at different times; the
critical `cluster` preallocates its frame buffers before anything else. Every strategy runs the same
binaries and the same open-loop work: 750 requests, and the same answers in all 26 runs (one checksum
per service). One contract judges them all: every request answered, mean CPU per answer at most 0.5 ms
(a cache miss costs about 4 ms), no frame lost to memory, never CRITICAL, nothing killed, no reclaim
credited beyond what was released. For each size the VM was reconfigured and rebooted
(`tools\experiments\ram-sweep.ps1`), with two counterbalanced rounds.

| Guest RAM (QNX reports) | plain QNX (memgov observes) | fixed budgets for each peak | memgov grants + verified reclaim |
|---|---|---|---|
| 1024 MiB (1023.6) | PASS 2/2 | PASS 2/2 | PASS 2/2 |
| 768 MiB (767.6) | PASS 2/2 | PASS 2/2 | PASS 2/2 |
| 640 MiB (639.6) | FAIL 0/2: 37–39 s at CRITICAL | FAIL 0/2: 39 s at CRITICAL | **PASS 2/2** |
| 512 MiB (511.6) | not run | FAIL 0/2: 40 s at CRITICAL, 14–24 ms CPU per answer | **PASS 2/2** |
| 448 MiB (447.6) | not run | FAIL 0/2 | FAIL 1/2 (1.1–1.3 ms CPU per answer; never CRITICAL) |

Per memgov run at 512 MiB: peak RAM in use 435 MiB (the fixed budgets needed 585 MiB at 768 MiB);
10 grants, 8 of them after the idle service released memory; 1,128–1,168 MiB of reclaim credited per
run, exactly what was acknowledged and observed (over-credit 0); a reclaim answered in 127–148 ms
(p50), a grant waiting at most 166 ms, no timeouts or refusals; memgov at 0.30% of one core.

What this is not: real hardware (one VirtualBox VM); simultaneous peaks (memgov exploits that the peaks
do not overlap, and two busy services would not fit either way); non-cooperative processes (both
services cooperate). Evidence: [capacity.md](docs/sessions/ram-sweep/capacity.md), per size `vm.json`
and the battery results, and all 26 raw sessions in `ram-sweep-sessions.zip`. `memgov-studio verify`
re-judges the raw sessions to the same verdicts.

### Less RAM for the same work

Three different things can make a system use less RAM. The battery measures each one separately, with
the work done checked, so a saving is never reported without what it cost:

| Benchmark | What causes the saving | Same work? | Result (QNX private RAM, exact bytes) |
|---|---|---|---|
| `ram-contract`, capacity sweep | **memgov.** Grants move an idle service's verified-released cache to the busy one | yes: 750 requests, same checksums in all 26 runs | smallest guest RAM 768 → 512 MiB (**33.3% less**); peak RAM in use 585 → 435 MiB |
| `ota-budget`, 4 paired rounds | **memgov.** The same budget-aware verifier asks memgov for its policy (`DCMD_MEMGOV_POLICY`): without enforcement it buffers the whole 8 MiB image, with memgov its rule gives it 2 MiB and it sizes its buffer to fit | yes: 8,388,645 bytes, CRC 3953109707, every round | 8,949,760 → 1,282,048 B, **6.98x less**, identical in 4/4 rounds; service time 20.3 → 16.0 ms (median, VM noise) |
| `cockpit`, A/B | **memgov.** The leak is frozen and the OTA burst held at LOW | more: on-time frames 48.8% → 96.5% | peak RAM of normal + background processes 821 → 583 MiB (**1.41x**), peak RAM in use 1,023 → 787 MiB |
| `ota-footprint`, 4 rounds | **the program's design** (whole buffer vs 256 KiB stream); memgov only measures it | yes: same bytes and CRC | 8,949,760 → 823,296 B (10.87x), identical in 4/4 rounds |

`ota-footprint` is kept as an instrument check: two processes with known buffers are measured to the
byte. To add a RAM-reduction benchmark, give a scenario a `paired` block (metric, `better: lower`,
`min_factor`, companion metrics in `also`) and run it with `--repeat`; see [docs/test-audit.md](docs/test-audit.md).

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

### AI advisor (OpenAI)

The top rung of the ladder is an OpenAI model behind a strict contract
([advisor-contract.md](docs/advisor/advisor-contract.md)). It receives a measured QNX observation and the
solver's plan, and proposes a plan; the proposal is validated, re-scored by the same simulation on
fresh measurements, and applied only if it beats the solver and passes every guard. A degradation rolls
the whole policy back. In Studio, **Ask AI once** sends exactly one request; the key never leaves the
host.

In the latest recorded campaign (2026-12-08: three QNX applications, rules vs solver vs solver + OpenAI
on identical work, 30 jobs) 29/30 jobs and 9/10 three-mode groups passed, with 480,600 requests served,
zero allocation denials and zero failed requests. **All 10 OpenAI proposals were valid and all were
rejected as no meaningful improvement over the solver; no AI policy was applied** (9,939 tokens,
2.5–3.9 s per answer). That is the ladder working as designed: the AI can only add a better plan, never
a worse one. One hybrid soak failed on two application RPC timeouts, which are still under
investigation. Details: [multi-app-benchmark.md](docs/advisor/multi-app-benchmark.md),
[stability-validation.md](docs/advisor/stability-validation.md).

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

### Why QNX is the right foundation

- **Policy outside the kernel.** On a microkernel, memory policy can be an ordinary process. memgov is
  a resource manager that clients reach through message passing, so it can be supervised, restarted
  and replaced without touching the kernel, and a fault in it stays a process fault.
- **The kernel enforces, memgov decides.** QNX checks `RLIMIT_FREEMEM` and `RLIMIT_DATA` at allocation
  time, so a limit holds even when memgov is not running; memgov only moves the limits. procmgr's
  memory triggers let it react in 44 µs (p50, kernel trigger to limit applied) instead of polling.
- **Freeze, don't kill.** memgov and the cluster run at real-time priorities, so the controller keeps
  running when RAM is short, and a leaking process is held at its limit rather than ended. Linux
  answers the same overload with cgroups and an OOM killer that ends a process chosen by a score.
- **Cheaper hardware.** RAM is a fixed part of every unit's bill of materials and is bought in steps.
  In the capacity sweep the same work fit in 512 MiB instead of 768 MiB.

## What we built

| Part | Runs on | What it does |
|---|---|---|
| [`src/memgov/memgov.c`](src/memgov/memgov.c) | QNX 8.0 (root) | Resource manager at `/dev/memgov`: observes, decides, enforces, streams NDJSON; admission and verified reclaim; control lease; exact limit ownership; learned rules |
| [`src/memgov/memgov_guard.c`](src/memgov/memgov_guard.c) | QNX 8.0 (root) | Supervisor: detects a dead, hung or stalled memgov, restores the original limits it left behind, restarts it |
| [`src/memgov/memgov_policy.h`](src/memgov/memgov_policy.h), [`memgov_rules.h`](src/memgov/memgov_rules.h) | QNX and host | Portable policy engine (classes, leak detector, pressure levels, budgets and grants, guards, lease and fallback) and learned-rule language (parser, evaluator, activation guard, demotion) |
| [`src/memgov/memgov_state.h`](src/memgov/memgov_state.h), [`memgov_proc.h`](src/memgov/memgov_proc.h) | QNX and host / QNX | Journal of limits in force (CRC, two slots, original values) and process identity (PID, program, start time) |
| [`src/memgov/memgovctl.c`](src/memgov/memgovctl.c) | QNX 8.0 | CLI: `status`, `platform`, `top`, `limits`, `stream` (host link), `set-proc`, `set-tier`, `lease`, `fault` |
| [`src/memgov/memgov_identify.c`](src/memgov/memgov_identify.c) | QNX 8.0 and host | Where the target runs (QEMU, bare metal or unknown) and why, from CPUID, the PCI server and the RAM |
| [`src/libmemgov/libmemgov.h`](src/libmemgov/libmemgov.h) | QNX 8.0 | Client library: pressure warnings, own policy, admission requests, reclaim requests and acknowledgements |
| [`src/agent/memgov_agent.c`](src/agent/memgov_agent.c) | QNX 8.0 (root) | memgov-agent: evidence, incidents, deterministic investigator, knowledge base, rule outcomes, protocol endpoint (`--link`) |
| [`src/supervisor/memgov_supervisor.c`](src/supervisor/memgov_supervisor.c) | QNX or Windows (same C) | memgov-supervisor: fenced lease client, forecaster, C grid solver, rule miner, verification pipeline, AI gate |
| [`src/demo/`](src/demo/), [`src/workloads/`](src/workloads/) | QNX 8.0 | Workloads: `cluster`, `tile-service`, `nav-cache`, `mem-hog`, `ota-verify`, `memload` (7 RAM patterns), and the C cache service `memory_workload` used by the AI-advisor experiments |
| [`host/memgov-studio/`](host/memgov-studio/) | Windows | Rust: live UI, fallback ladder, MILP solver, advisor slot, scenario battery, capacity analysis, bench, record/replay, `report`, `verify`, PLMS export |
| [`host/*.py`](host/) | Windows | Python: OpenAI advisor (contract, shadow comparison, guarded live trials, multi-app coordination) and its benchmarks ([docs/advisor/](docs/advisor/)) |
| [`image/`](image/) | Windows, for QNX 8.0 | Recipe for the x86-64 UEFI boot image used on the laptop and in QEMU: boot customization of QNX's stock BSP (PCI module, storage, SSH, mDNS, accounts), build checks and verified USB flashing. [`image/qemu-aarch64/`](image/qemu-aarch64/) builds QNX 8.0 for Arm in QEMU with `mkqnximage` and runs memgov's checks on it |
| [`scenarios/battery.json`](scenarios/battery.json) | — | 10 preloaded scenarios with workloads, timed faults and expectations |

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
- **System page and PCI server.** `memgov-identify` reads CPUID and the system page and asks the PCI
  server (`pci_device_find()`) to tell QEMU from bare metal; memgov publishes the result
  (`DCMD_MEMGOV_PLATFORM`).
- **Priorities.** memgov and the cluster run with `SCHED_RR`/`SCHED_FIFO` priorities (`pthread_setschedparam`).
- **Build.** qcc from SDP 8.0, `gcc_ntox86_64` and `gcc_ntoaarch64le` ([`scripts/build-qnx.ps1`](scripts/build-qnx.ps1)).
- **Boot image.** [`image/scripts/configure.py`](image/scripts/configure.py) rewrites the BSP's mkifs buildfile:
  the startup script (PCI server module, block drivers, a `/persist` mount script, sshd with a host
  key on `/persist`, `dhcpcd` hook for `mdnsd`/`dns-sd`), the packed files and the accounts. `mkifs`,
  `mkfatfsimg`, `mkqnx6fsimg` and `diskimage` build the medium ([`image/scripts/image.cmd`](image/scripts/image.cmd)).
  For Arm, [`image/qemu-aarch64/`](image/qemu-aarch64/) uses the SDP's `mkqnximage` with
  `startup-qemu-virt`, `devb-virtio` and `devs-vtnet_mmio`.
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
| 1. AI advisor | an external program speaking NDJSON: the OpenAI advisor, or `memgov-studio advisor-mock` | no answer in time, invalid plan, or a plan the solver beats | the solver plans alone |
| 2. Solver | MILP (HiGHS), 1.5 s deadline | hang, error, panic | the studio releases its lease; memgov undoes the host's tiers and caps |
| 3. memgov rules | memgov on the target | memgov hangs or dies | memgov-guard clears every limit and restarts memgov |
| 4. plain QNX | procnto only | — | — |

- **The lease.** The studio renews a 3 s lease every second. If the studio hangs, crashes or loses the
  link, memgov falls back by itself 3 s later. Probes climb back up after 10 s (doubling up to 80 s).
- **The solver.** Every 5 s it chooses a RAM budget for every normal and background process and both
  class tiers in one MILP over the next 30 s: memory held per class, memory refused at a tier, reserve
  shortfall and the budgets' own cost are all linear. Cost: memory the critical class could not get
  (×1000), MiB·s below the reserve (×50; 128 MiB, raised to memgov's CRITICAL exit + 16 MiB), normal
  deficit (×10), background deficit (×1), memory a budget holds back (a quarter of its class weight), 2
  per change. Warm-started with the grid search; 0.8 s time limit. Why HiGHS:
  [research (e)](docs/research.md#e-planner-which-solver-and-why).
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
commands with a basis time and a TTL. AI consultation is optional and stays outside the control loop:
it may explain an incident, ask for typed probes and propose rules, nothing else.

[docs/platform.md](docs/platform.md) covers the design, deployment configurations and safety analysis,
[docs/protocol.md](docs/protocol.md) the communication contract, and
[docs/experiments.md](docs/experiments.md) the measured results on bare metal.

## Build and run

**Tested setup**

| | |
|---|---|
| QNX | QNX OS 8.0.0 (build 2026/10/30), x86_64 |
| Targets | VirtualBox VM (2 vCPUs, 1 GiB, host-only network); the QNX 8.0 image built from [image/](image/) in QEMU (TCG, 2 GiB) and on a Huawei laptop (Ryzen 5 3500U, QNX sees 7122 MiB); QNX 8.0 `aarch64le` in QEMU (`virt`, two emulated Cortex-A57, 2 GiB) from [image/qemu-aarch64/](image/qemu-aarch64/) |
| Toolchain | QNX SDP 8.0, `qcc -Vgcc_ntox86_64` (GCC 12.2), also `-Vgcc_ntoaarch64le` for Arm; static binaries except `memgov-agent` (libsocket) and `memgov-identify` (libpci) |
| Host | Windows 11, PowerShell 5.1, OpenSSH client, Rust 1.96, CMake and MSVC for HiGHS, LLVM (libclang) for its bindings, MinGW gcc (host unit tests), QEMU, Python 3 (AI advisor) |

Without CMake, `cargo build --release --no-default-features --features microlp` builds the studio with
a pure-Rust MILP solver instead of HiGHS (slower, same model); the manual-demo launcher does this.

**Target access.** memgov must run as root (`prlimit()` on other processes and per-process `/proc`
need it). The scripts use key-based SSH as `root` and as `qnxuser`. The QEMU and USB image already has
both keys. For another target, install your key for root once:

```powershell
scp ~/.ssh/id_ed25519.pub qnxuser@<target>:/tmp/root-key.pub
ssh -t qnxuser@<target> "su root -c 'mkdir -p /data/home/root/.ssh && cat /tmp/root-key.pub >> /data/home/root/.ssh/authorized_keys && chmod 700 /data/home/root/.ssh && chmod 600 /data/home/root/.ssh/authorized_keys'"
```

**One command each**

```powershell
scripts\demo.ps1                                         # everything, on a private QEMU guest (see Quick start)
scripts\target.ps1 start                            # just a QEMU guest; prints how to reach it
scripts\deploy.ps1 -HostAddress <target> -Standalone     # build/install the C runtime; no PC Studio required
scripts\deploy.ps1 -HostAddress <target>                 # build/install QNX demo workloads and tests (qcc only)
scripts\test-memgov.ps1 -HostAddress <target>            # build/copy/run the 48-check C integration test
scripts\run-battery.ps1 -HostAddress <target> -Open      # all 10 scenarios, checked; summary in sessions\<UTC>-battery\
tools\experiments\ram-sweep.ps1 -Capacities 1024,768,640,512       # minimum guest RAM per strategy (reboots the VirtualBox VM per size)
scripts\build-host.ps1                                   # host programs and portable unit tests (MinGW gcc)
scripts\test-host.ps1 -Rust                              # shared Python tests and optional PC Studio tests; no API/VM
scripts\build-qnx.ps1 -Arch aarch64le                    # the target programs for 64-bit Arm -> .build\qnx-aarch64le
image\build-image.ps1 -Build -Validate                   # the QNX boot image from the BSP (image/README.md)
image\qemu-aarch64\build.ps1; image\qemu-aarch64\run.ps1 start; image\qemu-aarch64\test.ps1   # QNX 8.0 for Arm in QEMU, and the checks on it
```

`deploy.ps1` and `test-memgov.ps1` take `-Arch aarch64le` for an Arm target.

The integration checks run in the QNX executable `memgov_integration_test`, not in PowerShell.
The command above builds the test and its workloads on the development PC, copies them over SSH,
and streams the result. QNX must already be running; rebuilding its OS image is unnecessary.
Stop the existing memgov runtime first and use a test target with a `qnxuser` account and `sshd`.
The test creates its own workloads, checks their memory limits, and stops them afterward.
Logs remain in `integration-<pid>/`; a nonzero exit status means failure or incomplete setup.
After the initial copy, rerun directly on the QNX laptop as root (no PC connection required):

```sh
cd /data/home/root/memgov
./memgov_integration_test
```

The target comes from `-HostAddress`, `$env:MEMGOV_TARGET` or `Host` in `qnx.local.json`. A QEMU guest
started by `target.ps1` gets its own ssh config (port, pinned host key, identity), which the
scripts pick up through `$env:MEMGOV_SSH_CONFIG`. A physical target booted from the USB image announces
itself as `qnx-amd.local`:

```powershell
ssh-keygen -R qnx-amd.local      # once after each reflash (new host key), then accept the new key:
ssh -o StrictHostKeyChecking=accept-new root@qnx-amd.local true
scripts\deploy.ps1 -HostAddress qnx-amd.local
scripts\test-memgov.ps1 -HostAddress qnx-amd.local -NoBuild
scripts\run-battery.ps1 -HostAddress qnx-amd.local -NoDeploy  # builds PC Studio, reuses the deployed QNX programs
```

Battery sizes are written for 1 GiB (`ram_scaling` in [scenarios/battery.json](scenarios/battery.json)).
On a target with more RAM, every scenario marked `scale_with_ram` multiplies its size arguments,
memgov's `leak.growth_mib` and its byte expectations by RAM / 1 GiB, so each load is the same share of
RAM; the factor is saved in each session's `meta.json` (`ram`). The OTA scenarios and `ram-contract`
keep fixed sizes, so on a large machine `ram-contract` passes trivially and the 768 → 512 MiB result
needs the VM sweep.

**Step by step**

For local C control without Studio, see the [standalone QNX guide](docs/standalone.md).

```powershell
scripts\build-qnx.ps1                                     # memgov, memgov-guard, memgovctl, workloads, target tests -> .build\qnx
cd host\memgov-studio; $env:LIBCLANG_PATH='C:\Program Files\LLVM\bin'; cargo build --release; cd ..\..
scripts\deploy.ps1 -HostAddress <target> -NoBuild
ssh root@<target> "cd /data/home/root/memgov; (nohup ./memgov-guard -- ./memgov -c memgov-battery.conf > /tmp/memgov-guard.log 2>&1 < /dev/null &)"
host\memgov-studio\target\release\memgov-studio.exe live --host <target> --advisor mock --record my-run --open
```

In the UI: inject faults from the fallback-ladder panel, run any scenario from the battery panel, and
run the planner bench. On the target, `cat /dev/memgov` prints the status table, `memgovctl top`
refreshes it, `memgovctl platform` says where it runs, `memgovctl lease 3000 mode=test` holds the lease
by hand, and `memgov -n` runs in dry-run.

**Record and replay.** `live --record <name>` (and every scenario) writes `sessions/<UTC>-<name>/`:
`meta.json`; `stream.ndjson`, every record exactly as received; `system.csv` and `processes.csv` with
exact bytes and ns; `summary.json`; for scenarios also `scenario.json` and the workload logs.

The shared recording, replay, history and common report code is now C. On QNX,
`memgov-session` collects locally without Studio; see [standalone session commands](docs/standalone.md#collect-record-replay-and-report-in-c).
Studio still adds the PC screen and experiment-specific reports; its build now needs a C compiler on PATH or selected with `CC`.

```powershell
memgov-studio replay docs\sessions\battery\cockpit-managed --speed 2 --open
memgov-studio report docs\sessions\battery\cockpit-baseline docs\sessions\battery\cockpit-managed
memgov-studio verify (Get-ChildItem docs\sessions\battery -Directory).FullName   # re-judge the archived runs from raw evidence
memgov-studio optimize docs\sessions\battery\cockpit-managed           # what the planners would do, offline
memgov-studio bench                                                    # planners on the preloaded synthetic cases
memgov-studio plms config\memgov-battery.conf --session docs\sessions\battery\cockpit-managed
```

`verify` reads each saved scenario definition, raw stream and final cluster log, checks the recorded
enforcement mode, workload presence and run duration, then applies the scenario's expectations. A
missing failure counter cannot satisfy a zero-failures expectation, and a sampling gap longer than three
intervals makes a pressure duration unverifiable.

**Repeatable A/B.** `scripts\run-battery.ps1 -Only cockpit -Repeat 4` rotates the mode order each round
and writes `paired.json` with per-round percentages and the median, minimum and maximum within-round
difference. The primary cockpit metric is the share of attempted frames delivered on time,
`100 × (attempts − allocation failures − late frames) / attempts`.

**AI advisor experiments** (Python 3, optional `OPENAI_API_KEY`): the runners are in `scripts\advisor\`
and the manual demo in `scripts\manual\` ([manual demo](docs/manual-demo.md)); what each experiment
shows and how to run it is in [docs/advisor/](docs/advisor/).

## Tests

| Command | What it checks | Last result |
|---|---|---|
| `gcc -std=gnu11 tests\memgov_policy_test.c -o t.exe; .\t.exe` (and `.build\qnx\memgov_policy_test` on the target) | Policy engine: config, classes, levels, leak vs spike vs jump, freezes, backoff, termination, every guard, lease and fallback, budgets and grants, verified credit and headroom, the journal (torn slots, old format, restore rule) | `MEMGOV_POLICY_TEST_PASS` |
| `scripts\build-host.ps1` (and the same tests on the target) | Rule language (grammar, evaluation, shadow vs active, activation guard, demotion, ruleset CRC); agent (strict JSON, knowledge-base CRC, investigator); target identification on probes recorded on the laptop and in QEMU | `MEMGOV_RULES_TEST_PASS`, `MEMGOV_AGENT_TEST_PASS`, `MEMGOV_PLATFORM_TEST_PASS` |
| `cd host\memgov-studio; cargo test --release` | Simulation and grid, MILP (never worse than the grid, keeps a budget on a pinned leak, never caps critical or memgov-capped processes, objective vs simulation, 40 processes in time), ladder, deadlines and the hung-thread limit, advisor validation and the manual advisor, scenario expectations, paired scheduling, footprint parsing, elastic services and the reclaim ledger, capacity analysis, reaction latency, forecast error, archived-session verification, bench, recorder exactness; the shadow evaluator used by the AI advisor | 87 passed (61 studio, 26 shadow evaluator), 2 diagnostics ignored |
| `scripts\test-memgov.ps1 -HostAddress <target>` | Builds/copies/runs `tests/memgov_integration_test.c` on QNX: the same 48 checks for start, leak freeze, guards, host disconnect, limits restored, leases, crash recovery, budgets, original limits, PID reuse, torn journal, and verified reclaim | C runner: 48 passed, 0 failed (x86-64 QEMU); x86-64 and Arm builds pass. Earlier PowerShell results on VM/laptop/Arm remain historical evidence. |
| `scripts\test-host.ps1` | Python host tests: advisor contract, shadow comparison, guarded trials and rollback, benchmark analysis, power handling, manual Studio and QNX guest setup. Add `-Rust` for PC Studio tests. | 158 Python tests passed |
| `scripts\run-battery.ps1` | 10 scenarios end to end | table above |
| `tools\experiments\ram-sweep.ps1` | `ram-contract` at several guest RAM sizes, then `memgov-studio capacity` | capacity table above |
| `tools\experiments\run-learning.ps1 -Mode <m>` | A learning experiment on the target (plain, rules, A–F); report from `memgov-learn-report` | [docs/experiments.md](docs/experiments.md) |

What each one measures, how it could pass wrongly, and the guard against it:
[docs/test-audit.md](docs/test-audit.md).

## Limitations

- **The AI has not beaten the solver yet.** Every OpenAI proposal recorded so far was valid but no
  better than the MILP plan, so none was applied. The ladder guarantees it cannot make things worse; it
  has not yet shown that it makes them better.
- **Shared memory is invisible to per-process accounting.** A process that leaks through `shm_open` +
  `MAP_SHARED` shows almost no private memory and `RLIMIT_DATA` does not cap it (verified with an 8 MiB
  cap: the leak kept growing). The class tier (`RLIMIT_FREEMEM`) does stop it, so background
  shared-memory leaks are contained; a critical or unmanaged one would not be (scenario `shm-gap`).
- **Lowering a limit below usage.** The 8.0 docs say this should fail with `EINVAL`, but our build
  accepts it for `RLIMIT_DATA` and `RLIMIT_AS`. memgov relies on the observed behaviour (a freeze that
  blocks growth without reclaiming); on a build that refuses, the fallback is a cap at current usage.
- **Freezing cannot reclaim memory.** A frozen process keeps what it holds. Only cooperative release
  (verified reclaim, libmemgov) or termination give memory back.
- **What is credited.** Reclaim credit is the drop in a donor's private memory (QNX's `PRIVATE_MEM`),
  never what it claims; shared memory is not attributed to anyone and is never credited, and the grant
  is still limited by the free RAM sampled at that moment.
- **The journal lives in RAM** (`/dev/shmem`): it survives a crash of memgov, not a reboot (after a
  reboot no limit is left). A process that exec'd after its last journal save is not recognized and
  keeps memgov's limit (fail closed).
- **Timing on VMs.** VirtualBox wakes timers 2.5 ms late at p50 and 12–20 ms at p95 with nothing
  running, and QEMU TCG is an emulator, so millisecond deadlines there measure the hypervisor. The
  minimum-RAM contract judges CPU per answer; end-to-end latency is reported, not judged.
- **Simple, explainable models.** Demand is sustained linear growth plus a recurring peak; a random
  walk or a step is not forecast. The MILP uses 3 s time points and a 0.8 s limit; its plan is always
  re-scored second by second.
- **Root.** memgov and memgov-guard need root. Processes memgov did not see start get their class
  within one 500 ms tick of exec.
- **Arm is emulated, not measured.** The target programs, built for `aarch64le` with the same
  warnings-as-errors flags, pass the integration checks and the cockpit A/B on QNX 8.0 for Arm in QEMU.
  Emulation gives no Arm timing, and memgov has not run on an Arm board. On Arm, memgov-identify has
  no CPUID evidence; in QEMU's `virt` machine it reports `unknown`.
- **Drill margin.**
  - The controller-failure drill holds the solver hung for 8 s.
  - When an advisor probe is pending, detecting the hang can take up to 8.5 s: the 5 s cycle plus the
    2 s and 1.5 s deadlines.
  - One of three Arm runs missed that step ([details](docs/sessions/qemu-aarch64/)).
  - A wider window or running the active level first fixes it.
- **PLMS export is untested.** `plms` is not in our images, so the generated lines were not loaded by PLMS.

## Common development entry points

```powershell
# Private image VM, interactive IFS lab, or an already booted QNX machine
scripts\target.ps1 start -Backend image -Name demo
scripts\target.ps1 start -Backend manual -Headless
scripts\target.ps1 connect -HostAddress qnx-amd.local
scripts\target.ps1 studio -HostAddress qnx-amd.local -Observe

# One campaign runner; select the application configuration
scripts\advisor\benchmark-advisor.ps1 -Apps single -NoApi
scripts\advisor\benchmark-advisor.ps1 -Apps multi -NoApi -Profiles pressure -Repeats 1 -SoakSeconds 0
# Reopen either campaign in Studio's read-only benchmark view
scripts\advisor\show-policy-benchmark.ps1 -Run <recording-directory>
```

For a real target, SSH credentials and host keys must already be configured. Use
`-SshConfig <file>` for a target-specific SSH configuration; subsequent deploy/test
commands can reuse `MEMGOV_TARGET` and `MEMGOV_SSH_CONFIG` in the same PowerShell session.
`-Port` and `-IdentityFile` apply to the current target command; put them in that SSH
configuration when subsequent commands must reuse them. `studio` uses the built
Studio executable and its existing solver/observer behavior. The manual backend also
supports `shell`, `studio`, and `stop`; image targets support `status`, `connect`,
`shell`, and `stop -Name <name>`.

The disk image launcher and the manual lab retain their different storage and SSH
setup. Diskless advisor/test guests and the manual lab share `host/qnx_ifs.py` for
IFS creation. Benchmark campaigns share one lifecycle, with separate small adapters
for single-app and multi-app telemetry. Opening a benchmark recording makes no API
request and does not control the target. Use `target.ps1` for target lifecycle and
`advisor/benchmark-advisor.ps1 -Apps single|multi` for benchmark campaigns. Research tools and experiment evidence
remain available; this cleanup does not change the implementation languages or
make the host advisor run natively on QNX.

## Repository layout

```
src/memgov/        memgov (resource manager), memgov-guard, memgovctl, memgov-identify, policy engine, rules, /dev/memgov API
src/libmemgov/     client library (header-only C)
src/agent/         memgov-agent (evidence, incidents, knowledge base, protocol endpoint) and its investigator
src/supervisor/    memgov-supervisor (portable C11: QNX and Windows)
src/runtime/       memgov-run (QNX C launcher for the standalone stack)
src/common/        bounded JSON, atomic CRC files, platform classification
src/tools/         memgov-learn-report
src/demo/          scenario workloads: cluster, tile-service, nav-cache, mem-hog, memload, ota-verify
src/workloads/     C cache service (memory_workload) for the AI-advisor experiments
tools/research/    QNX primitive probe; retained research, not installed with memgov
tools/experiments/ RAM sweeps and learned-policy experiments (opt-in developer tools)
host/memgov-studio Rust host tool; live and benchmark views share web/index.html; src/experiments/ holds analysis
host/*.py          OpenAI advisor, shared campaign/adapters, read-only recordings, shared IFS builder
config/            memgov policies (cockpit, battery, minimum-RAM static/elastic, learning, advisor labs, test fixtures)
scenarios/         battery.json: the preloaded scenarios
scripts/           build, deploy, demo, target selection, battery, integration tests; common.ps1 resolves host Python
scripts/advisor/   AI-advisor runners and benchmarks;  scripts/manual/  the manual demo
tests/             C unit tests (host and target), C workload tests, Python AI-advisor tests, fixtures
image/             recipe for the QNX 8.0 boot image (BSP customization, build checks, QEMU launcher, USB flashing);
                   qemu-aarch64/ QNX 8.0 for Arm in QEMU (mkqnximage) and memgov's checks on it
docs/              design, research, results, test audit, demo and submission notes; advisor/ the AI-advisor
                   experiments; sessions/ and evidence/ the recordings
```

## Documentation

**Design and research**
- [architecture.md](docs/architecture.md): design, fallback ladder, lease, memgov-guard, MILP formulation, advisor protocol, API.
- [research.md](docs/research.md): QNX 8.0 memory primitives verified on the target, the policy model, the solver choice.
- [platform.md](docs/platform.md): the agent and the supervisor, deployment configurations, evidence, knowledge base, rule learning and verification, safety analysis.
- [protocol.md](docs/protocol.md): the target–supervisor protocol (mgp/1): framing, sequence numbers, idempotency, fenced leases, timeouts, backpressure, reconciliation.

**Results and tests**
- [test-audit.md](docs/test-audit.md): every test and benchmark, what it measures, and the findings that changed a measurement.
- [experiments.md](docs/experiments.md): learning experiments on bare metal (modes plain, rules, A–F).
- [sessions/](docs/sessions/): recordings of the battery, the capacity sweep, bare metal, QEMU and Arm in QEMU, reports, bench, PLMS export.

**AI advisor (OpenAI)**
- [docs/advisor/](docs/advisor/): the contract, shadow comparison, live advisor, multi-application control and the
  matched benchmarks, with each result and what is still open.
- [manual-demo.md](docs/manual-demo.md): interactive QNX session with the live Studio view and Ask AI once.

**Target image**
- [image/](image/): what the boot image changes in QNX's BSP, how to build, check and flash it, and the
  laptop's hardware compatibility.
- [image/qemu-aarch64/](image/qemu-aarch64/): QNX 8.0 for Arm in QEMU with `mkqnximage`, and memgov's checks on it.

**Demo and submission**
- [demo-script.md](docs/demo-script.md): the video script (under 3 minutes).
- [submission.md](docs/submission.md): Devpost category, judging criteria, requirements checklist.

## License

MIT; see [LICENSE](LICENSE).
