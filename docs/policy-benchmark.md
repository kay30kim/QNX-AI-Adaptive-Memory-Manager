# Step 15: repeated measured policy comparison

This continues the original **16-step roadmap**. The benchmark compares three
ways to control the same QNX cache workload:

| Mode | What runs |
| --- | --- |
| `rules` | The configured memgov rules and cooperative cache, without host policy updates |
| `solver` | Those same initial settings plus the Step 14 live solver |
| `hybrid` | Solver first; one asynchronous OpenAI proposal, with the existing fresh-state evaluation, trial and rollback guards |

`rules` is not an ungoverned OS or the workload's malloc/free `baseline` mode.
Every mode uses the same binary, initial 8 MiB cache, memgov configuration,
512 MiB QNX guest and two emulated CPUs. AI is allowed to keep the solver's
policy. An API response alone is not counted as an applied AI policy.

## Run and view

Open PowerShell in the repository, then run:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-live-advisor.ps1
```

The PowerShell launcher resolves the saved Python runtime, builds the QNX
programs and Rust evaluator, and reads `OPENAI_API_KEY` from the current process
or the local Windows user/machine environment. Do not paste a key into a source
file. Other PCs need their own local SDK/VM template configuration and key.

1. The command prints `Report: ...\measurements\policy-benchmark\...\report.html`.
2. Open that HTML file in a browser. It refreshes every two seconds while the
   experiment runs. No dashboard `A`/`M` key is needed for this command.
3. The current-experiment link opens the reused Step 14 live RAM/control page.
4. The main report fills in memory, latency and throughput bars after each
   **complete matched group**, not after every sample. Per-run completion,
   API tokens/response time, application and rollback counts are listed below.
5. When the terminal prints `Pairs: 3/3`, check the verdict in the report.
   `ai_not_applied_no_ai_savings_demonstrated` means the AI proposal never
   replaced the solver; it is not an AI optimization success.

The default makes nine fresh diskless VM runs: three matched groups of
rules/solver/hybrid, 1,750 requests per run, 20 ms pacing, seeds 42/43/44.
Each group uses one seed for all policies. The order rotates to reduce order
bias. Expect several minutes. There is at most **one API call per hybrid run,
three total**, with no API retries. An unsuccessful API run stops further calls
in that experiment. Ctrl+C ends this runner's VM and leaves a partial report.
Existing VMs are not reused or terminated.

Useful variants:

```powershell
# After a successful build; same full experiment.
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-live-advisor.ps1 -NoBuild

# No API traffic. Two modes only; this is explicitly not an AI comparison.
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-live-advisor.ps1 -NoBuild -NoApi

# One matched smoke test, not repeated evidence.
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-live-advisor.ps1 -NoBuild -NoApi -Repeats 1 -Requests 1500

# A separate burst experiment; never pool it with the steady experiment.
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-live-advisor.ps1 -NoBuild -Pattern burst

