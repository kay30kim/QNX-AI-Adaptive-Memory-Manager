# Step 16: coordinated memory control across applications

This extends the original 16-step roadmap. The dedicated lab runs three
independent QNX processes under one solver/OpenAI policy. It uses the existing
joint Rust optimization, proposal validation and QNX `live-plan` protocol.
It does not change the QNX kernel or manage all memory in the operating system.

| Application | Class | Initial cache payload capacity | Policy participation |
| --- | --- | --- | --- |
| `safety-ui` | critical | 2 MiB | Included in observation and health guards; never capped |
| `nav-cache` | normal | 8 MiB | Normal tier and optional process cap |
| `media-cache` | background | 12 MiB | Background tier and optional process cap |

These are **synthetic workload instances** of `memory_workload`, with separate
PIDs, seeds, caches and logs. In particular, this lab's `nav-cache` alias is not
the separate `src/demo/nav_cache.c` navigation application. Each instance serves
3,000 deterministic requests; all three must complete and clean up successfully.

## Run and view

For an interactive QNX shell and the live Studio dashboard, use the separate
[manual demo](manual-demo.md). It lets the user start applications, toggle the
host solver and explicitly request one OpenAI proposal at a time. The automated
launcher below remains the reproducible three-app verification entry point.

This launcher owns VM boot, application startup and shutdown. It does not attach
the OpenAI controller to a manually booted VM or provide an interactive shell
for starting and stopping workloads under that controller. The existing
`menu.ps1` dashboard and `run-memory-workload.cmd` manual shell are separate
entry points: menu `A` shows saved analysis and `M` toggles memory metrics;
neither enables this live OpenAI controller.

From the repository folder in PowerShell:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-multi-advisor.ps1
```

1. The script builds the QNX programs and shared Rust evaluator.
2. It starts its own diskless QEMU VM (512 MiB, two virtual CPUs) and the three
   applications. You do not need to boot QEMU, connect SSH, start the terminal
   dashboard, or press A/M yourself. Existing VMs are not taken over.
3. The browser opens `status.html`. It refreshes every two seconds and shows
   guest RAM, three separate process RAM bars, cache capacity, cap, health,
   solver/AI application counts and the policy log.
4. Once every application has five fresh successful health reports and at least
   100 completed requests, the lab
   allows a 40-second control window. The solver continues while at most **one
   real OpenAI request** runs asynchronously. The API key is read on this PC;
   keys are not distributed through Git or passed into the guest.
5. The controller releases the entire policy while all applications are still
   running, checks that QNX restored its rules, then collects each complete log.
   The run normally takes about 75–100 seconds after building. The browser marks
   finished measurements as saved results rather than continuing to imply live data.

Read the `PASS`/`FAIL` checks in the page and the terminal exit status. Artifacts
are saved under `measurements/multi-advisor/<run-id>/`, which is ignored by Git.
Open the printed absolute `status.html` path again to revisit the result.
`report.json` has checks, app metrics, API token accounting and input hashes;
`stream.ndjson`, `events.ndjson` and the three application logs provide evidence.

Optional commands:

```powershell
# No API calls: solver and multi-application connection checks.
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-multi-advisor.ps1 -NoApi

# Explicit synthetic fault injection; no API calls.
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-multi-advisor.ps1 -FaultDrill

