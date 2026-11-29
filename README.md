# memgov: RAM policies for QNX 8.0

**memgov keeps the processes that must not fail running when other processes leak or spike memory.**

It is a resource manager on QNX 8.0 (`/dev/memgov`) that:

- gives every process a memory class;
- enforces it with QNX's own primitives (`RLIMIT_FREEMEM` tiers, `RLIMIT_DATA` caps, procmgr memory triggers);
- warns cooperative processes so they release caches;
- streams every decision, with its reason and latency, to **memgov studio**.

memgov studio is a Windows tool that shows the system live, records and replays sessions, and runs a
predictive optimizer that tunes the policies. Nothing in the kernel is changed, and no DDK is used.

![memgov studio during the managed run](docs/img/memgov-studio.png)

## Results: same 60 s digital-cockpit scenario on the same QNX 8.0 VM

The scenario:

- `cluster`, the instrument-cluster renderer (critical, 60 fps), needs a 4 MiB frame buffer every frame.
- `media-indexer` leaks 20 MiB/s.
- `nav-cache` spikes to 160 MiB every 8 s.
- At 25 s, `ota-update` asks for 600 MiB at once.

Exact values come from [docs/sessions/report.md](docs/sessions/report.md), generated from the two recorded
sessions in [docs/sessions/](docs/sessions/).

| | memgov observing only (dry-run) | memgov enforcing |
|---|---|---|
| Cluster frames lost to memory (allocation failed) | **1756** of 3494 | **0** of 3495 |
| Minimum free RAM | 1,499,136 B (1.4 MiB) | 251,711,488 B (240.1 MiB) |
| Time at CRITICAL (< 12% free) | 32.0 s | 0.0 s |
| Leaking process | grew to 579.7 MiB | frozen at 36.6 MiB, 1.6 s after it started |
| OTA download buffer | 337.2 MiB, then allocations failed | 539.6 MiB; held by the background tier |
| memgov CPU / RAM | 0.072% of one core / 2.9 MiB | 0.121% of one core / 2.9 MiB |
| Decision latency (trigger to limit applied), p50 / p99 | 32 / 1642 µs (would-be) | 62 / 492 µs |

Late frames (a frame ending after its 16.7 ms deadline) are timing jitter of the VirtualBox VM, not
memory. The cluster alone, with no other load, already shows about one per second. Under load the
rate is the same in both runs: 45 vs 82, where the dry-run count is lower only because half of its
frames failed instantly at allocation.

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
| [`src/memgov/memgov.c`](src/memgov/memgov.c) | QNX 8.0 (root) | Resource manager at `/dev/memgov`: observes, decides, enforces, streams NDJSON |
| [`src/memgov/memgov_policy.h`](src/memgov/memgov_policy.h) | QNX and host | Portable policy engine: classes, leak detector, pressure levels, guards |
| [`src/memgov/memgovctl.c`](src/memgov/memgovctl.c) | QNX 8.0 | CLI: `status`, `top` (text view), `stream` (host link), `set-proc`, `set-tier` |
| [`src/libmemgov/libmemgov.h`](src/libmemgov/libmemgov.h) | QNX 8.0 | Client library: subscribe to pressure warnings, report what was released |
| [`src/demo/`](src/demo/) | QNX 8.0 | Cockpit workloads: `cluster`, `nav-cache`, `mem-hog` (as `media-indexer`, `ota-update`) |
| [`host/memgov-studio/`](host/memgov-studio/) | Windows | Rust tool: live web UI, record/replay, optimizer, `report`, PLMS export |

### How it uses QNX

Every item below is in the code; the file and function are given so reviewers can check them.

- **Resource manager and message passing.**
  - `/dev/memgov` is registered with `resmgr_attach()`, with custom `io_read` and `io_devctl` handlers (`memgov.c`: `main`, `mg_read`, `mg_devctl`).
  - The telemetry stream is a blocking `read()` that is replied to later with `MsgReplyv()` (`stream_reply`).
  - All inputs arrive in one dispatch loop (`dispatch_block`/`dispatch_handler`), so the service needs no locks.
- **Kernel memory triggers.**
  - `procmgr_value_notify_add(PROCMGR_VALUE_FREE_MEM | TRIGGER_DOWN/UP)` sets the pressure-level boundaries (`arm_level_triggers`).
  - `PROCMGR_VALUE_PRIVATE_MEM | TRIGGER_UP` catches fast growth in each process (`arm_grow`).
  - `procmgr_value_current()` gives exact private memory per PID (`value_now`).
- **Process events.** `procmgr_event_notify_add(PROCMGR_EVENT_PROCESS_CREATE / _DEATH / _CONTIG_ALLOC_FAIL)`
  with `SIGEV_MAKE_UPDATEABLE`, so the pulse carries the PID (`arm_process_events`).
