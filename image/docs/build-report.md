# Build and deployment record

Files under `logs/` and `artifacts/` named below are written by the build on the machine that runs it;
they are not committed (the image and its logs contain QNX binaries).

## Environment

Windows 11 x64. Native QNX tools performed the build. Windows QEMU 11.1.0 and VirtualBox 7.2.22 were available. QEMU's full path is C:\Program Files\qemu\qemu-system-x86_64.exe.

| Item | Verified value |
|---|---|
| SDP installation | %USERPROFILE%\qnx800 |
| Baseline | com.qnx.qnx800 8.0.0.00141T202311271501L |
| Microkernel package | com.qnx.qnx800.target.microkernel.core 2.8.0.00047T202610300907L |
| Guest OS | QNX 8.0.0 x86_64, kernel build 2026/10/30 |
| QNX_HOST | %USERPROFILE%/qnx800/host/win64/x86_64 |
| QNX_TARGET | %USERPROFILE%/qnx800/target/qnx |
| Software Center | C:\QNX\QNX Software Center |
| Generic x86-64 package | com.qnx.qnx800.bsp.hw.x86_64 0.5.0.00836T202610301504L |
| Preserved original | %USERPROFILE%\qnx800\bsp\BSP_x86_64_be-800_SVN1032634_JBN836.zip |
| ZIP SHA-256 | eeda94056565f2ade76cb67d2f1efea96f32a68e0f3555d20b2a5e37a3b1c12f |

## Commands and decisions

The following build commands ran on Windows. logs/clean.txt and logs/compile.txt contain the expanded compiler invocations. scripts/image.cmd contains the ordered image-generation commands and working directory. Timestamped setup and flash transcripts record validation and physical deployment.

The commands below are the original build record. The current smoke test is
`tests/smoke_test.c`; `build-image.ps1` now compiles it with `qcc -std=gnu11 -O2`.

    "C:\QNX\QNX Software Center\qnxsoftwarecenter_clt.bat" -destination "%USERPROFILE%/qnx800" -installPackage com.qnx.qnx800.bsp.hw.x86_64
    call "%USERPROFILE%\qnx800\qnxsdp-env.bat"
    qcc -Vgcc_ntox86_64 tests/minimal.c -o artifacts/minimal
    ntox86_64-readelf -h artifacts/minimal
    q++ -Vgcc_ntox86_64 -Wall -Wextra tests/smoke_test.cpp -o artifacts/smoke_test
    ntox86_64-readelf -ld artifacts/smoke_test
    make -C bsp clean
    make -C bsp install
    python scripts/configure.py
    make -C bsp/images/generic-uefi x86_64-generic-uefi.efi
    scripts\image.cmd
    python scripts/audit_elf.py
    python scripts/validate_image.py
    python scripts/virtual_test.py

The installed BSP top-level install target builds and installs sources, including startup-x86. The generic UEFI target packages the chosen configuration. The vendor disk_image target also references BIOS, SMMU and Intel-board images. The project uses the vendor QNX image tools directly for a UEFI-only medium. It uses an MBR ESP of type 0xEF and a Power-Safe partition of type 0xB3. Compiled board startup calls init_raminfo_uefi, init_smp and init_intrinfo. ACPI discovery and interrupt routing on the Ryzen firmware still need target evidence.

All four active PCI_HW_MODULE assignments use /lib/dll/pci/pci_hw-AMD_x86.so, including shell exports and PCI server configuration. The image includes its versioned implementation. No startup source changes were necessary. Generic USB, serial, network and DHCP drivers come from the BSP. The stock internal block-driver startup and automatic board customization were removed. qconn is available on demand. SSH uses a persistent unique host key, the operator public key and the unprivileged qnxuser account.

## Corrections made during validation

- mkifs parsed a shell brace inside the embedded storage script as a buildfile delimiter. An explicit shell if block fixed compilation.
- The default 64 MiB FAT geometry selected FAT12. Setting sec_per_clus=1 produced FAT32. The validator follows the FAT chain, verifies the PE32+ x86-64 EFI application payload and compares both raw partitions byte-for-byte with the filesystem images.
- The console driver rejected -h at runtime. Removed that switch.
- DHCP needed directories that support mkdir. The startup script now builds its writable /runtime on the BSP RAM flash device. The disk-backed data partition remains dedicated to persistence. The DHCP hook is explicitly executable in the Windows-built IFS.
- The packed ELF audit identified omitted unwind and LZMA dependencies. All 185 packed ELF objects inspected in the final image have their DT_NEEDED names present in the IFS inventory. Driver compatibility and late-loaded modules still need runtime testing.

