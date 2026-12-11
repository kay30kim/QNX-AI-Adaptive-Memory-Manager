# C cache integration with memgov

The existing `memory_workload` has an opt-in `--memgov` mode. It follows the
process's QNX memory budget and releases cached results when another managed
process requests memory. This is the application-side control connection;
it does not call an AI API or request extra grants for itself.

## Source map

The workload is C11, built with `qcc -O2`; it needs no C++ runtime.
Read the files in this order:

| File in `src/workloads/` | Responsibility |
| --- | --- |
| `memory_workload.c` | Parse options, generate requests, run them, print results |
| `buffer_pool.h` | Reuse fixed-size memory blocks within a fixed limit |
| `bounded_cache.h` | Keep computed results; evict the least recently used result |
| `memgov_cache.h` | Follow QNX budgets and acknowledge memory reclamation |
| `telemetry.h` | Calculate latency/throughput and write the existing CSV schema |
| `mt19937.h` | Preserve the original deterministic request sequence |

Each pool/cache has one owning thread and explicit `init`/`destroy` functions.
Payloads are allocated on demand and reused. Sample storage is reserved before
the run; live health reports reuse sorting space instead of allocating it every
ten requests. Full-run sorting space is allocated after measurement. The CSV's
`measurement_storage_bytes` continues to count the sample array, not sorting
space, metadata, or total process RAM.

This conversion covers our workload, its unit tests, and the image smoke test.
The optional host-side HiGHS dependency still requires its own C++ toolchain.

## Verify from Windows

### Run the checks

From the repository directory, run:

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\advisor\test-cache-memgov.ps1
```

No manual VM startup is needed. The launcher builds the
programs, starts an isolated QNX/QEMU guest, runs the cases and stops that guest.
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

## Validation evidence

The C conversion was checked on 2026-12-10: 52 workload cases and 17 live
budget/reclaim checks passed on QNX x86-64 in QEMU, as did the image smoke test
with its required pipe service. Both x86-64 and Arm builds passed; Arm execution
was not repeated for this conversion. All 159 host Python tests passed.

Against the saved C++ binary, four 4,096-request traces matched exactly, as did
the non-timing CSV fields in baseline, pool, cache and bypass modes. Both binaries
used `-O2`. Five measured runs per mode after warmup (20,000 requests, 4 KiB blocks,
no pacing, alternating order) gave median C elapsed times within 4% of C++, in
both directions. This QEMU check establishes comparable speed for those inputs,
not a general speed advantage from changing language.

The local integration run `measurements/cache-memgov/20261201-235917-c66f4e`
passed all 15 checks. The cache reported 7,602,176 payload bytes released;
memgov credited 7,454,720 bytes after verifying the private-memory drop. All five
executions completed the same 200 requests with matching request hashes and
result checksums. This verifies correctness and reclamation, not a latency or
minimum-RAM benchmark. The existing workload suite also passed all 48 QNX cases.

The live run `measurements/cache-memgov/20261202-215109-5beb49` passed 17 checks,
including periodic live samples and all five completion records.
