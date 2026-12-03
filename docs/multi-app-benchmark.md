# Step 15: multi-application measured comparison and stability screen

This continues the original 16-step roadmap, using Step 16's three-app
controller. It compares **rules**, **solver**, and **solver + OpenAI** on identical
work in fresh diskless QNX guests. It does not assume that an LLM improves the
existing optimizer.

## Run and inspect

Connect AC power first. The launcher checks power **before building or starting
a VM/API request**: long campaigns need AC; short preflights also stop if battery
is at/below 15%. During the campaign a scoped Windows execution-state request
prevents automatic idle sleep and is released on exit. No permanent power-plan
or display setting is changed. Explicit user sleep still overrides this request;
see [Microsoft's execution-state documentation](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setthreadexecutionstate).

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-multi-advisor.ps1
```

The launcher builds once, starts each isolated QEMU guest automatically, and
opens a browser report. No manual QEMU start or terminal-dashboard key is needed.
The report updates every five seconds and links to each job's live app bars.
Existing VM disks and saved measurements are not changed. The whole default
campaign takes roughly an hour; it makes at most **10 OpenAI requests**.

- Three profiles × three matched repetitions × three modes = **27 short runs**.
- One **600-second run per mode** adds three runs: **30 total**, ten matched groups.
- A hybrid run issues at most one API request. A missing/failed API response
  remains a failure; an actual failed paid request stops further paid retries.
- Mode order rotates by repetition to reduce order effects. Workload seeds,
  request signatures, checksums, source/binary hashes and configurations must
  match within a group.

Use `-NoBuild` after building the current sources and `-NoBrowser` for unattended
runs. An API-free pressure preflight is:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-multi-advisor.ps1 -NoApi -NoBuild -Profiles pressure -Repeats 1 -SoakSeconds 0
```

`-Repeats` supports 1–10, `-Seconds` 60–180, `-SoakSeconds` zero (omit) or 60–3600,
and `-Profiles` selects steady/burst/pressure. Short preflights are not included in
the full campaign's performance result. Run host tests using
`scripts/test-multi-benchmark.ps1`.

Artifacts are under `measurements/multi-benchmark/<run-id>/`. Open `report.html`
again for saved charts; `report.json` contains all per-app comparisons,
`experiment.json` records the planned and completed jobs, and each job has its
raw telemetry, full control events, API reports, app summaries and status page.
Failed and interrupted attempts are retained.

## Fixed workload and decisions

Each guest uses 512 MiB RAM, two emulated CPUs, the existing QNX rule configuration
and a 1,000 ms periodic sample interval. Critical `safety-ui`, normal `nav-cache`
and background `media-cache` are independent synthetic cache clients, with
2/8/12 MiB payload capacities. These are not arbitrary third-party applications.

| Profile | Work and memory demand |
| --- | --- |
| steady | 3,000 requests per app, paced at 20 ms, approximately 60 seconds |
| burst | 1,800 requests per app: 20 fast requests followed by 80 slow requests per cycle, approximately 58.32 seconds |
| pressure | Same work as steady, plus a fixed unmanaged 345 MiB memory step starting at 20 s and held for 20 s |
| soak | 30,000 requests per app at 20 ms, approximately 600 seconds |

Pressure is only considered exercised if measured free memory falls below 25%
and the pressure process's observed private memory reaches at least 330 MiB.
Unsuccessful pressure allocation is not silently treated as a successful test.
The ballast is outside AI control; all policies see the same requested demand.

The controller starts only after all three services have fresh health. It releases
the lease before expected process completion, allowing independent rule restoration
to be checked while all three apps remain alive. The control-window length is
the configured workload duration minus 12 seconds, starting at health readiness.
Whole-run metrics include warmup and final rules-only operation in every mode;
policy exposure seconds are reported separately. This is a comparison of the
complete control strategy, not a selectively cropped AI-only interval.

All health reports, samples and decisions are retained. On exporting app logs,
only repeated `@@CACHE state=running` human-facing lines are omitted; health
telemetry, errors, policy messages, final cache state and complete workload
summaries remain. This bounds post-run UART transfer for the 10-minute runs.

## Validity and effectiveness criteria

A group is included only if all its modes complete, all app request counts and
checksums match, input hashes match, telemetry coverage is adequate and no
unexpected controller rollback occurs. Failed groups remain in the report with
their exclusion reason. Memory is a time-weighted mean over the shared interval
in which all three apps exist; at least 85% of the shortest app's measured runtime
must be covered, with no sample gap exceeding two seconds.

The predeclared descriptive effectiveness screen requires:

- At least three complete short-run pairs for every selected profile.
- A real AI policy confirmed and a completed guard trial in every hybrid job,
  with at least 15 seconds of observed advisor exposure.
- At least **5% less summed application private RAM** than the matched solver.
- **Every app's** full-run p99 worsens by at most 5%, and its throughput falls
  by at most 5%; aggregate throughput cannot hide harm to the critical app.
- No dropped work, allocation failure, unknown API usage or control recovery.

These are not the looser runtime guard thresholds. A valid API reply, a predicted
score, a synthetic actuator trial, or lower RAM from incomplete work is never
reported as AI memory savings. API token usage and latency are recorded; no
unverified dollar price is assumed.

Ten minutes is a bounded stability screen, not proof of indefinite reliability.
Telemetry storage itself grows with configured request count and affects process
private memory; the same instrumentation is used for all matched modes. Results
under QEMU's software CPU emulation are not real-hardware latency guarantees.
The original Step 9 500 µs **mean service wall-time** requirement is separately
rechecked by `scripts/verify-memory-control.ps1`; it is not replaced by this
benchmark's p99 percentage criterion.

## Pressure preflight and correction

The API-free preflight `20261203-123604-fbb27c` retained a failed solver run:
QNX rejected a new cap because measured free RAM was 110,120,960 bytes, below
the unchanged 134,217,728-byte safety floor. Its rejection correctly triggered
recovery, making that run unsuitable for uninterrupted policy comparison.

The host now checks current free RAM and CRITICAL state before sending a plan,
matching the target's admission condition. It records `policy_deferred` and
retains the current lease when the new plan is already inadmissible. Independent
QNX pressure handling still operates. This does not extend a deadline, lower the
reserve or ignore a target rejection; racing state changes remain target-checked.

The new preflight `20261203-124331-4dae82` passed both rules and solver runs,
including actual memory pressure, all app work, telemetry continuity and rule
restoration. Neither run had an unexpected rollback. These development runs
remain separate from the complete matched campaign.

The first full attempt, `20261203-124652-2e49b0`, completed two valid steady
groups (6 runs). Its third API request returned `network_or_timeout` after 78 ms,
with unknown usage. The QNX workload and control checks still passed, but that
hybrid run failed API validity/accounting and the runner stopped further paid
calls. All 30 planned entries, including the failed and unexecuted entries,
remain in that report. The two successful replies used 2,018 known tokens;
the failed request is not assigned zero cost. A fresh campaign was started only
after a separate key-free connectivity probe received an HTTP response.
The two attempts' performance results are not pooled.

## Current measured status (2026-12-03)

The second campaign is `20261203-131900-697dc8`:

| Outcome | Count |
| --- | ---: |
| Passed complete workload/control/memory checks | 18 |
| Failed during measured execution interruptions | 2 |
| Interrupted when the user could not connect AC | 1 |
| Not started | 9 |
| Fully valid three-mode groups | 4 / 10 |
| Confirmed AI policies | 0 |

The valid groups are two steady and two burst repetitions. Pressure rules and
solver runs completed, but the corresponding hybrid run was stopped before
final work verification. None of the three 600-second runs was started.
This is **incomplete evidence**, not a completed 30-run stability result.

`steady-03-hybrid` lost app health and had an approximately 453-second telemetry
time gap. `burst-03-rules` also ended without complete app metrics. Windows
Kernel-Power events 506/507 record Modern Standby intervals overlapping these
failures. They remain excluded; work completion is not inferred from partial
health samples. A temporary wake helper was introduced during the pressure
portion (`power-activity.json` records its start/release), so no uninterrupted
all-campaign claim is made. The final launcher now acquires that request from
the start and requires AC for long runs. On battery at 10%, the user could not
connect a charger; all QEMU processes and the temporary wake request were stopped.

Seven requests in this second attempt validated, using **6,896 tokens** with
request durations of 3,703–6,047 ms. No candidate was accepted. Across both full
attempts, ten API calls were attempted: nine have known usage totaling **8,914
tokens**, and the original failed call has unknown usage. No dollar cost or AI
memory-saving claim is inferred.

The final host suites pass **55 tests**: 24 controller, three serial transport,
13 multi-app, ten comparison, and five power-lifecycle/preflight tests. Both
benchmark and memory-control launchers were checked on the actual low-battery
state: they exit before builds, VMs or API calls. The added Ctrl+C handling and
the complete AC-powered campaign still need the next QNX integration run.

After connecting AC, run the full command above in a **fresh output folder**
(created automatically). Do not fill failed entries using selected successful
retries. Then run `scripts/verify-memory-control.ps1` for the separate original
500 µs service target; that fresh four-case rerun was not performed on battery.
The previous target failure remains open. Current raw evidence is local/ignored
under `measurements/`; the code and this documented outcome are tracked.

Suggested commit: `test: benchmark multi-app QNX memory policies under load and soak`
