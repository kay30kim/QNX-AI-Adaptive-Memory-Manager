# Multi-application benchmark evidence

The [latest full rerun](#full-rerun-on-current-sources), on commit `91020b6`,
passed 29/30 jobs with 9/10 valid groups. Earlier campaigns below remain
independent historical evidence; none is patched with selected successful runs.

[`20261207-221800-3a3433.zip`](20261207-221800-3a3433.zip) contains the finalized
30-job campaign from source commit `26dd9f0`. **28 jobs passed, two failed; 8/10
three-mode groups are valid.** No AI policy was applied. See
[the result and failure analysis](../../advisor/multi-app-benchmark.md#recorded-results-2026-12-07).

Archive SHA-256:

```text
b272d1a099ea2f1c9b2a844d855c7d2af41767f401c2ce598bae25e577b17693
```

The 2,944,048-byte archive contains `experiment.json`, `report.json`, per-job
reports, raw telemetry, control events, guest output, app logs and API proposal,
validation and usage files. Its `SHA256SUMS` lists all 301 evidence files. Failed
jobs are retained with missing final records left missing. VM images, symbols,
machine-specific build files and generated status pages are omitted.

From the repository root, with Python 3 available:

```powershell
python docs/evidence/multi-benchmark/verify.py docs/evidence/multi-benchmark/20261207-221800-3a3433.zip
```

For the launcher's configured Python runtime:

```powershell
$pythonExe = (Get-Content .build/python-runtime.txt -Raw).Trim()
& $pythonExe docs/evidence/multi-benchmark/verify.py docs/evidence/multi-benchmark/20261207-221800-3a3433.zip
```

The stdlib-only verifier reads the ZIP without extracting files, making API
calls or starting QEMU. It also accepts a finalized campaign directory. It checks
the manifest when present, reconstructs the planned jobs, recalculates app and
memory metrics for completed jobs, checks API accounting and reproduces the full
aggregate. Expected output includes:

```text
Evidence agrees: 28 completed jobs replayed; 30 API summaries checked.
Manifest: verified 301 files.
Campaign: incomplete; jobs 28/30; valid groups 8/10.
AI policies confirmed: 0; verdict: incomplete_evidence.
```

Exit zero means the evidence is internally consistent, **not** that the campaign
passed. The verifier does not rerun recorded control checks or attest that the
recorded binaries executed. A self-contained hash manifest detects inconsistency,
not provenance tampering. Live reproduction still requires the QNX toolchain,
QEMU, AC power and API configuration described in the benchmark guide.

Verifier validation also covered the historical interrupted campaign, a completed
API-free pressure campaign packaged as ZIP, and rejection of a modified file
against its manifest. The current archive was replayed successfully after export.

## Stability follow-up

[`20261207-233235-4d05d6.zip`](20261207-233235-4d05d6.zip) retains focused
pressure/soak validation: **10/12 jobs passed, 2/4 groups valid**, with two
executions excluded after QNX RPC timeouts. See the
[changes, tests and remaining issue](../../advisor/stability-validation.md).

The 1,847,220-byte archive contains 129 manifested files, including `source.patch`
and `provenance.json` for uncommitted code/test changes over `14d430e`. The source
patch excludes documentation and generated evidence. No commit was created.
Archive SHA-256:

```text
5e153ad5d7876d46c75915e8a63979d542a737001c4aecd6565a577d4ae3b8bb
```

```powershell
python docs/evidence/multi-benchmark/verify.py docs/evidence/multi-benchmark/20261207-233235-4d05d6.zip
```

Expected: ten completed jobs replayed, 12 API summaries checked, 129 hashes
verified, `incomplete` / `incomplete_evidence`. Successful replay is not a
12/12 pass or evidence of an AI benefit.

## Host idle-standby follow-up

[`20261208-083237-0c0ddb.zip`](20261208-083237-0c0ddb.zip) retains the same
pressure/soak plan with a scoped system-and-display wake request: **12/12 jobs
passed, 4/4 groups valid**, no recorded RPC failures or app disconnects. The
Windows System-log query for the campaign's UTC interval succeeded with zero
sleep/standby events. See the [result and causal limits](../../advisor/stability-validation.md#host-idle-standby-follow-up).

The 1,920,982-byte archive contains 132 manifested files. In addition to raw
benchmark evidence, it includes `power-events.json`, `previous-power-events.json`
and `export-power-events.ps1`. The exporter records inaccessible logs as
unavailable and exits nonzero. `source.patch` and `provenance.json` describe the
uncommitted source/test changes over `f12982b`; no commit was created.
Archive SHA-256:

```text
aa08b575297e5ad197749bb851b749a9414561e875e38af7be0cbee53e1fc02d
```

```powershell
python docs/evidence/multi-benchmark/verify.py docs/evidence/multi-benchmark/20261208-083237-0c0ddb.zip
```

Expected: 12 completed jobs replayed, 12 API summaries checked, 132 hashes
verified, `complete` / `ai_not_applied`. The verifier checks the power-audit files'
hashes but does not requery Windows logs or infer timeout causality. One raw
allocation denial was recovered without failed work; zero AI policies were
applied. This focused stability result does not replace the full campaign or
establish an AI benefit.

## Full rerun on current sources

[`20261208-152717-5c8305.zip`](20261208-152717-5c8305.zip) retains the complete
steady/burst/pressure/soak plan on commit `91020b6`: **29/30 jobs passed, 9/10
groups valid**. All 27 short runs and two soaks passed. The hybrid soak completed
its work but safety and navigation disconnected after QNX RPC timeouts, causing
a rollback. It remains excluded. See the
[full results and diagnostic limits](../../advisor/multi-app-benchmark.md#recorded-results-2026-12-08).

The 3,005,514-byte archive contains 304 manifested files. `provenance.json`
records commit `91020b6b5061ea2ec5fd4b088b50040166d744af` and no tracked source/test
changes; no source patch is needed. Raw evidence includes all jobs and failed
checks, plus `power-events.json` and its exporter. The successful audit found
zero sleep/standby events in the campaign's exact UTC interval. It does not
identify the RPC timeout cause. This archive covers the stated commit, not
subsequent implementation changes.

Archive SHA-256:

```text
ca71568fd17ee5bb3039998a2e5fb195f92b85a118435df8b792c7f86237653b
```

```powershell
python docs/evidence/multi-benchmark/verify.py docs/evidence/multi-benchmark/20261208-152717-5c8305.zip
```

Expected: 29 completed jobs replayed, 30 API summaries checked, 304 hashes
verified, `incomplete` / `incomplete_evidence`, 9/10 valid groups. All app logs
record complete work totaling 480,600 requests, but the failed soak's
disconnections prevent a passing comparison. All ten API calls validated;
9,939 tokens were recorded, with zero AI policies applied. Replay consistency
does not establish 30/30 stability, AI savings, or the separate 500 µs target.