# Host tests, or host tests plus the QNX fault drill.
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-multi-advisor.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-multi-advisor.ps1 -Qnx
```

Use `-NoBuild` only after building the current sources; use `-NoBrowser` for an
unattended run. `-Model` selects the existing API integration's model parameter.

## Shared control and recovery

- All three names, classes, PIDs and process start identities must match. A
  missing, duplicated, restarted or additional controlled application invalidates
  the cohort. Even the critical application's identity and health are checked.
- A solver or AI plan must use a snapshot that includes all three applications.
  The same whole-policy command carries both class tiers and any process caps.
  A reply alone does not confirm application: a newer sample must show the
  correct holder, mode, both tiers and every proposed cap.
- Critical/unmanaged caps, caps below current private usage and invalid target
  identities remain forbidden. QNX prevalidates the entire batch before changing
  policy metadata. Kernel enforcement is not a general atomic transaction;
  enforcement failures still require fallback/readback.
- One application failing or missing fresh health releases **the whole shared
  lease** in either mode. During an AI trial, three consecutive degraded service
  reports from any application also release it. The existing 25%/500 µs p99
  threshold and 20% throughput-loss threshold compare against the preceding
  solver state. Solver is the baseline, not itself an AI trial. These guards are
  not the tighter Step 15 performance acceptance criteria.
- No independent heartbeat thread keeps a failed host loop alive. The existing
  three-second QNX lease expires if the controller disconnects. After a guard
  failure this lab requires a fresh run rather than silently dropping one app.
- A valid API proposal is still only a candidate. Fresh shared evaluation must
  show meaningful predicted improvement without reserve or per-class service
  degradation; ties retain the solver. The existing freshness/deadline/score
  thresholds have not been loosened for this lab.

The three-app lab uses `--health-window 100`: the p99 and throughput are
recomputed from the most recent 100 raw requests, still reported every ten
requests. This gives p99 a full 100-request sample rather than treating the
maximum of ten requests as a stable tail estimate. The original single-app
default remains ten; neither the 25%/500 µs limit nor the three-report guard is
relaxed. The 100-request windows overlap, so three reports are consecutive
observations, not three independent statistical samples.

The cache client now sends reclaimable-memory reports when the value changes,
and reconciles the value immediately after acknowledging reclamation. The
governor stores this value until it changes; it is not a heartbeat. This removes
redundant reports from three clients that previously accumulated in the serial
output queue. This lab requests periodic full-process samples every **1,000 ms**
instead of the single-app lab's 500 ms, keeping three apps' health reports and
full process snapshots within the UART's bandwidth. Policy application still
emits immediate readback. Health reports, request pacing, the two-second
confirmation deadline, the three-second lease and sequence-gap checks are
unchanged. The client logs `reclaim_reports` in its final summary, and the host
logs `cohort_policy_readback.elapsed_ms` for each confirmed policy.

The fault drill deliberately sends a batch with a stale identity on its second
application, checks rejection without a partial write, then bypasses ranking
**only for a labelled synthetic actuator test**. It applies two process caps,
checks both readbacks and cooperative cache reductions, injects one critical-app
failure report, and confirms both caps and tiers are restored. The injected
health event is in the host test path; each app's actual final log must still
show zero allocation failures and a complete cleanup.

## Interpretation

The process bars show QNX private memory with a common scale; the separate cache
number is payload capacity reported by that app. Neither is the host QEMU
process working set. A stable workload may legitimately leave the bars steady.
Last observations remain labelled after a process exits. Guest RAM may remain
above the sum of these three processes because QNX and other services use memory.

This is a **three-application integration and recovery demonstration**, not a
matched rules/solver/hybrid performance experiment. Full-run app timings include
startup, controlled operation and the final rules-only period. They must not be
reported as an AI-versus-solver speedup or memory saving. Applying a synthetic cap
does not establish an OpenAI benefit.

Step 15 now has a [multi-app campaign](multi-app-benchmark.md) covering steady,
burst and pressure patterns and three planned 10-minute runs. The latest full
rerun passed 29/30 jobs and 9/10 groups: the hybrid soak still had two RPC-timeout
disconnections despite no recorded standby events. Long-run stability and
evidence that a real AI policy improves memory without service regression remain.
The separate Step 9 service-time target also remains open. Arbitrary third-party
applications need their own health reporting and cooperative cache/buffer hooks;
the three test executables do not make every QNX application adaptive.

## Recorded verification (2026-12-03)

| Run | Result | What it establishes |
| --- | --- | --- |
| `20261203-120547-2c9e1a` | 16/16 checks passed; synthetic fault drill | A stale second app rejects the whole batch; two valid caps are confirmed; one critical-app failure releases both caps and restores tiers |
| `20261203-120738-d63a04` | 12/12 checks passed; real API | Three-app observation reaches OpenAI, solver applies, proposal validates and is evaluated, all apps finish, no unexpected rollback or telemetry gap |

Each run completed 3,000 requests per app (9,000 total), with zero actual
allocation failures and verified cleanup. In the synthetic drill, cache payload
capacities changed from 8 to 5.75 MiB and 12 to 6.875 MiB. These reductions were
caused by the **test caps**, not by OpenAI. Solver readback took 500 ms and joint
test-policy readback took 688 ms, within the unchanged two-second deadline.

The real API call returned in 5,704 ms and reported 985 tokens (856 input,
129 output). Shared evaluation was a tie: both predicted costs were zero.
The controller recorded `no_meaningful_improvement`, kept the solver and applied
**zero AI policies**. This is a verified integration result, not AI memory savings.

The evidence folders also retain the failed development attempts:

- `20261203-114250-4ebe1a`: sandbox blocked QEMU's loopback connection before boot.
- `20261203-115211-1e6d47` and `20261203-120043-beae1a`: the initial implementation
  added a relative p99 comparison to the solver baseline. Variable cache misses
  triggered that additional guard. The final implementation retains Step 14's
  original solver-as-baseline / AI-trial service comparison; failure and freshness
  checks still apply in both modes.
- `20261203-115555-f20779`: confirmation delay and telemetry gaps under serial
  load. `20261203-120318-85594b` no longer lost records after duplicate reclaimable
  reports were removed, but full samples every 500 ms still delayed confirmation.
  The final lab's 1,000 ms periodic samples plus immediate policy readback fit
  the link; subsequent fault and real-API runs passed without changing deadlines.

Host coverage includes 13 multi-app guard/view tests and the existing 22 controller
plus three transport tests. The 48-case QNX workload suite passes, including the
new raw-request rolling-percentile checks in `tests/workload_telemetry.cpp`.
The existing 15-case QNX cache budget/reclaim/fallback suite also passes with the
reduced duplicate reporting (`measurements/cache-memgov/20261203-120949-f6bb44`).

Suggested commit: `feat: coordinate guarded AI memory policies across QNX applications`
