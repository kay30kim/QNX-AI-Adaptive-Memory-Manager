# Compare OpenAI and the solver using measured QNX data

This step connects **actual memgov measurements** to OpenAI and scores the AI and
MILP plans on the **same frozen snapshot**, using the existing Rust
`optimizer::simulate` function. It produces a local HTML bar chart and JSON audit
report. It does not send either proposed plan to QNX.

The reported winner has the lower **predicted cost**. This is not a measured
memory-saving percentage, an A/B performance result, or proof of a global optimum.

## Run on this Windows PC

In PowerShell, from the repository directory:

```powershell
$env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User')
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\compare-qnx-ai.ps1 -CaptureQnx
```

This builds the evaluator and QNX programs, boots a **new diskless, headless QEMU
guest with 512 MiB RAM**, runs the existing 60-second `ram-contract` workloads,
collects the governor's serial NDJSON stream, and stops that guest. It uses
`config/memgov-shadow.conf`: active governor class tiers with no preset application
budgets, and the greedy workload mode. It does not connect to or stop your other
VM. OpenAI/solver proposals are never passed to the guest.

The default snapshot is the latest sample at or before **20 seconds after the
first sample**. Only prior samples (up to 60 seconds) fit the models; later
samples and process exits cannot affect the selected snapshot. At least 6
samples spanning 5 seconds are required. A governor restart resets history;
process exec/death boundaries remove the old process's history.

After capture, one billable Responses API request sends the fitted process models
(names, PIDs, classes, usage, growth, peaks and caps), system RAM, policy bounds,
weights and reference plan. It uses the existing key/model configuration and
strict API contract. It does not send the raw guest log or the API key in the
request body. There is no automatic retry.

Wait for `Status: compared_not_applied`. Open the **`comparison.html`** file at
the printed `Open:` path in a browser. It shows:

- current / solver / OpenAI predicted cost bars, on one linear scale;
- predicted minimum free RAM and memory-request deficit by class;
- tie / AI lower predicted cost / solver lower predicted cost;
- the solver engine, API time, tokens, explanation and source hash;
- actual capture workload latency, allocation failures and deadline misses,
  when the matching `capture-summary.json` is present;
- an explicit statement that no proposed policy was applied.

The HTML is a saved result, not a live dashboard. Refreshing it does not call the
API or collect another measurement. Run the script again for a new capture.

## Reuse a recorded QNX session

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\compare-qnx-ai.ps1 -StreamPath C:\path\session\stream.ndjson -AtSeconds 20
```

A session directory containing `stream.ndjson` also works. This uses the same
model fitting and **recomputes** the solver plan; it does not trust recorded
optimizer decisions as a new solver result. The stream must contain the
governor's start event with tier bounds, enforced-limit samples (`dry_run:false`)
and managed processes. Dry-run cap counters are intended limits, so that source
is rejected rather than treated as an applied memory limit.

An old recording stays historical even though a new API request has a 60-second
response deadline. Source hashes identify the bytes read, not the authenticity
of an arbitrary supplied file. The local capture path is our reproduction; a
supplied stream is not cryptographically attested to come from QNX.

Use `-NoApi` for capture/model fitting/solver scores without a network call. The
OpenAI score is then **Not evaluated**, never a fabricated echo score. Use
`-NoBuild` only when the evaluator and (for capture) QNX binaries are current.
Use `-Model <id>` or `OPENAI_MODEL` to override the default model.

## Scoring and rejection rules

Both plans use exactly the same fitted models, observed RAM and 30-second horizon.
The JSON observation sent to OpenAI has integer counters; the evaluator retains
the original raw sample window and full-precision fitted slopes for scoring both
plans. The snapshot observation is checked against the raw window on evaluation.
Changing the evaluator executable during a comparison rejects the comparison.

The existing simulator's cost is:

```text
1000 * critical memory deficit (MiB*s)
  10 * normal memory deficit
   1 * background memory deficit
