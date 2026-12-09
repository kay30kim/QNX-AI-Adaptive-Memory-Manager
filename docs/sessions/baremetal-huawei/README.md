# Bare metal: Huawei laptop, 2026-12-09

**Target.** Huawei laptop: AMD Ryzen 5 3500U (4 cores / 8 threads), 8 GB. QNX sees 7122 MiB
(7,468,675,072 B). QNX OS 8.0.0 boots from a USB stick built in `..\qnx_amd_image` (image SHA-256
193b4512...35c3) and runs from RAM. Networking is USB Ethernet (ASIX AX88772C), and the target is reached as
`qnx-amd.local`. No RAM limit is set.

**What ran.** Binaries were built with `scripts\build-qnx.ps1` (static, `qcc -Vgcc_ntox86_64`) from this
commit's sources. The sessions record `working_tree_dirty: true` because the RAM-scaling change was
committed after the runs.

    scripts\deploy.ps1 -HostAddress qnx-amd.local
    scripts\test-memgov.ps1 -HostAddress qnx-amd.local -NoBuild           # test-memgov.txt: 48 passed, 0 failed
    scripts\run-battery.ps1 -HostAddress qnx-amd.local -NoBuild -NoDeploy  # battery.md, battery.json, paired.json

**Results.**
- Integration checks: 48 of 48 passed. The reclaim check sized its grant reserve to 90% from the measured free RAM.
- Battery: 10 of 10 scenarios passed, and all 12 judged runs passed.
- Scaling: the 7 scenarios marked `scale_with_ram` ran with sizes x6.95, and memgov ran with
  `leak.growth_mib=222` (`ram-memgov-battery.conf`). The factor and the RAM size are in each session's
  `meta.json` (`ram`).
- Offline check: `memgov-studio verify` re-judges the raw sessions in `baremetal-sessions.zip` to the same verdicts.

Digital cockpit A/B at x6.95 ([cockpit-report.md](cockpit-report.md)):

| | memgov observing only (dry-run) | memgov enforcing, solver planning |
|---|---|---|
| Cluster frames lost to memory | **1,733** of 3,600 | **0** of 3,600 |
| Cluster frames late (timing) | 0 | 0 |
| Minimum free RAM | 1.1 MiB | 1,718.5 MiB |
| Time at CRITICAL (< 12% free) | 33.0 s | 0.0 s |
| Leaking process | grew to 4,128.6 MiB | frozen at 635.8 MiB, 4.7 s after it started |
| Reaction latency (kernel trigger to limit), p50 / p99 | 52 / 75 µs (would-be) | 77 / 524 µs |
| memgov CPU | 0.171% of one core | 0.141% of one core |

Differences from the 1 GiB VM:
- **Late frames.** On the VM they are timing noise (54 and 124 late frames); here there are none.
- **slow-leak, rules only.** On the VM it reached CRITICAL for 16.5 s; here it never did. Scaling multiplies
  the workloads, not QNX's own use of RAM. At the start of a scenario QNX used 6% of this machine's RAM against 19% of
  the VM's, so the same scaled leak leaves more room. The managed run passes its checks either way.
- **ram-contract.** It keeps fixed 192 MiB caches by design, so with 7 GiB every strategy passes without
  reclaim. The 768 → 512 MiB capacity result needs the VM sweep.