- **Registered events and pulses.** `MsgRegisterEvent(…, SYSMGR_COID)` for kernel events, `pulse_attach()`,
  and a `timer_create()` pulse for 2 Hz sampling (`make_pulse`, `start_timer`).
  - Clients register their warning event on their memgov connection and memgov delivers it with `MsgDeliverEvent()` (`libmemgov.h`: `memgov_connect`; `memgov.c`: `notify_subscribers`).
- **Resource limits on other processes.**
  - `prlimit()` with `PROCMGR_AID_RLIMIT_PEER` sets `RLIMIT_FREEMEM` class tiers, which the kernel enforces at allocation time, and `RLIMIT_DATA` caps (`set_limit`).
  - We verified on the target that a cap at or below current usage freezes growth without killing (research finding 4).
- **Priorities.** memgov and the cluster run with `SCHED_RR`/`SCHED_FIFO` priorities (`pthread_setschedparam`).
- **Build.** qcc / `gcc_ntox86_64` from SDP 8.0 ([`scripts/build-qnx.ps1`](scripts/build-qnx.ps1)).
- **Launch-time policies.** `memgov-studio plms` exports the tuned classes as PLMS `rlimits` lines
  ([example](docs/sessions/plms-rlimits.txt)).

### Policy model: classes with bounded parameters

| Class | Example | Kernel tier (`RLIMIT_FREEMEM`) | Cap (`RLIMIT_DATA`) | Under pressure |
|---|---|---|---|---|
| critical | `cluster` | none | never | never touched |
| normal | `nav-cache` | 90% (optimizer: 85–95%) | only if it leaks, or at CRITICAL | warned; frozen at CRITICAL |
| background | `media-indexer`, `ota-update` | 75% (optimizer: 60–85%) | when it leaks or at LOW | frozen; `SIGTERM` if `killable` and CRITICAL persists |
| unmanaged / protected | system daemons, `sshd` | untouched | never | observed only |

Classes come from executable-name rules ([`config/memgov-cockpit.conf`](config/memgov-cockpit.conf)).

- **Leaks.** A leak is sustained growth: at least 32 MiB in 5 s, never dropping, and every third of the
  window growing. Spikes and one-off jumps are not leaks.
- **Pressure levels.** Levels have hysteresis: LOW below 25% free and back above 30%; CRITICAL below 12%
  and back above 15%.
- **Unfreezing.** Each new freeze of the same process doubles its wait before unfreezing.
- **Guards.** Every request goes through the same guards:
  - protected processes are never changed;
  - the critical class is set by configuration only;
  - tiers stay within their bounds;
  - 5 s cooldown per process;
  - at most 2 remote changes per second;
  - dry-run is available.

### Optimizer (host)

Every 5 s, memgov studio does the following:

1. **Models** each managed process: current usage, growth rate (regression over the last 10 s), recurring peak, and cap.
2. **Simulates** the next 30 s under every policy set: normal tier × background tier × which growing processes to freeze (30 to 240 sets, about 20 µs).
3. **Keeps the cheapest set.** The cost weights memory the critical class could not get (×1000), time spent below a 128 MiB reserve (×50 per MiB·s), normal deficit (×10), background deficit (×1), number of changes, and unused tier headroom.

