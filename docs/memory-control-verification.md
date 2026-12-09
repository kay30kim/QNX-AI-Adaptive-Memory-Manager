# Memory control verification on local QNX

This verification reproduces memory budgets and verified
idle-cache reclamation. It does not connect an AI advisor or establish the minimum
RAM needed on real hardware.

## Run on this Windows development PC

1. Open PowerShell in the repository directory.
   Connect AC power before fresh measurements. The launcher checks it before
   building and holds a temporary Windows idle-sleep request only during the
   experiment. Existing recordings can still be analyzed on battery.
2. Run `powershell -NoProfile -ExecutionPolicy Bypass -File .\scripts\verify-memory-control.ps1`.
3. Wait for the four experiments to finish. No dashboard keys, SSH login, or manual
   VM startup are required. The launcher builds the QNX binaries and boots a fresh
   invisible, diskless QEMU guest for each experiment; it stops its own guest after
   each run. Existing VM disks and saved measurements are not modified.
4. Read the `Report:` path printed at the end. Open that `report.json` in an editor.
   Each experiment also has a `guest.log` with the original QNX serial output.

The launcher uses `QNX_PYTHON`, `.build/python-runtime.txt`, or an installed Python
3.10+ (excluding the Windows Store alias). Override it with `-PythonExe <path>` if
needed. It requires QNX SDP configured in `qnx.local.json`, QEMU at
`C:\Program Files\qemu\qemu-system-x86_64.exe`, and the existing sibling
`qnx-hello-vm/output/build/ifs.build` boot template. The Python runner accepts
`--qemu <path>` for another installation. This is a local lab runner, not a portable
VM installer.

## Experiments and interpretation

| Experiment | What is checked |
| --- | --- |
| OTA baseline, 1024 MiB guest | Whole-file buffer with observation-only memgov |
| OTA managed, 1024 MiB guest | Same bytes and CRC, 2 MiB policy, observed cap and resident private memory |
| Static cache, 512 MiB guest | Two services with fixed budgets, same scenario work |
| Adaptive cache, 512 MiB guest | Grants and verified idle-cache reclaim, same scenario work |

The runner reads workloads from `scenarios/battery.json`. `report.json` includes
individual checks, measured private bytes, peak guest used bytes, service latency,
request counts, checksums and reclaim acknowledgements. A failed check is preserved
and causes a nonzero exit; it is never converted into a performance success.
Static provisioning may fail the service or free-memory contract at 512 MiB, which
is useful comparison evidence. Inspect each mode rather than treating the overall
exit code alone as a software defect.

The OTA comparison distinguishes application buffer size from QNX private-memory
measurements. Cache reclamation must have positive verified credit, and credit
must not exceed either acknowledged release or observed private-memory reduction.
Service checksums must agree across static and adaptive runs.

These guests run from the boot script as root, without Studio, solver, guard,
networking or an AI API. Their emulated timing and boot footprint differ from the
archived VirtualBox/qnxuser experiment. They do not reproduce its RAM sweep,
fault recovery battery, or universal performance claims. Those remain separate
validations. Original artifacts and existing VM setup are retained.

To recheck a completed run without booting a guest, run the same Python interpreter
with `scripts/verify-memory-control.py --analyze <printed-run-directory>`.

Suggested commit message: `test: add standalone QEMU verification for memory budgets and reclaim`

## Local observation, 2026-12-01

Run directory: `measurements/step9/20261201-233836-937f8d`. The launcher built all
10 QNX programs. All four guests completed and passed the QNX policy test.

| Measurement | Baseline / static | Managed / adaptive |
| --- | ---: | ---: |
| OTA resident private bytes | 8,949,760 | 1,282,048 |
| OTA working buffer bytes | 8,388,645 | 720,896 |
| Cache requests served | 750 / 750 | 750 / 750 |
| Map mean service time, us | 1392.8 | 957.5 |
| Media mean service time, us | 1290.1 | 904.2 |
| Peak guest used bytes | 467,456,000 | 456,777,728 |
| Cumulative verified reclaim bytes | 0 | 89,128,960 |

OTA private memory fell by about 85.7% (6.98x), with identical complete-file CRC.
The managed run had an observed 2 MiB cap and stayed within it. Cache service
checksums matched; no allocation failures, memory-caused frame loss, CRITICAL
samples, terminations or excessive reclaim credits were observed. The 85 MiB
reclaim total is accumulated across events, not a simultaneous 85 MiB saving.

**Both cache modes failed the 500 us mean-service target.** Therefore the report
correctly returns a nonzero exit. This run verifies the basic mechanisms, but
does not establish the full performance contract. Repeat the controlled
VirtualBox/hardware benchmark separately before declaring that contract met.
These are single-run observations, not statistically established improvements.

The 2026-12-03 follow-up did not rerun these four cases: the development PC was
on battery at 10%, and the user could not connect AC. The updated launcher was
verified to stop before a build or VM in that state. The earlier 500 µs failure
remains unresolved; no fresh success is claimed.
