# QNX 8.0 on 64-bit Arm, in QEMU

memgov's target programs build for `aarch64le` (`scripts\build-qnx.ps1 -Arch aarch64le`). This folder
boots QNX 8.0 for Arm in QEMU so they can also run there: QEMU's `virt` machine, two emulated
Cortex-A57 cores, 2 GiB of RAM. The image is made with the SDP's own `mkqnximage`; nothing in it
is specific to memgov except the second SSH login.

Emulation (TCG) shows that the programs work on Arm: the same integration checks and the same cockpit
A/B as on x86-64. It does not show Arm timing, so frame lateness and latencies measured here say
nothing about real Arm hardware. memgov has not been run on an Arm board.

**Not in this repository:** the two QNX packages, the image and the logs (`pkgs\`, `vm\`, `logs\`,
all ignored by git). They fall under your QNX license and are rebuilt by `build.ps1`.

## Use

```powershell
image\qemu-aarch64\build.ps1          # pkgs\ (first time only), then mkqnximage -> vm\output\ifs.bin, disk-qemu
image\qemu-aarch64\run.ps1 start      # boots in about 40 s; console in logs\serial.log; SSH on 127.0.0.1:22434
image\qemu-aarch64\test.ps1           # build for aarch64le, deploy, 48 checks, cockpit A/B, failure drill
image\qemu-aarch64\run.ps1 stop
```

`run.ps1 start` writes `ssh_config` with the host alias `memgov-arm`, so
`ssh -F image\qemu-aarch64\ssh_config memgov-arm` gives a root shell. The repository's scripts take the
same file through `$env:MEMGOV_SSH_CONFIG`, plus `-Arch aarch64le`:

```powershell
$env:MEMGOV_SSH_CONFIG = "$PWD\image\qemu-aarch64\ssh_config"
scripts\deploy.ps1 -HostAddress memgov-arm -Arch aarch64le
scripts\test-memgov.ps1 -HostAddress memgov-arm -Arch aarch64le
```

Requirements: QNX SDP 8.0 in `%USERPROFILE%\qnx800`, the QNX Software Center (its command-line tool
installs the packages), QEMU for Windows with `qemu-system-aarch64`, and `~\.ssh\id_ed25519.pub`. Other
locations can be passed with `-SdkEnv`, `-SoftwareCenter` and `-PublicKey`.

## What the scripts do

- **Packages.** The SDP install has neither `startup-qemu-virt` nor `devb-virtio` for `aarch64le`.
  `build.ps1` installs `com.qnx.qnx800.target.qemuvirt` and `com.qnx.qnx800.target.driver.virtio.devb`
  with `qnxsoftwarecenter_clt -unmanaged -destination pkgs`. The SDP itself is not changed.
- **Image.** [`build.sh`](build.sh) runs `mkqnximage --type=qemu --arch=aarch64le --ram=2G
  --ip=dhcp --ssh-ident=<key>` with `pkgs\` searched before `$QNX_TARGET`. mkqnximage authorizes the
  key for root only. memgov's scripts also log in as `qnxuser`, so a `data_files.custom` snippet adds
  the same key to `/data/home/qnxuser/.ssh/authorized_keys`.
- **Machine.** [`run.ps1`](run.ps1) follows mkqnximage's own aarch64 runner: Cortex-A57, `-kernel
  ifs.bin`, the disk as the first virtio-mmio device (devb-virtio expects it at `0xa003e00`), then
  the network card. It differs in three ways:
  - QEMU user networking forwards SSH to 127.0.0.1, where mkqnximage uses a Linux bridge.
  - The machine is `virt-5.2`; QEMU 11 no longer offers mkqnximage's `virt-4.2`.
  - SSH accepts the guest's host key on first connection, into a per-start `known_hosts` here.
- **Checks.** [`test.ps1`](test.ps1) runs the repository's `build-qnx.ps1`, `deploy.ps1` and
  `test-memgov.ps1` with `-Arch aarch64le`, then `memgov-studio battery` for the cockpit A/B and the
  controller-failure drill (target profile `qemu`), and writes the A/B report.

## Results

[docs/sessions/qemu-aarch64/](../../docs/sessions/qemu-aarch64/).

On Arm, `memgov-identify` reports the platform as `unknown`. Its hypervisor evidence is the x86 CPUID
instruction, and QEMU's `virt` machine has no PCI device it recognizes. Sessions record the requested
profile (`qemu`) next to it.