Proposals are ordered (freezes first, then tightening, then relaxing) and pass host guards before
memgov's own guards. In the managed run the optimizer saw `media-indexer` growing 18.8 MiB/s and froze it
1.6 s after it appeared, at 36.6 MiB. memgov's reactive leak rule needs a 5 s window: in the dry-run
baseline it fired at 4.0 s, when the leak held 81.7 MiB.
The AI advisor stays outside the real-time path behind the same proposal interface; see
[docs/architecture.md](docs/architecture.md#ai-advisor-design-not-implemented).

## Build and run

**Tested setup**

| | |
|---|---|
| QNX | QNX OS 8.0.0 (build 2026/10/30), x86_64 |
| Target | VirtualBox VM, 2 vCPUs, 1 GiB RAM, host-only network. QEMU x86_64 should work the same way but was not tested. |
| Toolchain | QNX SDP 8.0, `qcc -Vgcc_ntox86_64` (GCC 12.2), static binaries |
| Host | Windows 11, PowerShell 5.1, OpenSSH client, Rust 1.96 (memgov studio), MinGW gcc (host unit tests) |

**Target access.** memgov must run as root (`prlimit()` on other processes and per-process `/proc` need it).
The scripts use key-based SSH as `root` and as `qnxuser`. To install your key for root once:

```powershell
scp ~/.ssh/id_ed25519.pub qnxuser@<vm-ip>:/tmp/root-key.pub
ssh -t qnxuser@<vm-ip> "su root -c 'mkdir -p /data/home/root/.ssh && cat /tmp/root-key.pub >> /data/home/root/.ssh/authorized_keys && chmod 700 /data/home/root/.ssh && chmod 600 /data/home/root/.ssh/authorized_keys'"
```

**One command for the whole demo.** It builds, deploys, runs the baseline and managed scenarios,
records both and prints the comparison:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\demo.ps1 -Scenario both -Seconds 60 -HostAddress <vm-ip> -Open
```

**Step by step**

```powershell
scripts\build-qnx.ps1                                     # memgov, memgovctl, demo workloads, target tests -> .build\qnx
cd host\memgov-studio; cargo build --release; cd ..\..    # memgov studio -> host\memgov-studio\target\release
scp .build\qnx\memgov .build\qnx\memgovctl config\memgov-cockpit.conf root@<vm-ip>:/data/home/root/memgov/
ssh root@<vm-ip> "cd /data/home/root/memgov && nohup ./memgov -c memgov-cockpit.conf > /tmp/memgov.log 2>&1 &"
host\memgov-studio\target\release\memgov-studio.exe live --host <vm-ip> --record my-run --open
```

On the target, `cat /dev/memgov` prints the status table and `memgovctl top` refreshes it.
`memgovctl set-tier background 700 reason=...` changes a policy by hand, with the same guards as the optimizer.
`memgov -n` runs in dry-run: it decides and logs, but changes nothing.

**Record and replay.** `live --record <name>` writes `sessions/<UTC>-<name>/`:

- `meta.json`;
- `stream.ndjson`, every record exactly as received;
- `system.csv` and `processes.csv`, exact bytes and ns;
- `summary.json`.

Then:

```powershell
memgov-studio replay docs\sessions\cockpit-managed --speed 2 --open      # watch it again
memgov-studio report docs\sessions\cockpit-baseline docs\sessions\cockpit-managed
memgov-studio optimize docs\sessions\cockpit-managed                      # what the optimizer would do, offline
memgov-studio plms config\memgov-cockpit.conf --session docs\sessions\cockpit-managed
```

## Tests

| Command | What it checks | Last result |
|---|---|---|
| `gcc -std=c99 tests\memgov_policy_test.c -o t.exe; .\t.exe` | Policy engine on the host: config, classes, levels, leak vs spike vs jump, freezes, backoff, termination, every guard | `MEMGOV_POLICY_TEST_PASS` |
| `.build\qnx\memgov_policy_test` on the target | The same tests built with qcc | `MEMGOV_POLICY_TEST_PASS` |
| `cd host\memgov-studio; cargo test --release` | Optimizer, host guards, proposal order, recorder/CSV exactness, store, report | 11 passed |
| `scripts\test-memgov.ps1 -HostAddress <vm-ip>` | On the VM over SSH (start, leak freeze of another user's process, each guard, host disconnect, limits restored) | 18 passed, 0 failed |
| `scripts\demo.ps1` | End-to-end A/B scenario | table above |

## Limitations

- **Platform coverage.** Tested on one x86_64 VirtualBox VM. Not yet on QEMU or real hardware.
- **Lowering a limit below usage.** The 8.0 docs say this should fail with `EINVAL`, but our build accepts it for `RLIMIT_DATA` and `RLIMIT_AS`. memgov relies on the observed behaviour (a freeze that blocks growth without reclaiming); on a build that refuses, the fallback is a cap at current usage.
- **Freezing cannot reclaim memory.** A frozen process keeps what it holds. Only cooperative release (libmemgov) or termination give memory back.
- **Simple models.** The leak detector and the optimizer's demand model are deliberately simple and explainable. A slow leak (< 32 MiB per 5 s) is left to the tiers.
- **Root and processes started before memgov.** memgov needs root. Processes it did not see start get their class within one 500 ms tick of exec.
- **PLMS export is untested.** `plms` is not installed on our VM image, so the generated lines were not loaded by PLMS.

## Repository layout

```
src/memgov/        memgov (resource manager), memgovctl, policy engine, /dev/memgov API
src/libmemgov/     client library (header-only C)
src/demo/          cockpit workloads
src/probes/        qnx_primitives_probe.c: the research probe behind docs/research.md
host/memgov-studio Rust host tool (web UI in web/index.html)
config/            memgov policy for the cockpit demo
scripts/           build-qnx.ps1, demo.ps1, test-memgov.ps1 (+ earlier workload scripts)
tests/             memgov_policy_test.c (+ earlier workload tests)
docs/              research.md, architecture.md, demo-script.md, sessions/ (example recordings), img/
docs/workload-lab.md  the earlier workload, cache, pool and AI-pipeline work (previous README)
```

## Documentation

- [docs/research.md](docs/research.md): QNX 8.0 memory primitives, verified on the target, and the policy-model choice.
- [docs/architecture.md](docs/architecture.md): design, data flow, API, guards, and the AI advisor design.
- [docs/demo-script.md](docs/demo-script.md): the 2–3 minute video script.
- [docs/submission.md](docs/submission.md): Devpost category, judging criteria and requirements checklist.
- [docs/sessions/](docs/sessions/): recorded baseline and managed sessions, the report, offline optimizer output, PLMS export.

## License

MIT; see [LICENSE](LICENSE).