## Runtime evidence and remaining work

QEMU UEFI loaded the removable-media executable from a snapshot-backed USB disk and reached a QNX shell. The smoke program exercised threads, bounded memory allocation, pipe IPC between parent and child, the monotonic clock and FIFO scheduling. VirtualBox firmware raised a general-protection exception before QNX. QEMU xHCI reported command-ring timeouts, and guest storage discovery did not supply /dev/umass0t179 in initial tests. The snapshot cannot modify the deliverable. The diagnostics script emitted a timestamped fallback report in /dev/shmem. A physical Ryzen boot, persistent storage, end-to-end SSH/SFTP, actual network controller support and real-time performance require testing on the laptop.

The medium is an 8 GB Kingston DT 101 G2 USB stick. Windows denied the initial unelevated raw open before any write. Elevated deployment used the device interface path, locked available volumes, flushed the disk and hashed the first image-length bytes on the USB. Compare the final flash transcript with artifacts/image.json. Windows may display the QNX6 partition as unknown. Decline any Windows prompt to format it.

## USB networking and SSH update (2026-12-09)

The development host's Wi-Fi profile was not embedded. The QNX 8.0 package catalog offers wpa_supplicant but Wi-Fi drivers only for Cypress/Synaptics DHD chips used on Raspberry Pi and automotive modules. No driver covers laptop Wi-Fi cards. scripts/configure.py now adds these changes:

- io-sock also loads devs-ure.so (Realtek RTL8152/8153/8156 USB Ethernet; its device table contains 0BDA:8153, the development host's adapter) and devs-urndis.so (RNDIS phone tethering).
- The host name qnx-amd is set before networking starts. dhcpcd.conf adds `hostname`. mdnsd starts after dhcpcd. The hook /sbin/dhcpcd-hooks/10-mdnsd restarts it after each lease and prints the leased address on /dev/con1. The hook runs before 20-resolv.conf, whose /etc write fails on the read-only IFS and logs `write on pipe with no reader`.
- sshd falls back to /etc/qnx-sshd-volatile.conf with a temporary host key in /dev/shmem when /persist is absent. The policy is otherwise identical: public key only, qnxuser only, no root login. The console prints the host-key fingerprint.

The ELF audit inspected 188 packed objects with all DT_NEEDED names present. QEMU runs with the e1000e and vmxnet3 NIC models obtained DHCP leases. A real SSH login as qnxuser with the development host's id_ed25519 succeeded through a host port forward. SCP uploaded artifacts/minimal, and the remote run returned 0. See logs/qemu-ssh-e1000e.txt, logs/qemu-ssh-vmxnet3.txt and their -client.txt transcripts. QEMU's legacy e1000 model never obtained a lease, which explains the earlier off-host failure. In logs/qemu-mdns-e1000e.txt, mdnsd restarts automatically after the lease. An mDNS answer could not be observed through QEMU user networking, which carries no multicast, so qnx-amd.local resolution still needs a physical LAN check.

## First physical boot (AMD laptop, 2026-12-09)

The laptop firmware reported "boot fail" until Secure Boot was disabled. QNX then booted to a black panel. It obtained an address by DHCP through an ASIX AX88772C adapter (devs-axe). It accepted the operator's SSH key as qnxuser. The verified inventory is in [hardware-compatibility.md](hardware-compatibility.md) and in a hardware log (logs/, not committed).

Two defects surfaced, and both are fixed in the image built afterwards:

- /persist did not mount. fs-qnx6 logged `/persist failed with E30 - hardware lack of SYNC`. The Kingston stick has no cache-flush command. A manual mount -t qnx6 -o sync=optional succeeded on the target, showing 400 MB with the volume marker present. The storage script now uses that option. sshd had fallen back to its RAM host key, as designed.
- qnx-amd.local did not resolve. mdnsd answered nothing, and its SIGUSR1 state dump showed no authoritative records. Running dns-sd -P qnx-amd _ssh._tcp local 22 qnx-amd.local <ip> on the target made Windows resolve qnx-amd.local to the leased address and reach it by ping. The image now packages dns-sd and libdns_sd.so.1, and the 10-mdnsd hook starts that registration on each lease. In QEMU the hook started dns-sd with the leased address automatically.

The ELF audit of the rebuilt image inspected 190 objects with all DT_NEEDED names present.

## Official sources

[Build overview](https://www.qnx.com/developers/docs/BSP8.0/com.qnx.doc.bsp_x86_64.generic_8.0/topic/bsp_build.html) · [Command-line build](https://www.qnx.com/developers/docs/BSP8.0/com.qnx.doc.bsp_x86_64.generic_8.0/topic/build_commandline.html) · [Offline disk images](https://www.qnx.com/developers/docs/BSP8.0/com.qnx.doc.bsp_x86_64.generic_8.0/topic/bsp_build_offline.html) · [Driver commands](https://www.qnx.com/developers/docs/BSP8.0/com.qnx.doc.bsp_x86_64.generic_8.0/topic/driver_commands.html) · [Release notes](https://www.qnx.com/developers/docs/BSP8.0/com.qnx.doc.bsp.releasenotes/topic/rel_sdp80.bsp.x86_64.generic.html).

## Hackathon target update (2026-12-09)

The image runs the memgov repository without changes to that repository's scripts:

- sshd allows root with the operator key only (PermitRootLogin prohibit-password, AllowUsers qnxuser root). Passwords stay refused.
- root's home is /data/home/root, an IFS link to /persist/root (mode 700). /data/home/qnxuser links to qnxuser's home /persist/home.
- /usr/bin/awk is packaged (test-memgov.ps1 parses pidin -F output with it). Every other command the repo runs on the target (nohup, sleep, slay, pidin, grep, ln, chmod, tail, /tmp) was already present.
- devb-ahci starts after devb-umass, and the storage script mounts the first of /dev/umass0t179 or /dev/hd0t179. In QEMU the image attached as a SATA disk therefore gets its persistent /persist. The AMD laptop has no SATA controller (PCI class 01/06 is absent from its hardware log), and NVMe stays without a driver.
- No memory limit is set: QNX uses all RAM the firmware reports (7122 MB on the AMD laptop).

The ELF audit inspected 192 packed objects with all DT_NEEDED names present. scripts/virtual_ssh_test.py e1000e 22431 ahci booted the image in QEMU from the SATA disk. Key logins as qnxuser and root with the repo's ssh options (MACs=hmac-sha2-512) succeeded. /persist was mounted from /dev/hd0t179, mkdir -p /data/home/root/memgov succeeded, awk ran, and pidin -F '%a %N' | awk found sshd.

## memgov on the target (2026-12-09)

The memgov repository ran unchanged against this image. The changes for larger RAM are in the memgov sources.
- On the AMD laptop, scripts\deploy.ps1 and scripts\test-memgov.ps1 passed 48 of 48 checks. scripts\run-battery.ps1 passed all 10 scenarios (12 judged runs) with sizes scaled x6.95. In the cockpit A/B, the cluster lost 1,733 of 3,600 frames to memory without enforcement and none with memgov.
- qemu.ps1 booted the same image in QEMU (TCG, 2048 MiB, /persist on /dev/hd0t179). There, 48 of 48 checks passed, and the cockpit A/B went from 1,576 frames lost to none.
- Windows Hypervisor Platform (WHPX) did not boot the image on the development host. With the default CPU, QNX printed nothing after the UEFI loader started. With -cpu max, OVMF faulted in PlatformPei. QEMU therefore runs with TCG.

flash.ps1 writes the image in one step. It selects the only USB disk that is neither boot nor system and can hold the image, elevates through UAC and calls scripts/confirmed_flash.ps1 with that disk's number, serial and size. It accepts success only when the transcript shows the expected readback hash.

## Final medium

The final image is artifacts/disk.img, 487587840 bytes (465 MiB). SHA-256 is 193b45128ac4614f23b040f938b51300de0d240b4e62efa52864dac2b2d835c3. The FAT32 ESP occupies 64 MiB from offset 1 MiB. The QNX6 data volume occupies 400 MiB from offset 65 MiB. The EFI executable is 16590336 bytes. flash.ps1 wrote it to the Kingston stick, and the full raw-device readback matched; see logs/flash-20261209-031228.txt. Earlier images: logs/flash-20261209-024401.txt (a85d02045fcb..., first verified SSH and mDNS on the AMD laptop), logs/flash-20261209-011433.txt (4824215048be..., first physical boot) and logs/flash-20261209-004444.txt (c19125073bf2...). No Windows boot configuration or firmware entries were changed.

QEMU limits: attached as usb-storage, the image boots, but QNX's devb-umass never sees QEMU's USB disk, so /persist is missing and sshd uses a temporary host key; attach it as a SATA disk (the ahci mode of virtual_ssh_test.py) for a persistent /persist. User-mode networking carries no multicast, so qnx-amd.local resolves only on a physical LAN; in QEMU use the forwarded port.

