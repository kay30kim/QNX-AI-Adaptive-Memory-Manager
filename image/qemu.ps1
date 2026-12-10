<#
.SYNOPSIS
Runs the QNX image in QEMU as a memgov target (the same image as the USB stick).

.DESCRIPTION
The image is attached as a SATA disk, so /persist (homes, host key, deployed programs) survives
reboots in artifacts\qemu-disk.img, a copy of artifacts\disk.img made on first use (-Fresh recopies it).
SSH is forwarded from 127.0.0.1:<Port>. QEMU emulates the CPU (TCG, EPYC model). On the development host
WHPX (Windows Hypervisor Platform) does not boot this firmware/image (OVMF faults in PlatformPei, or
QNX hangs after the loader), so -Accel whpx is only for trying other hosts.
The serial console stays in this window; close it or press Ctrl+C to stop the VM.

  .\qemu.ps1                       2 GiB, 2 CPUs, SSH on 127.0.0.1:22433
  .\qemu.ps1 -MemoryMiB 4096 -Cpus 4
  .\qemu.ps1 -Fresh                start again from the flashed image
  .\qemu.ps1 -Disk D:\runs\a.img   use (and on first use create) another writable copy of the image,
                                   so that concurrent or failed runs never share state
  .\qemu.ps1 -QemuDir D:\qemu      QEMU installed elsewhere (default: $env:QEMU_DIR, else C:\Program Files\qemu)

~/.ssh/config can name it (Host qnx-qemu, HostName 127.0.0.1, Port 22433), so the memgov scripts run
with -HostAddress qnx-qemu. memgov-studio and run-battery.ps1 take the port separately (-Port).
#>
param([int]$MemoryMiB = 2048, [int]$Cpus = 2, [int]$Port = 22433, [ValidateSet('whpx', 'tcg')][string]$Accel = 'tcg', [switch]$Fresh, [string]$SerialLog = '',
      [string]$Disk = '', [string]$QemuDir = '')
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$qemu = if ($QemuDir) { $QemuDir } elseif ($env:QEMU_DIR) { $env:QEMU_DIR } else { 'C:\Program Files\qemu' }
$exe = Join-Path $qemu 'qemu-system-x86_64.exe'
if (!(Test-Path $exe)) { throw "QEMU not found at $exe (pass -QemuDir or set QEMU_DIR)" }
$image = Join-Path $root 'artifacts\disk.img'
$disk = if ($Disk) { $Disk } else { Join-Path $root 'artifacts\qemu-disk.img' }
if (!(Test-Path $image)) { throw "Missing $image. Run .\build-image.ps1 -Build -Validate" }
if ($Fresh -or !(Test-Path $disk)) { Copy-Item $image $disk -Force; Write-Host "Fresh VM disk: $disk" }
$cpu = if ($Accel -eq 'whpx') { @('-cpu', 'max') } else { @('-cpu', 'EPYC') }
$serial = if ($SerialLog) { @('-serial', "file:$SerialLog") } else { @('-serial', 'stdio') }
$qemuArgs = @('-machine', 'q35', '-accel', $Accel) + $cpu + @('-smp', "$Cpus", '-m', "$MemoryMiB",
    '-drive', "if=pflash,format=raw,unit=0,readonly=on,file=$qemu\share\edk2-x86_64-code.fd",
    '-drive', "if=pflash,format=raw,unit=1,snapshot=on,file=$qemu\share\edk2-i386-vars.fd",
    '-display', 'none') + $serial + @('-monitor', 'none',
    '-drive', "if=none,id=disk,file=$disk,format=raw",
    '-device', 'ide-hd,drive=disk,bus=ide.0,bootindex=1',
    '-netdev', "user,id=n,hostfwd=tcp:127.0.0.1:$Port-:22", '-device', 'e1000e,netdev=n')
Write-Host "QEMU ($Accel): $MemoryMiB MiB, $Cpus CPUs. SSH: ssh -p $Port root@127.0.0.1 (or Host qnx-qemu). Stop with Ctrl+C."
& $exe @qemuArgs
