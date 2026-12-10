# QEMU, 64-bit Arm: QNX 8.0 aarch64le, 2026-12-10

**Target.** QNX 8.0 for `aarch64le`, built with the SDP's `mkqnximage` from
[image/qemu-aarch64/](../../../image/qemu-aarch64/):
- QEMU 11.1 `virt-5.2` with TCG emulating two Cortex-A57 cores and 2048 MiB of RAM.
- The disk is on virtio-mmio (`devb-virtio`) and the network on virtio-net (`devs-vtnet_mmio`).
- SSH is forwarded to 127.0.0.1:22434.

memgov ran as `qcc -Vgcc_ntoaarch64le` builds of the same sources and configuration as on x86-64,
with no source change.

    image\qemu-aarch64\build.ps1
    image\qemu-aarch64\run.ps1 start
    image\qemu-aarch64\test.ps1        # build-qnx.ps1, deploy.ps1, test-memgov.ps1 with -Arch aarch64le,
                                       # then memgov-studio battery: cockpit A/B and fallback drill

**Results.**
- **Integration checks:** 48 of 48 passed ([test-memgov.txt](test-memgov.txt)).
- **Cockpit A/B** ([cockpit-report.md](cockpit-report.md), [cockpit-battery.md](cockpit-battery.md), sizes x2):
  - Without enforcement the cluster lost **1,711 of 3,586** frames to memory and spent 29.5 s at CRITICAL.
  - With memgov it lost **0 of 3,577** and spent 0 s at CRITICAL. The leak was frozen at 128.8 MiB after 4.0 s.
  - Minimum free RAM was 0.9 MiB without enforcement and 499.3 MiB with memgov.
  - An exploratory run on an identical image, before this recipe moved into the repository, gave
    1,732 of 3,571 frames lost and 0 of 3,579.
- **Controller-failure drill:** 1 of 2 runs passed in this validation:
  - Run 2 passed ([drill-2-battery.md](drill-2-battery.md)): 2 control fallbacks, 2 recoveries,
    2 lease fallbacks, memgov restarted by memgov-guard, and no cluster frame lost to memory.
  - The exploratory run also passed, so 2 of 3 drill runs on Arm passed in total.
  - Run 1 failed ([drill-1-battery.md](drill-1-battery.md)): the solver → memgov rules step was not
    recorded, so it shows 1 control fallback and 1 lease fallback. memgov-guard still restarted memgov,
    and the cluster still lost no frame to memory.
- **Sessions:** [qemu-aarch64-sessions.zip](qemu-aarch64-sessions.zip) has the four sessions, re-judged
  with the same verdicts by `memgov-studio verify`. Absolute host paths were reduced to session names.

**Why drill run 1 failed.** This is a margin in the drill, not an Arm difference.
- In each control cycle (every 5 s) the studio first runs a pending probe of the level above, then
  the active level ([`main.rs`](../../../host/memgov-studio/src/main.rs), `cycle`).
- With an advisor probe pending, a hung solver can therefore take up to 5 s + 2.0 s (advisor
  deadline) + 1.5 s (solver deadline) = **8.5 s** to detect.
- The drill keeps the solver hung for **8 s** (from 20 s to 28 s).
- In run 1 (times from the scenario start) the advisor probe failed at 26.5 s. The solver call after it
  reached its 1.5 s deadline at 28.0 s, the moment the faults were cleared, and the solver answered.
- The recorded x86-64 drills passed; their cycle phase did not hit this case. A drill window of at least
  9 s, or running the active level before the probe, removes the race.

**What this does not show.**
- TCG emulation does not reproduce Arm timing. Late frames (433 baseline, 809 managed) and latencies
  here come from emulation, so measure timing on hardware.
- memgov-identify reports the platform as `unknown`. Its hypervisor evidence is x86 CPUID, and the
  `virt` machine has no PCI device it knows.
- memgov has not run on an Arm board.