+ 0.25 * class-weighted demand held back by caps
+ 50 * reserve shortfall (MiB*s)
+ 2 per changed setting
+ 0.05 per tier unit below its configured maximum
```

Lower cost is better. More free RAM alone is not enough: refusing useful work has
a cost. `predicted_better_than_solver` uses unrounded costs with a numerical tie
tolerance. `meaningful_predicted_improvement` additionally requires at least 5%
and 10 cost units of improvement. A zero reference cost has no percentage value.
Neither field authorizes application; `eligible_for_application` is always false.

Critical/protected/unmanaged processes and memgov-owned caps are protected. New
nonzero caps below the process's **current measured usage** are also rejected:
lowering RLIMIT_DATA does not reclaim memory already held. This extra comparison
guard prevents an apparent win from the simulator assuming immediate release.
General forecasting errors, private-memory accounting, workload demand censored
by an existing cap, and cooperative reclaim still need actual experiments.

An invalid candidate, solver failure/deadline, malformed/short/dry-run stream,
mutated snapshot or evaluator failure produces **no winner** and no policy write.
The API can produce a valid contract answer that still fails the stricter
comparison guard; see `reason` in `comparison.json` in that case.

## Files and prerequisites

Outputs live under ignored `measurements/qnx-shadow/<run>/`:

| File | Contents |
| --- | --- |
| `stream.ndjson`, `qnx-capture/` | Fresh capture only: raw measurements, boot image and guest/workload checks |
| `capture-summary.json` | Fresh capture workload checks and service results, bound to the stream SHA-256; these are not AI/solver policy outcomes |
| `snapshot.json` | Start configuration, past samples, fitted observation, solver plan/stats |
| `provenance.json` | Source/evaluator SHA-256, snapshot offset, sample count, guest timestamp |
| `observation.json`, `solver-plan.json` | Inputs to the API contract |
| `api/` | Request, candidate, validation and API transport report |
| `comparison.json`, `comparison.html`, `summary.txt` | Shared-simulator result, bars and concise text |
| `failure.json` | Input/capture/evaluator failure before normal completion, if any |

Python 3.10+ and Rust/Cargo are required. This PC has a project-local Rust GNU
toolchain in `.build/rust/`; this cache is **not** committed and does not modify
system PATH. A second PC must install Rust or provide its own toolchain, just as
it must set its own API key. See the official [Rust Windows setup](https://rust-lang.github.io/rustup/installation/windows.html)
and [GNU toolchain components](https://rust-lang.github.io/rustup/concepts/components.html).

`scripts/build-shadow-evaluator.ps1` builds the same Studio MILP formulation with
the existing pure-Rust **microlp** backend by default. The report names the actual
engine; this is not presented as a HiGHS run. Use `-Engine highs` on the build
script if CMake/C++ dependencies are available, then `-NoBuild` when comparing.
microlp cannot accept HiGHS' incumbent warm start: if it times out before finding
a feasible solution, comparison stops rather than relabelling a heuristic as a
solver result. No optimality claim is made for a time-limited solution.

Fresh capture also needs the local QNX SDP (`qnx.local.json`), QEMU, and the
`qnx-hello-vm/output/build/ifs.build` template used by the existing verification
harness. Recorded-stream comparisons need neither the SDK nor a running VM.

## Validation

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-qnx-shadow.ps1
```

This runs the Rust bridge/simulator/solver tests and Python contract, API transport
and orchestration tests, without calling OpenAI or starting QEMU. Tests cover
future-data exclusion, restart/exec boundaries, identical-policy ties, lower and
higher costs, invalid policies, dry-run measurements, zero-cost references,
failure reports, escaped HTML and removing the API key from child environments.
The original 40-process warm-start assertion is now explicitly HiGHS-only; the
microlp variant tests its actual deadline contract (a valid result or explicit
failure). The diagnostic print test remains ignored.

### Verified run on 2026-12-02 (Vancouver)

The current suites passed **55 tests** (25 Rust, 12 contract, 9 API transport,
9 orchestration), with one diagnostic Rust test intentionally ignored. Tests do
not make billable API requests.

A separate integration run captured a new QNX guest session and then made one
successful OpenAI request from that recording. The source is
`measurements/qnx-shadow/20261202-231124-04e99e/stream.ndjson`; the report is
`measurements/qnx-shadow/20261202-231617-5f3829/comparison.html`. These ignored
local artifacts are not distributed through Git. Directory timestamps are host
run identifiers, not Vancouver wall-clock times.

| Policy | Predicted cost (lower is better) | Predicted minimum free RAM |
| --- | ---: | ---: |
| Captured current settings | 7.5 | 128.38 MiB |
| Solver (microlp) | 4.0 | 128.38 MiB |
| OpenAI | 4.0 | 128.38 MiB |

