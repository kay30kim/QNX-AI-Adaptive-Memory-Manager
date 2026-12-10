# Multi-application benchmark: measured comparison and stability screen

This benchmark uses the three-app controller of the
[multi-application advisor](multi-app-advisor.md). It compares **rules**, **solver**, and **solver + OpenAI** on identical
work in fresh diskless QNX guests. It does not assume that an LLM improves the
existing optimizer.

Latest full campaign (2026-12-08), on commit `91020b6`: **all 30 jobs attempted,
29 passed, 9/10 valid three-mode groups**. All 27 short runs and the rules/solver
soaks passed. The hybrid soak completed its work but failed after two app RPC
timeouts and a controller rollback. Its power audit found no sleep/standby
events. Full stability acceptance and AI effectiveness remain open. See
[the latest recorded results](#recorded-results-2026-12-08) and
[portable replay evidence](../evidence/multi-benchmark/README.md).

After the [first full comparison](#recorded-results-2026-12-07), a
[stability follow-up](stability-validation.md) tested cache
recovery and host publication changes on pressure and soak profiles: **10/12
jobs passed**. Actual Windows status-file conflicts recovered without stopping
the host. Two executions failed QNX RPC-timeout checks; this is not full
stability acceptance or a replacement for the 30-job campaign.

An earlier [host idle-standby follow-up](stability-validation.md#host-idle-standby-follow-up)
then passed **12/12 jobs, 4/4 groups**, with no RPC failures or app disconnects.
The campaign held both the system and display awake; its recorded UTC interval
had no Windows sleep/standby events. QNX binaries and the 100 ms RPC deadline
were unchanged. This is a focused stability result, not a new full campaign or
evidence of an AI benefit. Its success did not prevent the timeout recurrence
in the latest full campaign.

## Run and inspect

Connect AC power first. The launcher checks power **before building or starting
a VM/API request**: long campaigns need AC; short preflights also stop if battery
is at/below 15%. During the campaign a scoped Windows execution-state request
holds both the system and display awake, then restores the previous request on
exit. Keeping the display awake avoids screen-off Modern Standby on the host;
the earlier system-only request did not prevent recorded idle standby entries.
No permanent power-plan or display setting is changed. Explicit user sleep or
lid closure still overrides this request;
see [Microsoft's execution-state documentation](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setthreadexecutionstate).

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\advisor\benchmark-advisor.ps1 -Apps multi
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
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\advisor\benchmark-advisor.ps1 -Apps multi -NoApi -NoBuild -Profiles pressure -Repeats 1 -SoakSeconds 0
```

`-Repeats` supports 1–10, `-Seconds` 60–180, `-SoakSeconds` zero (omit) or 60–3600,
and `-Profiles` selects steady/burst/pressure. Short preflights are not included in
the full campaign's performance result. Run host tests using
`scripts/advisor/test-multi-benchmark.ps1`.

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

The stability follow-up distinguishes a rejected allocation attempt from a failed
request. A cache may reuse an existing LRU payload after denied growth; raw
`allocation_failures` remain in the log and metrics, with separate
`recovered_allocations` and `request_failures`. New logs pass only when every
denial was recovered, no request failed, the complete work/checksums match and
cleanup succeeds. Historical logs without recovery counters still require zero
allocation failures. A completed run with recovered denials can establish work
preservation, but the stricter AI-effectiveness screen above still requires zero
raw allocation denials in every included mode. The memory reserve, pressure,
timing and telemetry thresholds are unchanged; older runs are not pooled with
the modified workload.

These are not the looser runtime guard thresholds. A valid API reply, a predicted
score, a synthetic actuator trial, or lower RAM from incomplete work is never
reported as AI memory savings. API token usage and latency are recorded; no
unverified dollar price is assumed.

Ten minutes is a bounded stability screen, not proof of indefinite reliability.
Telemetry storage itself grows with configured request count and affects process
private memory; the same instrumentation is used for all matched modes. Results
under QEMU's software CPU emulation are not real-hardware latency guarantees.
The 500 µs **mean service wall-time** requirement of the memory-control reproduction is separately
rechecked by `scripts/advisor/verify-memory-control.ps1`; it is not replaced by this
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

## Previous measured status (2026-12-03)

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
retries. Then run `scripts/advisor/verify-memory-control.ps1` for the separate original
500 µs service target; that fresh four-case rerun was not performed on battery.
The previous target failure remains open. Current raw evidence is local/ignored
under `measurements/`; the code and this documented outcome are tracked.

## Recorded results (2026-12-07)

Campaign `20261207-221800-3a3433` ran on AC power with the launcher's scoped wake
request active. The solver and QNX binaries were freshly built from commit
`26dd9f0`; recorded source, configuration, binary and harness hashes stayed fixed
throughout the campaign. No result from an earlier attempt was substituted.

The first attempt, `20261207-221632-57c139`, could not connect QEMU's control
socket under the sandbox and was stopped before any API call. Its local snapshot
was not finalized by the interrupted process. It supplies no performance evidence.
The fresh campaign used the same newly built binaries with the authorized launcher:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\advisor\benchmark-advisor.ps1 -Apps multi -NoBrowser -NoBuild
```

`-NoBuild` here followed a successful build; it is not a substitute for building
the recorded sources when reproducing the experiment. The machine-local Python
runtime selection was refreshed after a desktop runtime update.

| Profile | Passed jobs | Valid three-mode groups |
| --- | ---: | ---: |
| steady | 9/9 | 3/3 |
| burst | 9/9 | 3/3 |
| pressure | 8/9 | 2/3 |
| soak | 2/3 | 0/1 |
| **Total** | **28/30** | **8/10** |

All 30 jobs were attempted. The campaign is still classified `incomplete`, with
verdict `incomplete_evidence`, because two runs failed validation. This is not a
30/30 stability pass.

### Measurements from valid groups

Summed application private RAM, in MiB: time-weighted within each run, then
averaged across the included matched groups. The entire first pressure group is
excluded, including its successful solver/hybrid runs. No soak group is included.

| Profile | Included groups | Rules | Solver | Solver + OpenAI |
| --- | ---: | ---: | ---: | ---: |
| steady | 3 | 22.746 | 22.724 | 22.733 |
| burst | 3 | 19.871 | 19.866 | 19.873 |
| pressure | 2 | 21.601 | 21.593 | 21.578 |

The archive's `report.json` retains each app's p99, throughput and matched
percentage changes. These small RAM differences do not establish an AI benefit:
all ten proposals were validated but rejected as `no_meaningful_improvement`,
and **zero AI policies were confirmed**. Ten requests used 8,546 input and 1,457
output tokens (**10,003 total**, no unknown usage). Response times ranged from
2,391 to 4,859 ms. No dollar cost or statistical superiority is inferred.

### Ten-minute runs

| Mode | Result | App elapsed time | Completed requests per app |
| --- | --- | --- | ---: |
| rules | PASS | 599.982–599.983 s | 30,000 |
| solver | PASS | 599.984–599.985 s | 30,000 |
| solver + OpenAI | FAIL | host runner stopped at 485.875 s | final count unavailable |

The two passing runs meet the predefined 599-second lower bound for the paced
600-second workload. Every app completed the same request sequence and checksum,
reported zero allocation failures, and passed cleanup and rule-restoration checks.
The failed hybrid run prevents a valid three-mode soak comparison.

### Failures retained for the stability follow-up

1. **`pressure-01-rules`: media-cache allocation failure.** At guest time
   24.221914 s, free RAM crossed into LOW (24.9%). A background cap was applied at
   24.224423 s. Health then reported 1,018 completed requests and one allocation
   failure; the process exited with code 1. Safety and navigation completed their
   3,000 requests. The other two rules-pressure repetitions passed. Immediate
   kernel allocation restrictions preceding cooperative cache adaptation are a
   plausible cause, but the failed syscall's errno was not captured. The failure
   is established independently by health, process-death and shell exit records.
2. **`soak-01-hybrid`: host-side `OSError`.** The runner ended after 485.875 s.
   Each app's last health report showed 24,110 requests and no allocation failures,
   but final workload summaries were unavailable. Cleanup released the solver
   lease and reverted both tiers. The report does not record the failing host
   operation or errno, so neither an application failure nor a specific transport
   or filesystem cause is asserted. The run remains excluded.

All planned measurements were attempted; acceptance remains open until these
failures are addressed and a fresh complete campaign passes. Do not patch
this campaign with selected successful retries. The separate 500 µs mean
service-time target was not rerun by this campaign and remains open.

### Offline verification

[The evidence bundle and verifier](../evidence/multi-benchmark/README.md) retain all
planned jobs, failed runs, raw telemetry, app logs, control events, API accounting
and the exact aggregate. Offline verification reproduced **28 completed-job
metrics and 30 API summaries**, matched the aggregate exactly, and verified the
SHA-256 manifest for **301 files**. Evidence consistency is separate from test
success; the verifier correctly reports the incomplete campaign.

## Recorded results (2026-12-08)

Campaign `20261208-152717-5c8305` tested the complete plan on commit
`91020b6b5061ea2ec5fd4b088b50040166d744af`, with no tracked source/test changes.
It ran on AC with system-and-display wake requests from
`2026-12-08T22:27:17.900864Z` to `2026-12-08T23:31:01.451432Z`.
The recorded source, configuration, binary and harness hashes stayed fixed.
Earlier runs were not substituted or pooled with this campaign.

| Profile | Passed jobs | Valid three-mode groups |
| --- | ---: | ---: |
| steady | 9/9 | 3/3 |
| burst | 9/9 | 3/3 |
| pressure | 9/9 | 3/3 |
| soak | 2/3 | 0/1 |
| **Total** | **29/30** | **9/10** |

All 30 executions finished. All 90 app logs report their complete work and
checksums, totaling **480,600 requests**, with zero raw allocation denials and
zero failed requests. However, safety and navigation disconnected during the
hybrid soak and finished with disabled caches. Complete work does not override
the failed connection/control checks. The entire soak comparison remains
excluded; the campaign is `incomplete` with verdict `incomplete_evidence`.

### Measurements from valid groups

Summed application private RAM, in MiB: time-weighted within each run, then
averaged across the three included groups per short-run profile. Soak results
are not included in these comparisons.

| Profile | Included groups | Rules | Solver | Solver + OpenAI |
| --- | ---: | ---: | ---: | ---: |
| steady | 3 | 22.820 | 22.822 | 22.817 |
| burst | 3 | 19.931 | 19.935 | 19.927 |
| pressure | 3 | 21.767 | 21.789 | 21.781 |

The archive retains every app's p99, throughput and matched percentage changes.
All ten API proposals validated but were rejected as `no_meaningful_improvement`;
**zero AI policies were applied**. Ten requests used 8,558 input and 1,381 output
tokens (**9,939 total**), with no unknown usage and response times of
2,500–3,891 ms. These RAM differences are not evidence of AI savings.

### Soak failure and diagnostic limits

Rules and solver completed 30,000 requests per app and passed their connection,
cleanup and restoration checks. Their app elapsed times were respectively
599.987 s (rounded) and 600.076–600.123 s. Hybrid also completed 30,000 requests
per app, but safety's `policy` RPC and navigation's `reclaim_info` RPC returned
QNX error 260 with the unchanged 100 ms deadline. Both apps disconnected once,
disabled their caches and continued through fallback; media remained connected.

The last connected health reports were safety at 24,600 requests (guest
496.434417 s) and navigation at 24,590 requests (496.251658 s). Their unsubscribe
events occurred at 496.772 s. The host requested rollback at monotonic
115081.500 s, 2.016 s after navigation's last received health report, and
confirmed restored rules 0.828 s later. At guest 496.048 s, free RAM was
434.961 MiB, pressure was `ok`, and all three caps were zero. The evidence does
not implicate a new cap or memory exhaustion in these timeouts.

One `status.json` publication conflict (`winerror=1175`, `errno=22`) recovered
after 0.547 s. That recovery preceded the rollback by 370.094 s; it is not the
same event as the RPC failure. No fatal host error or telemetry sequence gap
was recorded. Exact client/server RPC timing and per-record host arrival times
were not captured, so host/QEMU scheduling and governor/procfs service delays
cannot be distinguished from this evidence.

The Windows System-log query succeeded for the exact campaign UTC interval and
found zero Kernel-Power events 42, 107, 506 or 507. Timeout recurrence without
recorded standby shows that the display hold alone did not resolve the issue;
standby cannot be treated as the sole established explanation. The underlying
RPC cause remains open. No deadline or acceptance criterion was relaxed.

### Evidence and remaining work

[The full rerun archive](../evidence/multi-benchmark/README.md#full-rerun-on-current-sources)
retains all planned jobs, the failed soak, raw telemetry, app logs, events, API
records, source provenance and the power audit. Offline replay reproduced
**29 accepted-job metrics and 30 API summaries**, matched the aggregate exactly
and verified **304 file hashes**. All previous archives remain intact.

Full stability acceptance still requires resolving the RPC failure and obtaining
a fresh valid full campaign. The separate **500 µs mean service-time
target was not run here** and remains open, as does evidence that an applied AI
policy improves on the solver.
