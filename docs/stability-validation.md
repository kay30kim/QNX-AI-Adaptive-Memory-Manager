# Stability follow-up: cache recovery and host publication

Two focused changes address the failures retained in the
[first full comparison](multi-app-benchmark.md#recorded-results-2026-12-07).
All 12 planned executions finished: **10 passed, two failed, 2/4 three-mode
groups are valid**. Stability acceptance remains open because QNX RPC timeouts
disconnected apps in two executions.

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
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\benchmark-multi-advisor.ps1 -NoBrowser -NoBuild -Profiles pressure -Repeats 3 -SoakSeconds 600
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

## Remaining RPC-timeout issue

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

Next diagnostics should align client RPC wall/thread-CPU timing, slow governor
handler timing and host arrival timestamps while retaining the 100 ms deadline
and fail-closed behavior. A fresh full campaign is still needed after this is
resolved. The separate 500 µs service-time target and AI-effectiveness work also
remain open.

## Retained evidence

The [archive and replay command](evidence/multi-benchmark/README.md#stability-follow-up)
retain all planned jobs, failed results, raw logs, control events and API records.
Replay reproduced ten accepted-job metrics and 12 API summaries, matched the
aggregate exactly and verified 129 files. This establishes evidence consistency,
not successful stability acceptance.
