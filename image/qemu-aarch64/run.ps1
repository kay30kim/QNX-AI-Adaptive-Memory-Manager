# Boot the aarch64 image built by build.ps1 in QEMU (TCG emulation of two Cortex-A57 cores), headless.
#   image\qemu-aarch64\run.ps1 start [-Port 22434] [-Cpus 2] [-Memory 2G] [-Machine virt-5.2]
#   image\qemu-aarch64\run.ps1 stop      stops only the QEMU this script started (pid in logs\qemu.pid)
# The serial console goes to logs\serial.log. start writes ssh_config, with the host alias memgov-arm,
# for ssh -F and for memgov's scripts ($env:MEMGOV_SSH_CONFIG); test.ps1 uses it.
# The machine follows mkqnximage's own aarch64 runner: cortex-a57, and the virtio-mmio disk created
# before the network card, so devb-virtio finds it at 0xa003e00. Two differences: QEMU user networking
# with SSH forwarded to 127.0.0.1 (mkqnximage uses a Linux bridge), and virt-5.2 instead of virt-4.2,
# which QEMU 11 no longer offers.
param([ValidateSet('start', 'stop')][string]$Action = 'start', [int]$Port = 22434, [int]$Cpus = 2, [string]$Memory = '2G', [string]$Machine = 'virt-5.2')
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$logs = Join-Path $here 'logs'
$out = Join-Path $here 'vm\output'
$pidFile = Join-Path $logs 'qemu.pid'
New-Item -ItemType Directory -Force $logs | Out-Null

function Get-OwnQemu {
    if (-not (Test-Path $pidFile)) { return $null }
    $p = Get-Process -Id ([int](Get-Content $pidFile -Raw).Trim()) -ErrorAction SilentlyContinue
    if ($p -and $p.ProcessName -eq 'qemu-system-aarch64') { return $p }
    return $null
}

if ($Action -eq 'stop') {
    $p = Get-OwnQemu
    if ($p) { Stop-Process -Id $p.Id; Write-Host "stopped QEMU pid $($p.Id)" } else { Write-Host 'no QEMU from this folder is running' }
    Remove-Item -Force $pidFile -ErrorAction SilentlyContinue
    return
}

if (Get-OwnQemu) { throw "QEMU from this folder is already running (pid $((Get-OwnQemu).Id)); run.ps1 stop first" }
foreach ($f in 'ifs.bin', 'disk-qemu') { if (-not (Test-Path (Join-Path $out $f))) { throw "vm\output\$f missing: run build.cmd first" } }
$qemu = Join-Path ${env:ProgramFiles} 'qemu\qemu-system-aarch64.exe'
if (-not (Test-Path $qemu)) { throw "QEMU not found at $qemu" }
$listener = Get-NetTCPConnection -LocalPort $Port -State Listen -ErrorAction SilentlyContinue
if ($listener) { throw "port $Port is in use" }

$fwd = { param($p) $p -replace '\\', '/' }
@(
    'Host memgov-arm',
    '  HostName 127.0.0.1',
    "  Port $Port",
    '  User root',
    '  HostKeyAlias memgov-arm',
    "  UserKnownHostsFile `"$(& $fwd (Join-Path $here 'known_hosts'))`"",
    '  StrictHostKeyChecking accept-new',
    '  ConnectTimeout 10',
    '  ServerAliveInterval 15'
) | Set-Content -Encoding ascii (Join-Path $here 'ssh_config')
Remove-Item -Force (Join-Path $here 'known_hosts') -ErrorAction SilentlyContinue   # new image, new host key

$serial = Join-Path $logs 'serial.log'
Remove-Item -Force $serial -ErrorAction SilentlyContinue
$qargs = @(
    '-machine', $Machine, '-cpu', 'cortex-a57', '-smp', "$Cpus", '-m', $Memory,
    '-drive', "file=$(& $fwd (Join-Path $out 'disk-qemu')),if=none,id=drv0,format=raw", '-device', 'virtio-blk-device,drive=drv0',
    '-netdev', "user,id=net0,hostfwd=tcp:127.0.0.1:$Port-:22", '-device', 'virtio-net-device,netdev=net0',
    '-object', 'rng-builtin,id=rng0', '-device', 'virtio-rng-device,rng=rng0',
    '-kernel', (& $fwd (Join-Path $out 'ifs.bin')),
    '-display', 'none', '-monitor', 'none', '-serial', "file:$(& $fwd $serial)",
    '-pidfile', (& $fwd $pidFile)
)
$err = Join-Path $logs 'qemu.err'
$p = Start-Process -FilePath $qemu -ArgumentList $qargs -WindowStyle Hidden -PassThru -RedirectStandardError $err
Start-Sleep -Milliseconds 1500
if ($p.HasExited) { throw "QEMU exited at once (code $($p.ExitCode)): $((Get-Content $err -Raw -ErrorAction SilentlyContinue))" }
Write-Host "QEMU pid $($p.Id): $Cpus vCPU, $Memory, SSH on 127.0.0.1:$Port; console in logs\serial.log"
Write-Host "  ssh -F `"$(Join-Path $here 'ssh_config')`" memgov-arm"
