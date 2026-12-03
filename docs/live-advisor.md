# Step 14: solver-first control with guarded OpenAI trials

This continues the original 16-step roadmap. Step 13 compares proposals without
application. **Step 14 applies the solver to a running QNX guest, asks OpenAI
asynchronously, re-evaluates a candidate on fresh measurements, and trials it
only when the guards accept it.** Degradation releases the target lease, restores
configured rules and allows a fresh solver calculation after a cooldown.

The implementation is a dedicated Windows/Python runner using the **same Rust
solver and simulator** as Step 13, and the existing QNX memgov enforcement and
lease fallback. It does not replace Studio's older mock-advisor loop. It runs a
new diskless QEMU guest, with no NIC, for a bounded experiment; existing VMs are
not connected or modified. Arbitrary remote deployment and multi-application AI
coordination are not claimed by this lab.

## Run and watch

From the repository directory in PowerShell:

```powershell
$env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User')
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-live-advisor.ps1
```

The launcher builds the evaluator and QNX programs, then runs the lab for 60
seconds. Prerequisites are the same local Python, Rust, QNX SDP, QEMU and sibling
`qnx-hello-vm` boot template as Step 13. It starts `memory_workload --memgov
--live-cache` with an 8 MiB cache ceiling and 50 scheduled requests/second.

1. Find the printed **`Live view: ...\status.html`** path and open that file in a
   browser while the script is running. No menu key is required.
2. The page refreshes every two seconds: actual guest RAM use, current control
   state, confirmed applications, rejected candidates and rollback events.
3. At the end, inspect `report.json` and `events.ndjson` in the same folder. The
   page stops refreshing and clearly labels the saved result.

The original menu's `L`, `M` and `A` retain their documented meanings. The Step 14
view is opened through this launcher, not those older dashboard keys.

By default there is **at most one billable API request** in a run, with no retries.
No key is needed for `-NoApi` or `-FaultDrill`. `-MaxApiRequests 1..6` explicitly
raises the request budget; requests are separated by at least 30 seconds. The
key stays in the host API process and is excluded from evaluator/guest/build
helper environments. Reports contain token usage, not an invented money price.

```powershell
# Solver and actual QNX policy application, with no API:
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-live-advisor.ps1 -NoApi

# Actuator/fallback fault drill, with synthetic candidates and no API:
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\run-live-advisor.ps1 -FaultDrill

# Host guards and asynchronous orchestration tests, with neither API nor VM:
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-live-advisor.ps1

# Include the QNX fault drill:
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-live-advisor.ps1 -Qnx
```

`-Seconds 20..600`, `-Model`, `-PythonExe` and `-NoBuild` are available. Use
`-NoBuild` only with current binaries. The default is 60 seconds; very short
runs may finish before an API response, so inspect the report rather than
assuming every request reached evaluation. Ctrl+C releases the lease and stops
only the lab's own QEMU process. A killed/hung host stops renewing the lease;
the target restores rules on its own after three seconds plus its tick delay.

## What the controller checks

The solver has its own bounded worker; the API has a separate single-flight
worker. The event loop continues ingesting telemetry and renewing the lease
while an API call waits. The Rust backend is microlp by default and is named in
Step 13 output. Planning is attempted every three seconds; a missed two-second
solver deadline falls back to rules. A stuck worker cannot spawn an unbounded
number of replacements.

An AI response must pass the existing strict JSON contract and request/hash
validation, then these additional checks:

- At most 15 seconds since the request; API socket timeout 12 seconds. Original
  and current governor/process identities must match, including process start
  times. Existing cap ownership must not change. Material memory/pressure changes
  discard the proposal.
- Recompute the solver from **current** QNX history. Score both candidates using
  the shared full-precision simulator. Require improvement of at least 5% and
  10 score units; predicted reserve, per-class deficits and budget penalties may
  not get worse. A tie keeps the solver.
- Every managed noncritical service must have fresh health reports, at least
  five windows, zero allocation failures and positive throughput. Currently the
  dedicated C++ cache workload supplies these reports. Missing health is not
  interpreted as healthy and prevents AI application.
- The final result must still be fresh, and current target preconditions must
  pass. No explanation/model text becomes a shell command.

The new `DCMD_MEMGOV_LIVE_PLAN` (API version 4) validates the entire batch before
changing policy metadata. It checks the `ai-live` lease, guest monotonic age
(two seconds), governor identity, expected tiers, bounds, current free RAM,
process start times/classes/ownership, minimum cap, current usage and configured
cooldown/rate limits. Critical, protected, unmanaged and rule-budgeted processes
cannot be capped by this path. A cap below current private usage is rejected:
lowering RLIMIT_DATA does not reclaim existing allocations.

