# Multi-application benchmark evidence

[`20261207-221800-3a3433.zip`](20261207-221800-3a3433.zip) contains the finalized
30-job campaign from source commit `26dd9f0`. **28 jobs passed, two failed; 8/10
three-mode groups are valid.** No AI policy was applied. See
[the result and failure analysis](../../multi-app-benchmark.md#recorded-results-2026-12-07).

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
