# Pending work (handoff)

Written 2026-12-09 at the close of the session that prepared the QNX target image and ran the battery
on bare metal and QEMU. Check each item against `git status` / `git log` before acting: other sessions
work in this tree too. Delete an item when it is done, and this file when it is empty.

## Target status (no action needed)

The QNX 8.0 USB image is final for the hackathon. Do not change it unless this repo needs a binary
that the image lacks.

- Image repo: `C:\Users\Nico\Desktop\programas\qnx_amd_image`, branch `hackathon-target` (local only, no
  remote). Rebuild with `.\setup_qnx_baremetal.ps1 -Build -Validate`, write the stick with `.\flash.ps1`,
  start the VM with `.\qemu.ps1` (SSH alias `qnx-qemu`, port 22433, TCG only).
- Bare metal: Huawei laptop, Ryzen 5 3500U, 7122 MiB visible to QNX, `root@qnx-amd.local` (key-only
  SSH, `-o MACs=hmac-sha2-512`). Checked on 2026-12-09 20:23: booted from the USB, `/persist` mounted
  (85 of 400 MB used), sshd/mdnsd/dhcpcd running, no errors in `slog2info`.
- Not in the image by design: NVMe driver (QNX runs from RAM off the stick) and Wi-Fi (USB Ethernet,
  ASIX AX88772C).

## Pending

1. **Uncommitted `qemu.ps1` change in the image repo.** Another session added `-Disk <path>` (its own
   writable copy of the image per run, for parallel or failed runs) and `-QemuDir` / `$env:QEMU_DIR` on
   2026-12-09 16:13. It parses, but it has not been boot-tested. Boot it once with `-Disk`, then commit it
   on `hackathon-target`.
2. **`hackathon-target` is not merged into `main`** in the image repo (commits d8fd890, 040a1f7).
   Merge it when the owner agrees.
3. **`nico/memory` is ahead of origin by 5 commits** (60b8198, 919b065, d0814c0, 2880a94, c8a2db1).
   Push only when the owner asks.
4. **Uncommitted work in this tree** from the session that ran the bare-metal learning runs. At 20:30
   there were 16 modified files and four new ones: `docs/experiments.md`, `docs/platform.md`,
   `docs/protocol.md` and `scripts/demo-report.ps1`. That session should commit its own work. Do not
   discard it.
5. **Record bare metal vs VM in each session (not implemented).** The owner asked whether SSH can
   tell a bare-metal target from a VM. It can, and the probe below was verified on both targets:

   | | Huawei | QEMU (`qemu.ps1`) |
   |---|---|---|
   | CPU brand | AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx | AMD EPYC Processor |
   | CPUID.1:ECX bit 31 (hypervisor present) | 0 | 1 |
   | CPUID 0x40000000 signature | none | `TCGTCGTCGTCG` |
   | PCI vendor:device (`pci-tool -v`) | 1022:15xx, 15b7:5006, 10ec:c822, 1002:15d8 | 1234:1111, 8086:10d3, 8086:29c0 |

   Other signatures: `VBoxVBoxVBox`, `KVMKVMKVM`, `Microsoft Hv` (not tested here). A VM can be set up
   to hide the bit, so report the verdict together with the CPU brand, the PCI IDs and the RAM.

   Plan:
   - Add the probe as a target tool, built by `scripts/build-qnx.ps1` and installed by `scripts/deploy.ps1`.
   - Have memgov-studio run it when a scenario starts. Record
     `"target": {"cpu", "hypervisor_bit", "hypervisor", "verdict"}` in `meta.json`, the report and the
     battery table.
   - Test on both targets.

   This touches `host/memgov-studio/src/scenario.rs` and `main.rs`, which item 4 also modifies. Start
   after that work is committed.

   ```c
   /* hwid.c: qcc -Vgcc_ntox86_64 -O2 -Wall -static hwid.c -o hwid; exit status 1 = VM */
   #include <stdio.h>
   #include <string.h>
   #include <cpuid.h>
   int main(void) {
       unsigned a, b, c, d; char brand[49] = {0}, hv[13] = {0};
       for (unsigned i = 0; i < 3; ++i) { __cpuid(0x80000002 + i, a, b, c, d);
           memcpy(brand+16*i,&a,4); memcpy(brand+16*i+4,&b,4); memcpy(brand+16*i+8,&c,4); memcpy(brand+16*i+12,&d,4); }
       __cpuid(1, a, b, c, d); int flag = (c >> 31) & 1;
       if (flag) { __cpuid(0x40000000, a, b, c, d); memcpy(hv,&b,4); memcpy(hv+4,&c,4); memcpy(hv+8,&d,4); }
       printf("cpu: %s\nhypervisor bit: %d\nhypervisor: %s\nverdict: %s\n", brand, flag, flag ? hv : "-",
              flag ? "VIRTUAL MACHINE" : "BARE METAL (no hypervisor reported)");
       return flag; }
   ```
6. **Open results, already documented in `docs/sessions/baremetal-huawei/README.md`:**
   - `ram-contract` passes trivially with 7 GiB. The capacity result still needs the VM RAM sweep.
   - `slow-leak` in rules mode never reached CRITICAL on bare metal; QNX's idle share of RAM is 6% there
     and 19% on the VM.

   Decide whether either needs more work.

## Huawei checklist

- Shut down with `ssh root@qnx-amd.local shutdown -b`.
- Before booting Windows again: enable Secure Boot in the firmware, then run
  `manage-bde -protectors -enable C:`.
- After reflashing the stick, run `ssh-keygen -R qnx-amd.local` on the host (new host key).
