# Build a QNX 8.0 aarch64 image for QEMU's Arm virtual machine with the SDP's mkqnximage.
#   image\qemu-aarch64\build.ps1 [-SdkEnv <qnxsdp-env.bat>] [-SoftwareCenter <qnxsoftwarecenter_clt.bat>] [-PublicKey <file.pub>]
# The SDP does not install two files this target needs. They come from two QNX packages that are
# installed "unmanaged" into pkgs\, so the SDP itself is not changed:
#   com.qnx.qnx800.target.qemuvirt             startup-qemu-virt
#   com.qnx.qnx800.target.driver.virtio.devb   devb-virtio
# Output (not committed, QNX license): vm\output\ifs.bin and vm\output\disk-qemu.
# root and qnxuser accept the key pair of -PublicKey (default ~\.ssh\id_ed25519.pub). Next: run.ps1 start.
param(
    [string]$SdkEnv = (Join-Path $env:USERPROFILE 'qnx800\qnxsdp-env.bat'),
    [string]$SoftwareCenter = 'C:\QNX\QNX Software Center\qnxsoftwarecenter_clt.bat',
    [string]$PublicKey = (Join-Path $env:USERPROFILE '.ssh\id_ed25519.pub')
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
foreach ($f in $SdkEnv, $PublicKey) { if (-not (Test-Path $f)) { throw "not found: $f" } }
$fwd = { param($p) $p -replace '\\', '/' }

$pkgs = Join-Path $here 'pkgs'
$needed = @('target\qnx\aarch64le\boot\sys\startup-qemu-virt', 'target\qnx\aarch64le\sbin\devb-virtio')
if ($needed | Where-Object { -not (Test-Path (Join-Path $pkgs $_)) }) {
    if (-not (Test-Path $SoftwareCenter)) { throw "QNX Software Center CLI not found: $SoftwareCenter (pass -SoftwareCenter)" }
    Write-Host '== Install startup-qemu-virt and devb-virtio into pkgs\ (unmanaged; the SDP is not changed)' -ForegroundColor Cyan
    New-Item -ItemType Directory -Force $pkgs | Out-Null
    & cmd /c "`"$SoftwareCenter`" -destination `"$pkgs`" -unmanaged -installPackage com.qnx.qnx800.target.qemuvirt,com.qnx.qnx800.target.driver.virtio.devb 2>&1" |
        Where-Object { $_ -match 'installed|rror' } | ForEach-Object { "  $_" }
    if ($needed | Where-Object { -not (Test-Path (Join-Path $pkgs $_)) }) { throw 'the two packages did not install into pkgs\' }
}

Write-Host '== mkqnximage --type=qemu --arch=aarch64le' -ForegroundColor Cyan
New-Item -ItemType Directory -Force (Join-Path $here 'vm'), (Join-Path $here 'logs') | Out-Null
$log = Join-Path $here 'logs\mkqnximage.log'
$qemuDir = Join-Path ${env:ProgramFiles} 'qemu'   # mkqnximage asks qemu-system-aarch64 for its version
$cmd = "set `"PATH=$qemuDir;%PATH%`" && call `"$SdkEnv`" >nul 2>&1 && bash `"$(& $fwd (Join-Path $here 'build.sh'))`" `"$(& $fwd $here)`" `"$(& $fwd $PublicKey)`""
& cmd /c "$cmd > `"$log`" 2>&1"
$code = $LASTEXITCODE
Get-Content $log | Select-Object -Last 4 | ForEach-Object { "  $_" }
$out = Join-Path $here 'vm\output'
if ($code -ne 0 -or -not (Test-Path (Join-Path $out 'ifs.bin')) -or -not (Test-Path (Join-Path $out 'disk-qemu'))) { throw "mkqnximage failed (exit $code); see $log" }
Get-Item (Join-Path $out 'ifs.bin'), (Join-Path $out 'disk-qemu') | ForEach-Object { '  {0,-10} {1,12:N0} bytes' -f $_.Name, $_.Length }
Write-Host 'Built. Next: image\qemu-aarch64\run.ps1 start'
