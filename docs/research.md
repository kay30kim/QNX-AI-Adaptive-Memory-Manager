# Research: RAM management in QNX 8.0 and what a policy service can add

Status: Phase 1 research, 2026-11-29. Input for [architecture.md](architecture.md). Implemented since; findings 1–8 unchanged. Sections (e) and (f) were added with the solver and the fallback chain.

## Method

Every claim below has one or more of these sources:

- **Doc:** the official QNX SDP 8.0 documentation (linked inline and in [Sources](#sources)).
- **Header:** the SDP 8.0 headers installed with the SDK (`target/qnx/usr/include`).
- **Verified:** measured on our target with [`tools/research/qnx_primitives_probe.c`](../tools/research/qnx_primitives_probe.c).
  - Target: QNX 8.0.0 (build 2026/10/30), x86_64, VirtualBox VM with 1 GiB of RAM.
  - User: `qnxuser` (uid 1000, not root).
  - Raw output: [evidence/qnx-primitives-probe-2026-11-29.log](evidence/qnx-primitives-probe-2026-11-29.log).

Checks that need root are marked **not yet verified**.

## Key findings

| # | Finding | Basis |
|---|---|---|
| 1 | All memory is wired in 8.0: `malloc()`/`mmap()` take physical RAM at allocation time. `MAP_LAZY` is ignored. A 64 MiB `malloc()` lowered free RAM by 64.6 MiB before any page was touched. Touching the pages then lowered it by 0. | Doc + Verified |
| 2 | There is no OOM killer and no memory-pressure API for applications. When RAM runs out, allocations fail with `ENOMEM`. | Doc (silence) + Verified |
| 3 | `RLIMIT_DATA` caps a process's private anonymous memory, which is effectively its heap. It is a real RAM cap because of finding 1. | Doc + Verified |
| 4 | A limit **can** be set below current usage on our build. The call is accepted, the process keeps the memory it already has, and new allocations fail until usage drops below the cap. The 8.0 docs suggest `EINVAL` instead. | Verified (contradicts Doc) |
| 5 | `RLIMIT_FREEMEM` is a kernel-enforced tier on *system-wide* usage. It is QNX's built-in way to keep a RAM reserve for critical processes. | Doc + Header + Verified |
| 6 | `procmgr_value_notify_add()` gives edge-triggered free-memory and per-process private-memory notifications, in bytes, ~4 µs after the allocation that crosses the threshold. | Doc + Verified |
| 7 | `procmgr_event_notify_add()` reports process creation and death with the pid in the pulse, ~0.5 ms after the fact. | Doc + Verified |
| 8 | Changing another process's limits needs `PROCMGR_AID_RLIMIT_PEER`. Reading another process's `/proc/<pid>/*` needs root on our image. An unprivileged user can still read any process's private memory through `procmgr_value_*`. | Doc + Header + Verified |

## (a) Current limitations: hypotheses checked

| Hypothesis | Verdict | Evidence |
|---|---|---|
| No OOM killer and no memory-pressure levels for applications | **Confirmed**, with nuance | The memory-manager docs only say "The mmap() function fails if there isn't enough memory for it to reserve" ([Memory management](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/proc_memmgr.html)). No OOM killer or pressure API is documented. QNX does offer raw building blocks, but no levels, no "release your cache" protocol and no kill policy. The building blocks are: a single-threshold notification (`procmgr_value_notify_add`), a reserve (`RLIMIT_FREEMEM`), and resource-constraint thresholds (`_SC_RCT_MEM`). On our VM `sysconf(_SC_RCT_MEM)` returns -1 (no threshold configured). |
| No equivalent of memory cgroups | **Confirmed** | Limits are per process (`setrlimit`/`prlimit`). There is no group accounting. The closest mechanism, `RLIMIT_FREEMEM`, is described in `sys/resource.h` as a way for "the memory pool to be crudely partitioned" into shared tiers. Typed-memory pools are fixed at boot by the startup program ([Working with memory](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/memory.html)). |
| `pidin`/`showmem` give snapshots without history | **Confirmed** | The docs call `/proc/vm/stats` "a snapshot-based interface" that "does not support incremental or repeated reads" ([vmstat files](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/vmstat.html)). `pidin` prints sizes rounded to K/M/G. `showmem` and `plms` are not installed on our VM image (`which` finds only `/proc/boot/pidin`). As `qnxuser`, `pidin` lists only the user's own processes, because every `/proc/<pid>/*` file is owned by root with mode `0000`. |
| Fragmentation of contiguous memory is a problem | **Partly; not our core problem** | 8.0 splits RAM into 16 MB zones "to reduce fragmentation" ([Memory management](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/proc_memmgr.html)). It only matters for physically contiguous requests (drivers, DMA). The OS already exposes `PROCMGR_EVENT_CONTIG_ALLOC_FAIL` and the `pmem_xdom_contig` counter in `/proc/vm/stats`. We will surface them in telemetry but not build a policy around them. |
| *(new)* Memory is committed at allocation, not on first touch | **Confirmed** | "All memory regions are fully backed when they're created"; "In this release, the MAP\_LAZY flag is sliently [sic] ignored"; "In this QNX OS release, all memory is wired" ([Memory management](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/proc_memmgr.html), [mmap()](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/m/mmap.html), [Working with memory](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/memory.html)). Verified: `free_drop_at_malloc=67710976`, `free_drop_at_touch=0`. `free()` of the block returned 64.4 MiB to the system at once. |

What this means for the tool:

- A leak or an oversized buffer takes real RAM the moment it is allocated, so there is no slack before memory runs out. Free RAM is an exact, immediate signal.
- A process's private memory is the RAM it actually holds, so a cap on it is a cap on RAM.
- Running out of memory shows up as `ENOMEM` at the allocation that crosses the line. Nothing gets killed later. Whoever allocates next fails, and that can be the critical process.

## (b) Existing mechanisms the service should reuse

### Resource limits: `setrlimit()` / `prlimit()`

- **`RLIMIT_DATA`:** "covers all mappings made by the process that are" `MAP_ANON | MAP_PRIVATE` and not `MAP_STACK`, which "corresponds typically to heap allocations". When exceeded, `mmap()` fails with `ENOMEM` ([prlimit()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/prlimit.html)).
  - Verified: with a cap 16 MiB above usage, a 32 MiB `mmap` failed (`Not enough memory`), an 8 MiB `mmap` succeeded, and a 32 MiB `malloc` failed.
  - This is the right per-process cap.
- **`RLIMIT_AS`:** "the maximum size, in bytes, of a process's mapped address space". It also counts code, shared libraries and stacks, so it is less precise for capping RAM.
- **`RLIMIT_FREEMEM`:** "the limit on total memory usage, in tenths of a per cent of the total system memory". "A memory allocation by this process fails if it would cause the total system memory usage of all processes to exceed this process's limit" ([prlimit()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/prlimit.html)).
  - `sys/resource.h` suggests giving important processes `RLIMIT_INFINITY` and everyone else e.g. 800, which reserves 20% for the important ones.
  - Verified: with a tier 32 MiB above the current system usage, an 8 MiB `mmap` succeeded and a 64 MiB `mmap` failed.
  - This is an enforcement point **inside the kernel's allocation path**, so it needs no polling and adds no latency.
- **Abilities:**
  - Changing another process's limits: "the caller requires the PROCMGR_AID_RLIMIT_PEER (rlimit_peer) ability". Raising a hard limit also needs `PROCMGR_AID_RLIMIT` ([prlimit()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/prlimit.html)).
  - The `DEFINE_ABILITY` table in `sys/procmgr.h` marks `RLIMIT`, `RLIMIT_PEER`, `SIGNAL` and `XPROCESS_QUERY` as `ABLE_ALLOW_ROOT`, so root has them by default.
  - Verified: as `qnxuser`, `prlimit()` on our own child (same uid) failed with `EPERM`. Reading its limits (`new_rlp = NULL`) worked.
- **Lowering below current usage:**
  - The 8.0 `setrlimit()` page lists `EINVAL` when "the limit specified can't be lowered because current usage is already higher than the limit" ([setrlimit()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/s/setrlimit.html)).
  - **On our build this did not happen for `RLIMIT_DATA` or `RLIMIT_AS`.** With 32.5 MiB in use, setting `RLIMIT_DATA` to 16.5 MiB was accepted.
  - The process kept, and could still write, the memory it held. Nothing was reclaimed or killed.
  - New allocations failed with `ENOMEM`. After the process released the block, allocations succeeded again.
  - The service relies on this "freeze growth" behaviour. If a build returns `EINVAL`, the fallback is to cap at current usage, which has the same effect.
- **When limits are applied:**
  - The launch-time equivalent is the PLMS `rlimits` keyword: `rlimits = ["AS:4096", "TIMERS:100"]`, with `FREEMEM` in tenths of a percent, for tasks started with `exec*()` ([PLMS rlimits](https://qnx.com/developers/docs/8.0/com.qnx.doc.plms/topic/rlimits.html)).
  - PLMS is not on our VM image. It is the production route for applying classes at launch: our service could *export* its policy table as PLMS `rlimits` lines instead of depending on PLMS at run time.

### Resource-constraint thresholds

- Configured with `_SC_RCT_MEM`: "The minimum amount of memory that the system retains as a resource constraint threshold". Below it, "a constrained process is refused allocation". `PROCMGR_AID_RCONSTRAINT` "is given to the critical processes only, and allows them to operate without being subject to resource constraint thresholds" ([Resource constraint thresholds](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/process_resource_constraint.html)).
- Not configured on our VM (`sysconf(_SC_RCT_MEM) = -1`). `RLIMIT_FREEMEM` gives the same protection and can be changed at run time per process, so we use it instead.

### Notifications: `procmgr_value_notify_add()` / `procmgr_value_current()`

- **Types:** `PROCMGR_VALUE_FREE_MEM` ("the amount of system free memory", `sub_id` 0) and `PROCMGR_VALUE_PRIVATE_MEM` ("the amount of MAP_PRIVATE memory for a process", `sub_id` = pid).
- **Triggers:** OR in `PROCMGR_VALUE_TRIGGER_DOWN` or `_UP`. Pulse events "must" be registered with `MsgRegisterEvent()` on `SYSMGR_COID` ([procmgr_value_notify_add()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_value_notify_add.html)).
- **What the docs leave out:** units, one-shot vs repeating, and required abilities. We measured them:
  - Units are **bytes**: a trigger 32 MiB below the current free memory fired after a 48 MiB allocation, and not before.
  - It is **edge-triggered and repeating**: it fired again on the second crossing, with no re-arming. `TRIGGER_UP` fired when the memory was released.
  - The pulse arrived **3.8–4.6 µs** after the allocating `mmap()` returned. The `mmap()` itself took 9–10 ms to back 48 MiB. The updateable pulse value was 0.
  - Reading needs **no ability**: `qnxuser` could read `FREE_MEM` and `PRIVATE_MEM` for its own pid, a child and pid 1. A read-only handle with `SIGEV_NONE` worked without `MsgRegisterEvent()`.
  - `procmgr_value_current()` costs **4.2–4.8 µs** per call. Reading `/proc/vm/stats` costs 29–32 µs.
  - `FREE_MEM`, `pages_free` and `vmem_avail` were equal (885,141,504 bytes), as expected when everything is wired.

### Process events: `procmgr_event_notify_add()`

- Documented flags include `PROCMGR_EVENT_PROCESS_CREATE`, `PROCESS_DEATH`, `DAEMON_DEATH` and `CONTIG_ALLOC_FAIL`. With `SIGEV_FLAG_UPDATEABLE`, `sigev_value` carries "The process ID of the newly created process" or of the dying one ([procmgr_event_notify_add()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_event_notify_add.html)).
- Verified as `qnxuser`:
  - Both events registered and arrived with the matching pid.
  - Creation arrived 0.46–0.56 ms after the `fork()` call started.
  - Death arrived 0.51–0.81 ms after `kill()`.
- This replaces polling `/proc` for process discovery.

### `/proc/<pid>/` and the memory accounting files

- **Per-process files:** `pmap` (vaddr, size, flags, prot, …, `rsv` = "how many bytes are billed to this process for the mapping"), `mappings` (per page), `vmstat` (`as_stats.rss`, `as_stats.anon_rsv`, `as_stats.rlimit_data` = "Number of private anonymous page mappings, regardless of any reservations"), `exefile`, `cmdline`, `ctl` ([pmap](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/pmap.html), [vmstat files](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/vmstat.html)).
- **Recommended C method:** `procmgr_value_*` for private memory, plus `devctl(DCMD_PROC_PAGEDATA)` on `/proc/<pid>/ctl` for shared mappings ([Using C library APIs to calculate memory reservations](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/vm_calculations_code.html)).
- **Permissions on our image:** every per-process file is `----------  root root`. `qnxuser` cannot read even its own `vmstat` (`EPERM`). A service that shows process names needs root (or `PROCMGR_AID_XPROCESS_QUERY`). **Not yet verified as root.**

### Least privilege: `procmgr_ability()`

"This function lets a process start running as root, set the abilities it needs, and then change its group and user IDs" ([procmgr_ability()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_ability.html)). The service can keep only `RLIMIT_PEER`, `SIGNAL`, `PATHSPACE` (to register `/dev/memgov`) and `XPROCESS_QUERY`, lock them, and drop the rest. The page notes a security policy (secpol) is the more robust option for production.

## (c) Use cases

1. **Automotive digital cockpit (chosen for the demo).**
   - The instrument cluster renderer must keep drawing frames.
   - The infotainment media indexer has a slow leak, and the navigation/voice cache spikes when a route is recalculated.
   - QNX's answer *between* VMs is the hypervisor: the cluster and infotainment can run in separate VMs so "a crash in infotainment should not take down the cluster" ([BlackBerry, 2017](https://blogs.blackberry.com/2017/06/a-trinity-of-core-components-enables-digital-cockpits-in-cars); [QNX Cabin](https://qnx.software/en/software/products-and-solutions/qnx-cabin)).
   - *Inside* one QNX OS instance, processes of different criticality still share one RAM pool with no OOM policy. Our tool covers that case.
2. **Medical device (patient monitor or infusion pump).**
   - Alarm and therapy control are critical. The UI, logging and an uploader whose queue grows while the network is down are not.
   - QNX OS for Safety 8.0 targets IEC 62304 Class C ([QNX OS for Safety](https://www.qnx.com/products/certified_os/safe-kernel.html)).
3. **Mobile robot.** The motor controller and planner are critical. Perception nodes (point clouds, camera frames) allocate in bursts, and a rosbag-style recorder grows its buffers.
4. **Industrial gateway.** The control loop is critical. MQTT/OPC UA queues grow without bound when the broker is unreachable.
5. **Developer tooling.**
   - Record a session on a test rig, replay it on the host, and see when each process grew, which limit stopped it, and what failed.
   - Then export the tuned classes as PLMS `rlimits` lines for production.

**Demo script: case 1**, because it is the most recognisable QNX scenario and maps one-to-one onto three synthetic workloads:

- `cluster` (critical): allocates per-frame buffers and must not miss frames.
- `media-indexer` (background): leaks.
- `nav-cache` (normal): spikes, and cooperates by dropping its cache when warned. This is the existing AM workload.

## (d) Policy model: discrete, continuous or hybrid

| Criterion | Discrete classes (critical / normal / background) | Continuous (any MB per process) | Hybrid: class + bounded parameters |
|---|---|---|---|
| Enforceable with QNX primitives | Directly: each class is an `RLIMIT_FREEMEM` tier, enforced by the kernel at allocation time | Directly: `RLIMIT_DATA` per process | Both: tier from the class, plus an `RLIMIT_DATA` cap inside the class's bounds |
| Contains one specific leaker | No, only bounds it collectively (all background processes share the tier) | Yes, precisely | Yes |
| Protects the critical process when the service is slow or down | Yes: tiers live in the kernel | Only if every other process is capped correctly | Yes (tiers), with caps on top |
| Easy to explain to a judge | Very ("background stops at 75% system usage") | Hard (a table of numbers) | Easy: the class explains *why*, the number says *how much* |
| Fit for an optimizer or AI | Good: a small, safe action space (classification) | Poor: unbounded action space and easy to starve a process | Good: choose a class, then a value clamped to that class's bounds by deterministic guards |
| Failure mode of a bad decision | Coarse but bounded | A wrong cap can break a process at once | Bounded by class limits and guards |

**Recommendation: hybrid.** This confirms your hypothesis, with one refinement: every class maps to concrete QNX primitives.

- **The class decides the kernel tier** (`RLIMIT_FREEMEM`) and the behaviour under pressure: who gets warned, who gets frozen, who may be terminated.
- **The continuous part is optional and bounded:** an `RLIMIT_DATA` cap within `[min, max]` for that class, used mainly to freeze a detected leaker at its current usage.

Layers by latency:

1. **Kernel tiers:** 0 latency, nothing to fail.
2. **memgov caps and warnings:** micro- to milliseconds after a trigger.
3. **The optimizer or AI:** seconds; it only proposes changes to class and bounds.

If memgov or the host disappears, the kernel tiers stay in force.

## (e) Planner: which solver, and why

Added after the first implementation, when the team asked for a solver and a fallback chain.

The planning decision is: one RAM budget (`RLIMIT_DATA` cap, or none) per normal/background process
and one tier per class, judged over the next 30 s. That is a **time-indexed multiple-choice knapsack**:
discrete choices, effects that add up linearly (memory held per class, memory refused at a tier,
reserve shortfall), and (options per process)^(processes) combinations.

| Option | Fit | Verdict |
|---|---|---|
| Exhaustive search over a small grid (what we had) | Exact over its grid, ~20 µs; but only 2^k freezes with k ≤ 3, no budgets | Kept as the fast heuristic, the warm start and the mock advisor |
| **MILP with HiGHS** | Natural formulation; HiGHS is the strongest open-source MILP solver (MIT license; used by SciPy and JuMP); C++ library with a Rust binding (`good_lp`) | **Chosen** |
| MILP with CBC, GLPK, lp_solve | Older, slower; GLPK is GPL (the repository is MIT) | No |
| CP-SAT (OR-Tools) | Excellent for scheduling, but a very large C++ dependency, weak Rust bindings, and no gain for a linear model | No |
| Pure-Rust MILP (`microlp`) | No native build; slower branch and bound | Kept as a build option (`--features microlp`) for machines without CMake |
| Heuristics (simulated annealing, genetic) | No optimality bound, harder to explain to a safety reviewer | No |

What we measured with `memgov-studio bench` (8 preloaded cases, this host): on quiet cases the MILP
solves in about 2 ms; with growing processes in 28–370 ms to optimality; with 12 and 41 processes it
stops at the 0.5% gap or the 0.8 s limit. Because it is warm-started with the grid's plan it is never
worse than the grid. It is clearly better when several processes grow at once (12 processes: cost
8,340 vs 30,642) or when a budget beats a freeze (a 20 MiB/s leak: 789 vs 2,324), because the grid can
only freeze.

Two modelling details came from comparing the MILP with the simulation:

- `RLIMIT_FREEMEM` checks **system-wide** use, so the normal tier must see background memory too. A
  first version that only counted higher classes chose plans the simulation scored worse than the grid.
- A cap's own cost must be counted (we charge a quarter of the class weight for memory a planned
  budget holds back). Otherwise a freeze costs nothing and a solver would freeze normal applications to
  protect the reserve.

Three more came from the scenario battery on the target:

- **Steps are not trends.** A 160 MiB cache filled in one second fitted as 65 MiB/s over 10 s, and the
  solver budgeted the cache and froze a browser with 400 MiB free. The slope now counts only sustained
  growth (every third of the window grows), the same test as memgov's leak rule.
- **Demand is censored at a cap.** A leak held at its budget looks flat, so the solver removed the
  "unneeded" cap and the leak ran into CRITICAL. A process pinned at its cap keeps its earlier trend,
  and removal is only considered once usage drops below the cap.
- **The reserve must sit above CRITICAL.** 128 MiB is 12.5% of 1 GiB, on the CRITICAL boundary (12%); a
  10 MiB forecast error crossed it. The reserve is now at least CRITICAL exit (15%) + 16 MiB.

## (f) Found while building the fallback chain

| # | Finding | Basis |
|---|---|---|
| 9 | `rename()` does not work inside `/dev/shmem` on our image (`mv` succeeds because it copies). State files there must be written in place, in one `write()`. | Verified |
| 10 | `/tmp` on our image is a symlink to `/data/var/tmp`, on disk (63 MB), not RAM. | Verified |
| 11 | `TimerTimeout(_NTO_TIMEOUT_SEND \| _NTO_TIMEOUT_REPLY)` before a `devctl()` detects a stopped resource manager in exactly the timeout: a `SIGSTOP`ped memgov was reported "status request not received within 1500 ms". A server stuck *inside* a handler stays reply-blocked (it never handles the unblock pulse), so memgov-guard also watches the probe thread. | Doc + Verified |
| 12 | `prlimit()` from root on another user's running process works for both `RLIMIT_DATA` and `RLIMIT_FREEMEM` (every enforcing run). | Verified |
| 13 | Shared memory (`shm_open` + `ftruncate` + `mmap(MAP_SHARED)`) is **not** in a process's `PRIVATE_MEM` (0.56 MiB reported while holding 564 MiB) and is **not** capped by `RLIMIT_DATA` (an 8 MiB cap: the process kept growing from 40 to 130 MiB with no failure). It **is** stopped by `RLIMIT_FREEMEM`: the background tier (75%) made its allocations fail at 75% system use (318 failures). Tiers are therefore the defense against shared-memory leaks. | Verified (scenario `shm-gap` and a direct test) |

## Still to verify

- Reading `/proc/<pid>/exefile` and `cmdline` with the abilities we keep after dropping root.
- Whether `procmgr_ability()` can keep `RLIMIT_PEER` + `SIGNAL` + `PATHSPACE` + `XPROCESS_QUERY` after `setuid()` to a non-root user.
- `PROCMGR_EVENT_CONTIG_ALLOC_FAIL` delivery (low priority).

## Sources

QNX SDP 8.0 documentation:

- [Memory management (System Architecture)](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/proc_memmgr.html)
- [mmap()](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/m/mmap.html)
- [Working with memory (Programmer's Guide)](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/memory.html)
- [Memory accounting](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/memory_accounting.html), [vmstat files](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/vmstat.html), [pmap](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/pmap.html), [Calculating memory reserved by a process](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/vm_calculations.html), [Using C library APIs to calculate memory reservations](https://www.qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.sys_arch/topic/vm_calculations_code.html)
- [prlimit()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/prlimit.html), [setrlimit()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/s/setrlimit.html), [getrlimit()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/g/getrlimit.html)
- [Resource constraint thresholds](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/process_resource_constraint.html)
- [procmgr_value_notify_add()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_value_notify_add.html), [procmgr_value_current()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_value_current.html)
- [procmgr_event_notify_add()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_event_notify_add.html), [procmgr_event_notify()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_event_notify.html), [Detecting the termination of daemons or of all processes](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.prog/topic/process_Termination_of_daemons.html)
- [procmgr_ability()](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.lib_ref/topic/p/procmgr_ability.html)
- [PLMS rlimits](https://qnx.com/developers/docs/8.0/com.qnx.doc.plms/topic/rlimits.html)

Use-case context:

- [BlackBerry: a trinity of core components enables digital cockpits (2017)](https://blogs.blackberry.com/2017/06/a-trinity-of-core-components-enables-digital-cockpits-in-cars)
- [QNX Cabin](https://qnx.software/en/software/products-and-solutions/qnx-cabin)
- [QNX OS for Safety](https://www.qnx.com/products/certified_os/safe-kernel.html)

Hackathon rules: reviewed from the Official Rules text supplied by the team (the site refuses automated fetches). The category, judging criteria and submission checklist are in [submission.md](submission.md).
