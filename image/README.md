# QNX 8.0 target image

The recipe for the image memgov runs on: QNX 8.0 for x86-64 (UEFI), built with the SDP 8.0 tools from
QNX's generic x86-64 BSP. The same disk image boots from a USB stick on a laptop (bare metal) and as a
SATA disk in QEMU, and memgov's scripts run on both unchanged.

**Not in this repository:** the BSP and everything generated from it (IFS, partitions, disk image).
They are covered by your QNX license, so you build them yourself. `build-image.ps1` checks the BSP
archive's SHA-256, and [`scripts/configure.py`](scripts/configure.py) reads the stock UEFI buildfile
straight from that archive and applies the changes below. From the recorded archive it reproduces the
buildfile of the tested image byte for byte.

## Boot customization

All of it is in [`scripts/configure.py`](scripts/configure.py):

- **PCI.** The AMD host-bridge module (`pci_hw-AMD_x86.so`) replaces the Intel one in all four places
  it is named.
- **Storage.** The stock block-driver startup is removed. `devb-umass` (the USB stick) and `devb-ahci`
  (QEMU's SATA disk) start; the NVMe, EIDE and SDMMC drivers are left out, so the laptop's internal
  disk is never touched. A storage script mounts the first of `/dev/umass0t179` or `/dev/hd0t179` as
  `/persist` (QNX6 Power-Safe, `-o sync=optional` because the stick has no cache flush) and checks a
  volume marker before using it.
- **SSH.** sshd accepts only key logins, for `qnxuser` and `root`, with the public key of whoever
  builds the image (`~/.ssh/id_ed25519.pub`, copied to the ignored `config/operator.pub`). The Ed25519
  host key lives on `/persist`; without `/persist`, sshd uses a RAM key with the same policy. The
  console prints the fingerprint, and memgov's QEMU scripts accept the key only if it matches.
- **Network.** Wired only. USB Ethernet drivers `ure` and `urndis` are added to the BSP's set. The host
  name is `qnx-amd`; a dhcpcd hook restarts `mdnsd` and registers `qnx-amd.local` with `dns-sd` on each
  lease. `/runtime` is a writable RAM flash device for DHCP and mDNS state.
- **Accounts.** root's home `/data/home/root` links to `/persist/root`, where memgov is deployed;
  `qnxuser`'s home is on `/persist`.
- **Console and power.** A `devc-con` text console. No ACPI power management, so closing the lid or
  unplugging AC never suspends QNX.
- **Disk.** MBR with a 64 MiB FAT32 EFI system partition (`EFI/BOOT/BOOTX64.EFI`) and a 400 MiB QNX6
  data partition.

## Build

Requirements: Windows, the QNX SDP 8.0 in `%USERPROFILE%\qnx800`, the BSP package
`com.qnx.qnx800.bsp.hw.x86_64` 0.5.0.00836 installed with QNX Software Center, Python 3.11 or newer,
and QEMU for the virtual test.

```powershell
image\build-image.ps1 -Build -Validate                  # extract the BSP, configure, compile, build and check the image
python image\scripts\virtual_ssh_test.py e1000e 22431 ahci   # QEMU: boot, root and qnxuser SSH, /persist
image\qemu.ps1                                          # run it as a memgov target (2 GiB, SSH on 127.0.0.1:22433)
image\flash.ps1                                         # write it to the only USB stick and verify the readback
```

`scripts\demo.ps1` then finds `image\artifacts\disk.img` by itself.

Every build is checked before use. `scripts/audit_elf.py` reads the packed IFS and checks the boot
commands and that every packed ELF finds its `DT_NEEDED` libraries. `scripts/validate_image.py` checks
the MBR, the FAT chain, the EFI application header, the QNX6 superblock and both partitions byte for
byte. `flash.ps1` writes only to a single removable USB disk that is neither a boot nor a system disk,
after re-checking its serial number and size, and accepts the write only if the full readback matches.

## Results

The recorded image (465 MiB, SHA-256 `193b45128ac4…`) booted on a bare-metal AMD laptop (Ryzen 5 3500U, 7122 MiB
visible to QNX) and in QEMU. On both, memgov passed 48/48 integration checks and the cockpit A/B; on
the laptop all 10 battery scenarios also passed (see the [README](../README.md#bare-metal-and-qemu)).

| Document | Contents |
|---|---|
| [build-report.md](docs/build-report.md) | Decisions, corrections and evidence from the bring-up |
| [hardware-compatibility.md](docs/hardware-compatibility.md) | Every device of the laptop and its QNX driver |
| [boot-instructions.md](docs/boot-instructions.md) | First physical boot, Secure Boot and BitLocker |
| [troubleshooting.md](docs/troubleshooting.md) | Symptoms in boot order and what to check |