The verdict was **tie**, with `status: compared_not_applied`. OpenAI returned the
solver's plan: normal/background tiers 950/850, with no new process caps. The
score change from current settings came from tier-slack and policy-change terms,
not predicted memory savings. The request used `gpt-6.1-terra`, took 4,235 ms and
reported 1,016 tokens (855 input, 161 output).

The source capture itself completed both services' 375 requests, but **failed
the mean service wall-time target of 500 microseconds**. `map-tiles` averaged
910 microseconds; `media-thumbs` averaged 6,238 microseconds, recorded 1,019
allocation failures and missed 261 request deadlines. Those measurements belong
to the captured current policy, not either proposed policy. The greedy services'
`memgov: absent` field means their cooperative client was unused; the governor
was active with `dry_run: false`.

This run demonstrates the measured-input/API/comparison flow. It also exposes
the model's limit: flat memory usage under enforced tiers can hide unmet demand,
so zero predicted memory deficit does not establish acceptable service latency.
No AI superiority, measured memory saving, or successful performance SLO is
claimed by this result.

## Original roadmap: Step 9 onward

Keep the original **16-step roadmap** agreed in the project conversation.
Steps 1-8 summarize the existing QNX environment, workloads, measurements,
cache/pool, prediction experiments and runtime cache resizing. The table below
continues that numbering; implementation subtasks must not restart at Step 1 or
replace the remaining steps with a different sequence.

| Step | Agreed scope | Current status (original numbering) |
| --- | --- | --- |
| 9 | Merge Nicolas's work and reproduce memory-budget/reclaim experiments | Mechanisms verified; the service-time target was not met and remains a Step 15 validation item |
| 10 | Connect the existing C++ cache to memgov budgets and reclamation | Complete for the documented integration cases |
| 11 | Show live cache bars and a fixed-cache comparison | Complete for the dedicated verification scenario |
| 12 | Define AI input/output and reject invalid proposals | Complete: offline contract and validation |
| 13 | Connect the real API; record AI proposals and compare with the solver without application | Complete for captured/recorded QNX input and shared-simulator scoring; the verified run was a tie |
| 14 | Control with the solver first, then asynchronously apply validated AI candidates and recover on degradation | Implemented in the [dedicated live QNX lab](live-advisor.md): solver-first control, fresh evaluation, guarded trials and rollback; real API retained the solver, synthetic fault trials exercise application/recovery |
| 15 | Repeatedly measure memory, service time and API cost to verify effects | Single-app comparison passed 9/9 runs. The [latest full multi-app campaign](multi-app-benchmark.md#recorded-results-2026-12-08) attempted all 30 jobs: 29 passed, 9/10 groups valid. All short runs and rules/solver soaks passed; hybrid completed work but failed connection/control checks after two RPC timeouts without recorded standby. An earlier focused pressure/soak campaign passed 12/12. Full stability acceptance, the separate 500 µs mean-service target and AI benefit remain open; zero AI policies were applied |
| 16 | Extend AI control across multiple applications | Implemented and verified in the [three-application QNX lab](multi-app-advisor.md): shared observations/plans, critical-app protection, per-app health, coordinated cap application/readback and whole-policy recovery; 16/16 fault-drill and 12/12 real-API checks passed; the real proposal tied the solver, so AI savings remain unproven |

**Step 15's tooling is implemented and all 30 planned runs were executed; latest
full validation is 29/30, with an unresolved RPC failure in the hybrid soak. The
earlier 12/12 focused success does not replace full acceptance. The separate
500 µs target was not rerun, and AI effectiveness remains unproven. Step 16's
three-app implementation is connected; its measured-effect evidence remains
Step 15 work.** Step 13 completion means
the observation/proposal/comparison path works; it does not mean AI saves memory
or beats the solver. The dedicated Step 14 runner now connects continuous live
input, current-state validation before application, asynchronous proposals,
fallback and rollback. Actual latency/failure/throughput guards are in place for
the instrumented workload. Step 15 now records real matched runs and explicitly
excludes invalid comparisons; the current evidence does not demonstrate AI savings.
Further dashboard integration is supporting work within those steps, not a
replacement for the completed Step 11 or the multi-application Step 16.

Suggested commit: `feat: compare OpenAI and solver policies on measured QNX snapshots`