Only two tiers and at most four cap changes fit one batch. The lab permits at
most six remote changes per second and retains the five-second per-process
cooldown. Kernel operations are **not** an atomic transaction: enforcement
errors trigger fallback. Success needs a matching request-ID reply **and a
new telemetry readback**. Sequence gaps stop control, so a dropped enforcement
error is not silently treated as success. Existing manually stricter limits
remain governed by memgov's original ownership/restoration rules.

## Trial, rollback and meaning of the result

The trial watches actual allocation failures, per-window service p99,
throughput, free RAM, process identity and telemetry freshness. It rolls back on
any new allocation failure, pressure/reserve regression, identity change or
missing health/telemetry. Three consecutive windows with p99 above both the
baseline-relative allowance (25%) and the absolute allowance (500 microseconds),
or throughput below 80% of baseline, also roll back. The p99 window contains
only ten requests: it is a conservative local guard, **not** a statistically
established tail-latency benchmark.

Fifteen seconds without a guard failure completes the initial trial; monitoring
continues afterwards. It does not prove AI superiority. Rollback releases the
lease first, restoring configured tiers and clearing only remote caps. Once
QNX confirms that restoration, a new solver calculation can resume. It does
not blindly reinstall an obsolete solver plan after processes have changed.

| State/event | Meaning |
| --- | --- |
| `warming_up` | Collecting sufficient history |
| `policy_confirmed`, mode `solver` | Solver settings confirmed in QNX |
| `api_started` | Proposal requested; solver/heartbeat continue |
| `ai_rejected` | Reason recorded; no candidate policy applied |
| `ai_trial` | Validated candidate applied and under observation |
| `advisor` | Initial local trial passed; guards continue |
| `rollback_requested` / `rollback_confirmed` | Restore requested / QNX readback confirmed |
| `stopped_rules_confirmed` | Experiment ended with target rules restored |

Results are ignored local files under `measurements/live-advisor/<run>/`:
`guest.log`, `stream.ndjson`, `events.ndjson`, `status.json`, `status.html`,
`report.json`, `evaluation-01.json` after fresh scoring, and `api-01/` when an API
request was made. The evaluation file retains the exact sample window, solver
plan and scores used for admission. The API subreport uses
the existing shadow transport and correctly says that **that transport** did
not apply a policy; live application is recorded separately in controller events.
The fault drill labels all injected candidates/failures as synthetic and never
claims that they came from OpenAI or beat the solver.

## Verified integration

On 2026-12-02 (Vancouver), the real API run
`measurements/live-advisor/20261202-235703-17a2f0/` passed all four completion
checks. The solver was applied first. While the API waited, additional solver
calculations completed. OpenAI (`gpt-6.1-terra`) returned the same plan after
5,453 ms, using 905 tokens (744 input, 161 output). Fresh evaluation scored
both plans at **0.0** (the solver settings were already in force), so the
controller rejected promotion with `no_meaningful_improvement`. No AI policy
was applied in that real API run; the guest returned to its configured rules
on shutdown.

The separate synthetic fault drill verifies actual tier/cap application,
rejection without partial policy writes, injected-failure rollback, and
independent lease-expiry recovery. Unit tests cover the stricter acceptance
gate, stale replies/identities/measurements, service regressions, sequence loss,
and non-blocking API work. These establish the control mechanism. The
[Step 15 benchmark](policy-benchmark.md) now provides repeated matched-workload
memory/latency/token comparisons; its verdict must be checked separately from
these mechanism tests. **Step 16** still needs AI coordination across multiple applications.

Validation in this implementation:

| Check | Result |
| --- | --- |
| Host live controller tests | 19 passed |
| Existing shared-solver/contract/API/shadow suites | 55 passed; one diagnostic Rust test ignored |
| Existing QNX workload suite | 48 cases passed |
| Existing cache/memgov integration | 15 checks passed (`measurements/cache-memgov/20261202-235911-236bb7/`) |
| QNX live fault drill | 18 checks passed (`measurements/live-advisor/20261203-000130-fa6c56/`) |
| Actual OpenAI + running QNX | Four completion checks passed; one request, solver retained |

The fault drill includes expired timestamps, reused process identity, protected
processes, too-small caps and out-of-bounds tiers. Each rejection is followed by
an independent sample confirming no partial policy change. A synthetic trial
then sets a 16 MiB remote cap and different tiers, injects an allocation-failure
health signal, and checks restoration; the memory limit changes and restoration
are real, while the candidate and failure signal are test inputs.

Suggested commit: `feat: apply guarded AI policies asynchronously with QNX rollback`
