# QEMU: the USB image as a virtual target, 2026-12-09

**Target.** The same QNX 8.0 image that boots the bare-metal AMD laptop from USB (`..\qnx_amd_image`, SHA-256
193b4512...35c3), started with `..\qnx_amd_image\qemu.ps1`:
- QEMU 11.1 with TCG (EPYC CPU model), 2 vCPUs and 2048 MiB of RAM; QNX sees 2047 MiB.
- The image is attached as a SATA disk, so `/persist` mounts from `/dev/hd0t179`.
- SSH is forwarded to 127.0.0.1:22433, and `~/.ssh/config` names it `Host qnx-qemu`.
- WHPX acceleration does not boot this image on the development host.

    scripts\deploy.ps1 -HostAddress qnx-qemu -NoBuild
    scripts\test-memgov.ps1 -HostAddress qnx-qemu -NoBuild                                # 48 passed, 0 failed
    scripts\run-battery.ps1 -HostAddress qnx-qemu -Port 22433 -Only cockpit -NoBuild -NoDeploy

**Results.**
- Integration checks: 48 of 48 passed ([test-memgov.txt](test-memgov.txt)). The grant reserve was sized to 75%.
- Cockpit A/B ([cockpit-report.md](cockpit-report.md), sizes x1.99): without enforcement the cluster lost
  **1,576** frames to memory and spent 33.0 s at CRITICAL. With memgov it lost **0** and spent 0 s at CRITICAL.
  The leak was frozen at 126.8 MiB.
- Late frames: 643 baseline and 370 managed. They come from CPU emulation (TCG), not from memory. Use bare
  metal ([../baremetal-amd/](../baremetal-amd/)) or the VirtualBox VM for timing.
