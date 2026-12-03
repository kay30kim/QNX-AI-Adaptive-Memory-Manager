# C++ cache integration with memgov

The existing `memory_workload` has an opt-in `--memgov` mode. It follows the
process's QNX memory budget and releases cached results when another managed
process requests memory. This is the application-side control connection;
it does not call an AI API or request extra grants for itself.

## Verify from Windows

### Watch live bars in the PowerShell dashboard

1. From the repository directory run `powershell -ExecutionPolicy Bypass -File .\menu.ps1`.
2. Widen the terminal to at least 100 columns (150+ recommended).
3. Type **L**, then **Enter**. Building and booting takes a moment. This launches
   an isolated QNX/QEMU test, so the configured SSH VM may remain off.
4. Watch the middle panel: fixed cache, absent governor, budget reduction,
   reclaim and disconnect run in sequence. Bars show capacity/configured maximum
   and owned payload/configured maximum. Progress, hit ratio and released payload
   update during execution. These are real application counters, not simulated bars.
5. **M + Enter** returns to host/guest memory; **A + Enter** shows saved offline AI
   results; **L + Enter** reopens the running demo or starts another after it ends.
   **K + Enter** stops the task; **Q + Enter** closes the dashboard.

The fixed-run peak is compared with each managed run only after matching completed
request sequences and result checksums. While running, comparison remains pending.
Released bytes are cumulative client payload counts, not independently verified
QNX RAM savings; the final integration report checks verified reclamation.
No sample for more than two seconds while running is marked `STALE`. Final values
remain visible with their completion state and test exit code.

This view runs the dedicated five-case lab, not whichever unrelated numbered
program is selected. AI is not connected. Existing `A` charts are still saved
results. The native Rust/C++ front ends have not gained a dedicated bar view;
use the PowerShell dashboard for these instructions.

For live text output without the dashboard, append `-Live` to the command below.

### Run the checks without the dashboard

From the repository directory, run:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\test-cache-memgov.ps1
```

No manual VM startup or dashboard key presses are needed. The launcher builds the
programs, starts a diskless QNX/QEMU guest, runs the cases and stops that guest.
It uses the same Python/SDP/QEMU and sibling boot-template prerequisites as
[memory-control-verification.md](memory-control-verification.md). Open the printed
`report.json` to see individual PASS/FAIL checks; `guest.log` has the full output.
Files are saved under `measurements/cache-memgov/<run>/`.

Cases compare the same 200 requests and checksums with: ordinary cache, no governor,
a running governor with a smaller runtime cap, verified reclamation, and governor
shutdown. The reclaim consumer asks for more than available headroom, forcing a
real donor request. Checks require memgov to credit a positive observed private
memory reduction, not just the client's release counter.

## Run your own QNX workload

Deploy `.build/qnx/memory_workload` to QNX and start memgov as in the existing
deployment workflow. Add a rule matching the executable name, for example:

```ini
rule=memory_workload:normal:budget=12
```

Run inside QNX:

```sh
./memory_workload --mode cache --memgov --bytes 262144 --pool-blocks 64 --cache-bytes 16777216 --keys 64 --requests 200 --interval-ms 20
```

`--cache-bytes` remains the user's maximum, not a promise to allocate it. The
client polls its policy about every 100 ms between requests and while waiting.
It subtracts non-cache private memory, page-rounded payload allocations, one
scratch block and a 1 MiB safety margin. Whole blocks are retained within the
remaining budget. This is conservative capacity selection, not proof that all
future process allocations fit; an impossibly small budget can still fail.

Opt-in payloads use `mmap`/`munmap` so evictions return QNX private pages instead
of merely returning blocks to the malloc heap. The default cache allocator is
unchanged. The program's `cache_bytes` reports payload bytes; it excludes page
rounding and metadata and must not be labeled RSS or total QNX RAM.

On a reclaim request, the owning thread evicts cached results and trims idle
buffers, acknowledges released payload bytes, and keeps capacity at zero until
the policy limit changes. Subsequent requests compute the same results using a
temporary block. memgov independently verifies actual memory returned.

If memgov is absent or a connected policy/report call fails, the cache switches
to zero capacity. Processing continues if a scratch allocation still fits.
There is no automatic reconnect; restart the workload after restoring memgov.
Established control exchanges have a 100 ms timeout; this test covers graceful
shutdown, not every possible hang during initial subscription.

Control events are emitted on stderr:

- `event=policy`: effective limit and selected cache capacity.
- `event=reclaim`: released payload bytes.
- `event=fallback`: connection unavailable; cache disabled.
- Final `updates`, `reclaims`, `disconnects`, `released_bytes` counters.

Dynamic mode rejects `--metrics-csv`, whose existing rows assume one fixed cache
capacity, and `--trace-only`. Ordinary modes and their existing CSV remain intact.
Live dashboard visualization and a dynamic-capacity CSV schema are separate work.

Suggested commit message: `feat: connect C++ cache to memgov budgets and verified reclaim`

## Validation evidence

The local integration run `measurements/cache-memgov/20261201-235917-c66f4e`
passed all 15 checks. The cache reported 7,602,176 payload bytes released;
memgov credited 7,454,720 bytes after verifying the private-memory drop. All five
executions completed the same 200 requests with matching request hashes and
result checksums. This verifies correctness and reclamation, not a latency or
minimum-RAM benchmark. The existing workload suite also passed all 48 QNX cases.

The live run `measurements/cache-memgov/20261202-215109-5beb49` passed 17 checks,
including periodic live samples and all five completion records. Its 105 progress
records can be replayed through the dashboard parser with:

```powershell
powershell -ExecutionPolicy Bypass -File .\tests\test_cache_live.ps1 -LogPath .\measurements\cache-memgov\20261202-215109-5beb49\guest.log
```