# Offline analysis tests (no VM or API).
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-policy-benchmark.ps1
```

`-Repeats` allows 1–10, `-Requests` 1,500–10,000, `-Pattern`
steady/burst/ramp, and `-Seed` a uint32 with room for each group. More repeats
increase the maximum API calls. `-Model` is optional. All phases remain paced
workloads; throughput includes pacing and should not be read as maximum capacity.

## Measurements and comparison rules

- Completion is read from the **finished workload**, including exit code,
  request count, sequence hash, output checksum, allocation failures, memgov
  connection state and cleanup. The VM is not cut off at an arbitrary duration.
- QNX `total - free` is guest used RAM. The process `private` field is reported
  separately from cached payload. None is substituted for another or for host
  VM working set.
- Memory means integrate successive samples over time. Samples without the
  workload exclude boot/cleanup; the observed span must cover at least 80% of
  workload elapsed time, with at least six samples and no gap over two seconds.
  The report stores coverage and observed policy exposure per run.
- Latency is the complete workload's per-request service **wall time** p99,
  excluding scheduled waits. A group bar averages the run-level p99s; it is not
  a percentile recomputed over all requests. Cold cache and initial controller
  observation are included identically for all modes; there is no prefilled
  measured cache or hidden warmup exclusion.
- Only complete groups with identical configurations, binary/config/controller
  hashes, completed request counts, sequence hashes and output checksums enter
  paired deltas. Failed/incomplete runs remain visible; a whole unmatched group
  is excluded instead of comparing its easiest surviving policy.
- API calls, reported tokens, response time, validated responses, actual AI
  applications, policy exposure and rollbacks are recorded separately. A failed
  call with no usage is **unknown**, not zero cost. Dollar cost is `null` because
  no verified billing rates are assumed. Provider billing remains authoritative.

The predeclared descriptive screen requires at least three complete groups,
actual AI application, a completed 15-second safety trial and at least 15 observed seconds of advisor mode in each
hybrid run, no rollback, at least 5% lower mean process private RAM than solver,
at most 5% p99 regression and at most 5% throughput loss in **every** group.
Passing is preliminary evidence for this workload, not a significance test or
proof that AI always wins. No applied AI proposal means no claimed AI saving,
even if host scheduling makes a hybrid run's measurements smaller.

The light, single-cache scenario may need no extra optimization. The current
solver and OpenAI share a constrained policy space and may select the same
settings. This benchmark measures that outcome rather than forcing a win.

## Files and remaining work

- `scripts/benchmark-live-advisor.ps1`: normal user entry point.
- `scripts/benchmark-live-advisor.py`: isolated VM runs, bounded API use, cleanup
  and artifact collection; reuses the Step 14 controller and boot builder.
- `host/policy_benchmark.py`: validation, time-weighted memory, paired analysis
  and the local HTML report.
- `measurements/policy-benchmark/<run>/experiment.json`: configuration, hashes,
  order, Git revision and whether the working tree contained changes.
- `report.html` / `report.json`: visual and machine-readable aggregate results.
- Each `pair-XX-mode/` contains `guest.log`, `workload.log`, `stream.ndjson`,
  `result.json` and the controller's live view, events, API and evaluation files.
  Generated measurements remain ignored by Git.

The single-cache benchmark is separate from the Step 9 map/media **mean service
wall-time** target of 500 microseconds. `tile_service.c` measures
`CLOCK_MONOTONIC` elapsed time around `serve()`; this is not a CPU-time clock.
Pressure scenarios, long runs and broader evidence remain before claiming
general memory savings. The next numbered implementation step is **Step 16:
AI coordination across multiple applications**; Step 15's stability and
performance work is still open.

## Recorded validation and findings

The nine-run experiment is saved in
`measurements/policy-benchmark/20261203-080534-c53d44/`.
It finished all nine VM executions, with **eight valid runs and two of three
complete matched groups**. All three API calls returned validated proposals;
none passed the improvement gate, so actual AI application was **zero**.
API usage was 2,575 tokens (2,195 input, 380 output); response times were
5,109–8,718 ms. The verdict is **`incomplete_evidence`**, not a passing
effectiveness result.

| Mode | Mean process private RAM (MiB) | Mean of run p99s (µs) |
| --- | ---: | ---: |
| Rules | 7.44 | 2,153.66 |
| Solver | 7.41 | 2,126.44 |
| Solver + OpenAI | 7.43 | 2,415.46 |

These bars use only the two complete matched groups. They do not show an AI
memory benefit or establish the cause of timing differences.

In `pair-03-rules`, the cooperative cache disconnected from memgov near request
1,533 and safely reduced capacity to zero. It still completed all 1,750 requests,
but its lower subsequent memory is **not** a successful optimization. The whole
third group is excluded. Existing logs did not preserve the failed IPC operation
or error, so the exact cause is not established. The cache now logs
`failure_stage`, `error` and the unchanged 100 ms RPC timeout on fallback;
`memgov_report()` preserves the devctl error in `errno`. These diagnostic changes
were made after the recorded comparison and do not retroactively repair it.
The benchmark includes this reason in future failed-run reports. A connection
failure remains a failed comparison; timeout and safety thresholds were not
relaxed to obtain a passing result.

An earlier partial experiment,
`measurements/policy-benchmark/20261203-075918-3ec359/`, detected dropped serial
command characters (`live-pn` instead of `live-plan`). The controller restored
rules, and the benchmark refused to report a completed three-group result.
The shared serial sender now paces individual bytes; the nine-run experiment
above had no controller rollback. That preliminary experiment used one API call
and 883 tokens, separately from the three-call/2,575-token result above.

The existing Step 9 reproduction was also rerun with
`scripts/verify-memory-control.ps1`, saved in
`measurements/memory-control/20261203-081549-e5ca0b/`:

- OTA's identical complete input/CRC used 8,949,760 private bytes without the
  budget and 1,282,048 with it (6.98× reduction). This is a budget mechanism,
  not an AI result.
- Both map/media services completed 375/375 requests with matching checksums;
  adaptive reclaim credited 89,128,960 bytes without over-credit or allocation
  failures.
- The **500 µs mean service target still failed**: static map/media means were
  1,057.2 / 1,470.7 µs; adaptive means were 1,535.1 / 1,532.5 µs. The reproduction
  correctly returned a failing status. This workload needs performance work.

Offline verification: 11 benchmark-analysis tests and 19 existing controller
tests passed. After the diagnostic changes, the existing QNX cache integration
passed 15 checks (`measurements/cache-memgov/20261203-081925-1a2a9c/`), including
logged connect/policy failures and safe cache fallback. The live fault drill
passed 18 checks (`measurements/live-advisor/20261203-082101-335608/`), including
the paced transport, actual synthetic-plan application, regression rollback and
lease expiry. These mechanism checks are separate from measured AI effectiveness.
The original 16-step table therefore marks comparison tooling as implemented
and effectiveness/stability validation as remaining.

A post-diagnostic, API-free seed-44 replay at
`measurements/policy-benchmark/20261203-082231-296d22/` completed both rules and
solver runs (1/1 matched group). It did not reproduce the disconnect. It is
kept separate from the original three-mode experiment and does not replace its
failed group or establish that the intermittent failure is fixed.

Suggested commit: `feat: add QNX policy benchmarks and failure diagnostics`
