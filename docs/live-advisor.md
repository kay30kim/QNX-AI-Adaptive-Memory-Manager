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
these mechanism tests. **Step 16** is now connected in the [three-application lab](multi-app-advisor.md), with per-app health and coordinated recovery.

Validation in this implementation:

| Check | Result |
| --- | --- |
| Host live controller/transport tests | 22 controller + 3 framing tests passed |
| Existing shared-solver/contract/API/shadow suites | 55 passed; one diagnostic Rust test ignored |
| Existing QNX workload suite | 48 cases passed |
| Existing cache/memgov integration | 15 checks passed (`measurements/cache-memgov/20261202-235911-236bb7/`) |
| QNX live fault drill | 19 checks passed, including 32 intact command frames (`measurements/live-advisor/20261203-105925-7eb9b2/`) |
| Actual OpenAI + running QNX | Four completion checks passed; one request, solver retained |

The fault drill includes expired timestamps, reused process identity, protected
processes, too-small caps and out-of-bounds tiers. Each rejection is followed by
an independent sample confirming no partial policy change. A synthetic trial
then sets a 16 MiB remote cap and different tiers, injects an allocation-failure
health signal, and checks restoration; the memory limit changes and restoration
are real, while the candidate and failure signal are test inputs.

## Serial transport and startup sequence correction

The dedicated lab now starts the UART with
`devc-ser8250 -E -S -F -b 115200 -I 8192 -t 1 -T 14 -u 1 2f8,3`. It uses raw input,
explicit baud rate, a receive FIFO and batched transmit interrupts. This applies
only to fresh isolated lab guests. The former `-e` setup left the FIFOs disabled
and enabled terminal software flow control. See the QNX references for
[8250 FIFO options](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/d/devc-ser8250.html)
and [serial mode options](https://qnx.com/developers/docs/8.0/com.qnx.doc.neutrino.utilities/topic/d/devc_options.html).
Neither the three-second lease nor the cache client's 100 ms timeout was
increased.

Both runners use `host/qemu_serial.py`: the parent first binds an ephemeral
port on **127.0.0.1 only**, then QEMU connects its socket character backend.
The guest still uses a UART with `-nic none`; it needs no network service, SSH
or API key. The listener closes immediately after that connection. Socket
framing retains partial NDJSON across receive timeouts; sends have a one-second
timeout and reject embedded newlines or oversized commands.

This replaces Windows QEMU stdio: its [input handler](https://raw.githubusercontent.com/qemu/qemu/master/chardev/char-win-stdio.c)
acknowledges the input byte even when `qemu_chr_be_can_write()` is false. The
[socket backend](https://raw.githubusercontent.com/qemu/qemu/master/chardev/char-socket.c)
instead limits reads to the UART's available capacity. In the failed recording
`20261203-104959-49290f`, `mode=solver` arrived as `modolver` despite 3 ms byte
pacing and separate UARTs. Port separation alone was therefore insufficient.
The raw input queue is 8 KiB, enough for the bounded 32-command test burst
(under 4 KiB) while replies wait for output. The original 2 KiB queue truncated
the first socket burst (`20261203-105747-48a399`); that failed check is preserved.

The lab gives boot/kernel debug output its own COM1 channel (`boot.log`) and
reserves COM2 for the controller's duplex stream (`guest.log`). The COM2 driver
is explicitly named `/dev/ser1` with `-u 1`; the device name does not imply COM1.
Both runners share `SerialGuest` so their host/guest port assignments agree.
QNX [documents the interference between a debug port and a normal serial driver](https://community.qnx.com/sf/wiki/do/viewHtml/projects.core_os/wiki/DebuggingTheKernel);
[QEMU permits multiple serial channels](https://www.qemu.org/docs/master/system/invocation.html).
FIFO changes alone were insufficient: the interrupted `20261203-103703-24b50a`
recording again returned a lease syntax error. Its one API request used 890
tokens. It is preserved separately and excluded from a full comparison.
Failed command replies now retain the received input before tokenization, so
a future malformed command can be diagnosed instead of losing that evidence.

`hello.seq` describes the next position in the telemetry ring, whereas the
backlog begins with older records. Both the controller and benchmark now use
`stream_sequence()` to check only ring records (`event`, `sample`, `decision`,
`overflow`). A `hello` before the backlog no longer causes a false sequence-gap
rollback. Real sequence gaps and overflow records still disable control.

The first transport check (`20261203-093907-791ad9`) exposed this startup bug
and failed; its recording is preserved. After the sequence correction, the
API-free QNX fault drills `20261203-094037-a8bae1` and
`20261203-104835-12aad6` passed the original 18 checks. The final socket/buffer
configuration passed **19 checks** in `20261203-105925-7eb9b2`, including exact
echoes of all 32 rejected, non-actuating transport probes, real policy
application, regression rollback and lease expiry. Host tests cover framing,
hello/backlog separation, explicit overflow rejection and concurrent status
publication. Full matched-workload results are recorded in
[the Step 15 report](policy-benchmark.md).

## Concurrent dashboard reads on Windows

The live viewer exposed a second failure: replacing `status.json` while another
process read it could raise Windows error 5 and interrupt the controller. The
shared `host/recording_io.py` now opens observations with read/write/delete
sharing and publishes replacement files with `ReplaceFileW` on Windows.
POSIX keeps its normal atomic rename. No delete gap or retry sleep was added
to the control loop. See Microsoft's [file sharing reference](https://learn.microsoft.com/en-us/windows/win32/api/fileapi/nf-fileapi-createfilew)
and [file replacement reference](https://learn.microsoft.com/en-us/windows/win32/fileio/moving-and-replacing-files).

Regression checks hold a real reader open while the controller publishes a new
status: that reader retains the old complete document, a new reader gets the
new complete document, and control stays enabled. The same publication helper
is used for the benchmark manifest and reports. The interrupted recording
`20261203-094642-499899` is preserved and excluded; its one API request used
897 tokens. It is not combined with the new comparison.

Suggested commit: `fix: stabilize QNX control and concurrent benchmark monitoring`
