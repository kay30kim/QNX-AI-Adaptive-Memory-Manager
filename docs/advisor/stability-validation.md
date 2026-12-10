# Stability follow-up: cache recovery and host publication

Latest status: the subsequent [full 30-job rerun](multi-app-benchmark.md#recorded-results-2026-12-08)
passed **29/30 jobs, 9/10 groups**. Its hybrid soak had two RPC-timeout
disconnections despite no recorded sleep/standby events. The earlier focused
12/12 success below remains valid for that campaign; it did not establish
complete stability or resolve the underlying RPC cause.

Two focused changes address the failures retained in the
[first full comparison](multi-app-benchmark.md#recorded-results-2026-12-07).
All 12 planned executions finished: **10 passed, two failed, 2/4 three-mode
groups are valid**. That campaign failed stability acceptance because QNX RPC
timeouts disconnected apps in two executions. The later
[host idle-standby follow-up](#host-idle-standby-follow-up) passed 12/12 focused
executions after adding a display wake request; full-campaign acceptance remains
separate.

## Changes and fault coverage

`BoundedCache` reuses its least-recently-used payload when growing the cache is
denied, without another scratch allocation or changed kernel limits. Raw
allocation denials remain counted; successful recovery and failed requests have
separate counters. Recovery requires an existing payload; a cold allocation
failure still fails. The QNX unit suite exercises 201 consecutive denied growth
attempts, exact results, LRU ordering, ownership, later growth and cleanup.
The live campaign below observed zero allocator denials, so it does not directly
demonstrate recovery from a kernel denial.

Health reports count failed requests, while full logs retain
`allocation_failures`, `recovered_allocations` and `request_failures`. Both
single-app and multi-app AI-effectiveness screens still require zero raw denials
in all included modes. Historical acceptance/replay and CSV schema are unchanged.

The host defers disposable status-page publication on non-destructive Windows
sharing/access conflicts, trying fresh content on the next normal update without
sleeping in the controller. Measurement/report writes remain strict; disk-full
and destructive replacement errors still propagate. Deferred/recovered events
are retained. Host errors record operation, numeric OS codes and repository
stack locations without credential-bearing exception text; reader/cleanup
errors are also recorded. A regression test holds a real Windows handle without
delete sharing and checks continued control and eventual publication. The older
generic `OSError` lacks an operation/errno, so its historical cause is unproven.

## Validation performed

| Suite | Result |
| --- | ---: |
| QNX workload, telemetry, pool and cache | 48 passed |
| QNX cache budget/reclaim/disconnect | 15 passed |
| Multi-app host controller | 17 passed |
| Live host controller | 24 passed |
| Serial transport | 3 passed |
| Dashboard, including local HTTP | 9 passed |
| Single-app benchmark analysis | 11 passed |
| Multi-app benchmark analysis | 11 passed |

The workload suite and release `memory_workload` binary were rebuilt. Local HTTP
testing used authorized loopback access after the sandbox rejected it. The
previous full-campaign archive also replays unchanged with the updated analysis.

## Focused QNX campaign

Campaign `20261207-233235-4d05d6` ran on AC with the scoped wake request active.
It is a fresh pressure/soak campaign: three seeds/order rotations and all three
600-second modes. Normal/burst profiles were not rerun. No successful retries
were substituted into earlier results.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\advisor\benchmark-advisor.ps1 -Apps multi -NoBrowser -NoBuild -Profiles pressure -Repeats 3 -SoakSeconds 600
```

`-NoBuild` used the freshly rebuilt workload and unchanged governor/evaluator.
Code/test changes were uncommitted over `14d430e`; the archive includes
`source.patch`, `provenance.json` and exact input hashes. No inputs were edited
or rebuilt during the campaign.

| Profile/mode | Outcome | Detail |
| --- | --- | --- |
| Pressure, 3 repetitions × 3 modes | 8/9 passed | Third solver execution had two RPC timeouts |
| 600 s rules | Failed control validation | Safety app disconnected after a policy timeout |
| 600 s solver | Passed | 30,000 requests per app; connection/restoration checked |
| 600 s solver + OpenAI | Passed | 30,000 requests per app; connection/restoration checked |

Final logs from all 12 executions record complete work (3,000 requests per app
under pressure, 30,000 in each soak), zero raw allocation denials and zero failed
requests. This does not override failed connection/control checks. Both failed
groups remain excluded, leaving two valid pressure groups and no three-mode
soak group. The verdict is `incomplete_evidence`.

Four real status publication conflicts (`winerror=1175`, `errno=22`) occurred:
two in `pressure-03-solver`, one in `soak-01-solver`, one in `soak-01-hybrid`.
All recovered on a later update (about 0.50–0.63 s) without terminating the host.
Both passing soak runs completed despite these conflicts. No fatal host error
was recorded.

All four API requests validated but were rejected as
`no_meaningful_improvement`; zero AI policies were applied. Usage: 3,422 input +
544 output = **3,966 tokens**, no unknown usage; responses took 3,297–3,640 ms.
No AI saving or superiority claim is made.

## RPC timeouts retained in this campaign

- `pressure-03-solver`: navigation failed `reclaim_info`, media failed `policy`,
  both with QNX error 260 and the unchanged 100 ms deadline. Their last health
  reports showed 1,580 requests before disconnecting around guest 36.01 s. The
  host detected unhealthy membership and restored rules. Both apps completed
  all 3,000 requests through their conservative fallback.
- `soak-01-rules`: the safety app's `policy` RPC timed out around guest 241.57 s,
  after its last health report at 11,850 requests. It completed 30,000 requests
  but remained disconnected with its cache disabled. Work completion is not
  accepted as stable managed operation.

Delayed health delivery does not distinguish host/QEMU descheduling from slow
governor/procfs service. `RECLAIM_INFO` is a small handler; no adjacent cap change
explains its timeout. The deadline was not increased, failures were not ignored,
and passing retries were not substituted.

The subsequent power audit below found a host power-state confounder. If timeouts
recur with idle standby prevented, align client RPC wall/thread-CPU timing, slow
governor handler timing and host arrival timestamps while retaining the 100 ms
deadline and fail-closed behavior. A fresh full campaign is still needed. The
separate 500 µs service-time target and AI-effectiveness work also remain open.

## Retained evidence

The [archive and replay command](../evidence/multi-benchmark/README.md#stability-follow-up)
retain all planned jobs, failed results, raw logs, control events and API records.
Replay reproduced ten accepted-job metrics and 12 API summaries, matched the
aggregate exactly and verified 129 files. This establishes evidence consistency,
not successful stability acceptance.

## Host idle-standby follow-up

A later Windows System-log query succeeded and found these Kernel-Power events
during the previous campaign's observation window. All times below are UTC.

| Time on 2026-12-08 | Event | Recorded reason |
| --- | --- | --- |
| 06:43:03.025 | 506, enter Modern Standby | Idle Timeout |
| 06:43:04.395 | 507, exit Modern Standby | Input Touchpad |
| 06:46:13.025 | 506, enter Modern Standby | Idle Timeout |
| 06:47:24.525 | 507, exit Modern Standby | Input Keyboard |
| 06:59:05.711 | 506, enter Modern Standby | Idle Timeout |

Standby entries overlap the execution windows of both failed jobs and the passing
solver soak. They establish that the earlier system-only wake request did not
exclude idle standby; they do not prove that standby caused every RPC timeout.
Event 506 starts a Modern Standby session, whose screen-off and sleep phases are
distinct. It is not a measure of continuous CPU suspension. The last entry has
no matching exit inside the query window. See Microsoft's descriptions of
[Modern Standby states](https://learn.microsoft.com/en-us/windows-hardware/design/device-experiences/modern-standby-states)
and [execution-state requests](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setthreadexecutionstate).

The multi-app benchmark now requests `ES_DISPLAY_REQUIRED` together with
`ES_SYSTEM_REQUIRED | ES_CONTINUOUS` for the campaign's lifetime. The shared helper
keeps its system-only default for other callers. Previous thread flags are
restored on completion, exception or interruption; no permanent power setting
changes. Explicit sleep and lid actions still take precedence. Eight host tests
cover flag selection, restoration, rejection and the benchmark's use of the
display hold. Campaign records include UTC start/end times and distinguish the
requested display hold from Windows accepting the request.

### Results with the display hold

Campaign `20261208-083237-0c0ddb` ran on AC from
`2026-12-08T15:32:37.955352Z` to `2026-12-08T16:14:22.747572Z`, using the same
command above. All **12/12 jobs passed; 4/4 three-mode groups are valid**.

| Profile/mode | Outcome | Completed work per app |
| --- | --- | ---: |
| Pressure, 3 repetitions × 3 modes | 9/9 passed | 3,000 per execution |
| 600 s rules | Passed | 30,000 |
| 600 s solver | Passed | 30,000 |
| 600 s solver + OpenAI | Passed | 30,000 |

All 36 app logs report zero disconnects and zero failed requests; no RPC failure
is recorded. The previously failing `pressure-03-solver` and `soak-01-rules`
both passed connection/control and work-integrity checks. Across the campaign,
351,000 requests completed. In `pressure-01-rules`, media-cache recorded one raw
allocation denial and one successful recovery, with zero failed requests. This
provides a live example of the existing cache recovery; the raw denial remains
visible and does not satisfy the stricter zero-denial AI-effectiveness screen.

The Windows System-log query succeeded for the recorded UTC interval and found
zero Kernel-Power events 42, 107, 506 or 507. The archive retains the query status,
time bounds, query time and exporter, alongside the earlier five-event audit.
An inaccessible log is reported as unavailable, not as zero events.

Input hashes match the preceding campaign except for `host/power_activity.py`
and the then-current `scripts/advisor/benchmark-multi-advisor.py` (now consolidated
in `host/benchmark_campaign.py`). QNX binaries, controller code, workload
configuration, 100 ms RPC deadline and acceptance thresholds are unchanged.
No inputs changed during the run. The archive includes the source/test patch
over `f12982b`.

All four API responses validated and were rejected as
`no_meaningful_improvement`: zero applied AI policies, verdict `ai_not_applied`.
Usage was 3,402 input + 561 output = **3,963 tokens**, with no unknown usage;
responses took 4,953–7,578 ms. Passing stability does not demonstrate AI savings.

This run removes the observed idle-standby confounder and did not reproduce the
timeouts. It does not establish standby as the sole historical cause or prove
indefinite reliability. This focused campaign did not rerun normal/burst profiles
or the full 30-job plan. The [portable archive](../evidence/multi-benchmark/README.md#host-idle-standby-follow-up)
replays all 12 jobs, all 12 API summaries and the aggregate, with 132 file hashes
verified. Earlier failed campaigns remain intact.

## Subsequent full rerun: RPC failure remains open

The [complete rerun on commit `91020b6`](multi-app-benchmark.md#recorded-results-2026-12-08)
attempted all 30 jobs with the system-and-display wake request. Steady, burst and
pressure each passed 9/9; rules and solver passed their 600-second runs. The
hybrid soak failed after safety's `policy` and navigation's `reclaim_info` RPCs
returned QNX error 260 at the unchanged 100 ms deadline. Both apps completed
30,000 requests through disconnected fallback, while media stayed connected.
This leaves 29/30 passed jobs and 9/10 valid groups, not full acceptance.

The audit for `2026-12-08T22:27:17.900864Z` through
`2026-12-08T23:31:01.451432Z` succeeded with no Kernel-Power sleep/standby events.
One status-publication conflict recovered in 0.547 s, more than six minutes
before the controller rollback; no fatal host error was recorded. Thus the
display hold alone was insufficient to prevent RPC failures. The earlier
standby overlap is still a relevant observation, not a sufficient explanation
of all failures. Client/server RPC timing and host scheduling diagnostics are
still needed without changing deadlines or substituting successful retries.

The [new archive](../evidence/multi-benchmark/README.md#full-rerun-on-current-sources)
preserves the failed run and replays 29 accepted-job metrics, 30 API summaries
and 304 hashes. This campaign did not run the separate 500 µs service-time
verification, and none of its ten valid API proposals was applied. Those
performance/effectiveness requirements remain open.
