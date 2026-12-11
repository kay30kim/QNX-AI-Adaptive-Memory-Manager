# Minimum viable RAM: runs the ram-contract scenario at several guest RAM sizes and reports, per
# strategy, the smallest size at which every run met the service contract.
#   tools\experiments\ram-sweep.ps1 [-Capacities 1024,768,640,512] [-Repeat 2] [-Modes plain,static,adaptive]
#                         [-LowModes static,adaptive] [-LowBelow 640] [-Vm noname] [-HostAddress <ip>]
#                         [-Out sessions\ram-sweep] [-LeaveOff]
# For each size it powers the VirtualBox VM off (after a sync), sets its RAM, boots it headless,
# records what QNX reports (vm.json) and runs the battery with counterbalanced rounds into
# <Out>\<size>-mib (after touching most of the free RAM once: VirtualBox backs guest RAM lazily).
# Sizes below -LowBelow run only -LowModes (plain QNX is already known to fail
# there and could starve sshd). At the end the VM gets its original RAM back and is booted again
# (or left off with -LeaveOff), and memgov-studio capacity writes capacity.md / capacity.json.
# The binaries and configs must already be deployed (scripts\deploy.ps1): they live on the VM disk.
param(
    [int[]]$Capacities = @(1024, 768, 640, 512),
    [ValidateRange(1, 20)][int]$Repeat = 2,
    [string]$Modes = 'plain,static,adaptive',
    [string]$LowModes = 'static,adaptive',
    [int]$LowBelow = 640,
    [string]$Vm = 'noname',
    [string]$HostAddress = '192.168.56.101',
    [string]$Out = '',
    [switch]$LeaveOff
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$Studio = Join-Path $Root 'host\memgov-studio\target\release\memgov-studio.exe'
$VBox = Join-Path $env:ProgramFiles 'Oracle\VirtualBox\VBoxManage.exe'
if (-not $Out) { $Out = Join-Path $Root ('sessions\ram-sweep-' + (Get-Date -Format 'yyyyMMdd-HHmmss')) }
$Ssh = @('-n', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', '-o', 'MACs=hmac-sha2-512', '-o', 'LogLevel=ERROR')
New-Item -ItemType Directory -Force $Out | Out-Null

# VBoxManage writes progress to stderr; Windows PowerShell would turn that into a terminating error.
function VBox { $ErrorActionPreference = 'Continue'; & $VBox @args 2>&1 | ForEach-Object { "$_" } }
function VmInfo { VBox showvminfo $Vm --machinereadable }
function VmState { ((VmInfo) | Where-Object { $_ -match '^VMState=' }) -replace '^VMState="(.*)"$', '$1' }
function Remote([string]$command) {
    $ErrorActionPreference = 'Continue'
    $o = & ssh @Ssh "root@$HostAddress" $command 2>&1 | ForEach-Object { "$_" }
    return ($o -join "`n")
}
function Stop-Vm {
    if ((VmState) -eq 'poweroff') { return }
    Remote 'sync; sync' | Out-Null
    VBox controlvm $Vm poweroff | Out-Null
    for ($i = 0; $i -lt 60 -and (VmState) -ne 'poweroff'; $i++) { Start-Sleep -Seconds 1 }
    if ((VmState) -ne 'poweroff') { throw "VM $Vm did not power off" }
    Start-Sleep -Seconds 2
}
# A boot can hang at "Starting Networking" after a hard power-off (seen once): no ssh within about
# 90 s resets the VM, up to 3 times.
function Start-Vm {
    VBox startvm $Vm --type headless | Out-Null
    for ($attempt = 1; $attempt -le 3; $attempt++) {
        for ($i = 0; $i -lt 12; $i++) {
            if ((Remote 'echo up') -match 'up') { Start-Sleep -Seconds 10; return }
            Start-Sleep -Seconds 3
        }
        Write-Host "VM $Vm did not answer ssh; resetting (attempt $attempt)"
        VBox controlvm $Vm reset | Out-Null
    }
    throw "VM $Vm did not answer ssh after boot"
}

$original = [int](((VmInfo) | Where-Object { $_ -match '^memory=' }) -replace '^memory=', '')
$wasRunning = (VmState) -eq 'running'
Write-Host "VM $Vm has $original MiB; sweep $($Capacities -join ', ') MiB, $Repeat round(s) each, into $Out"
try {
    foreach ($cap in $Capacities) {
        Write-Host "`n== $cap MiB" -ForegroundColor Cyan
        Stop-Vm
        VBox modifyvm $Vm --memory $cap | Out-Null
        if ($LASTEXITCODE -ne 0) { throw "could not set $cap MiB" }
        Start-Vm
        $stats = Remote "grep -E 'page_count|pages_free' /proc/vm/stats"   # single quotes: PS 5.1 mangles double quotes for native commands
        $total = if ($stats -match 'page_count=(0x[0-9a-f]+)') { [Convert]::ToInt64($matches[1], 16) * 4096 } else { $null }
        $free = if ($stats -match 'pages_free=(0x[0-9a-f]+)') { [Convert]::ToInt64($matches[1], 16) * 4096 } else { $null }
        $dir = Join-Path $Out "$cap-mib"
        New-Item -ItemType Directory -Force $dir | Out-Null
        $runModes = if ($cap -lt $LowBelow) { $LowModes } else { $Modes }
        [ordered]@{ configured_mib = $cap; qnx_total_bytes = $total; qnx_free_bytes_at_boot = $free; modes = $runModes; repeat = $Repeat
                    git_commit = (& git -C $Root rev-parse HEAD); utc = (Get-Date).ToUniversalTime().ToString('s') + 'Z' } |
            ConvertTo-Json | Set-Content -Encoding ASCII (Join-Path $dir 'vm.json')
        Write-Host ("QNX reports {0:N1} MiB, {1:N1} MiB free at boot; modes {2}" -f ($total / 1MB), ($free / 1MB), $runModes)
        # VirtualBox backs guest RAM lazily: the first run after a boot touches pages the host has
        # not allocated yet and is several times slower (seen: a 192 MiB cache filled in 2.0 s
        # instead of 0.8 s, and the run failed its contract). Touch 85% of the free RAM once, as
        # qnxuser with the same program, before measuring.
        if ($free) {
            $mib = [int][Math]::Min(2000, ($free / 1MB) * 0.85)
            $ErrorActionPreference = 'Continue'
            $t = Measure-Command { & ssh @Ssh "qnxuser@$HostAddress" "cd memgov-demo; ./tile-service --policy greedy --phase-s 0 --cycles 1 --period-s 10 --lead-s 8 --busy-s 1 --rate 1 --per-req 1 --tiles $mib --miss-us 0 > /dev/null 2>&1" 2>&1 | Out-Null }
            $ErrorActionPreference = 'Stop'
            Write-Host ("touched {0} MiB of guest RAM once ({1:N1} s)" -f $mib, $t.TotalSeconds)
        }
        $ErrorActionPreference = 'Continue'
        & $Studio battery --host $HostAddress --only ram-contract --modes $runModes --repeat $Repeat --sessions $dir 2>&1 |
            ForEach-Object { "$_" } | Where-Object { $_ -match 'round|->|battery results' } | ForEach-Object { Write-Host $_ }
        $ErrorActionPreference = 'Stop'
    }
} finally {
    Write-Host "`n== restoring $original MiB" -ForegroundColor Cyan
    Stop-Vm
    VBox modifyvm $Vm --memory $original | Out-Null
    if (-not $LeaveOff -or $wasRunning) { Start-Vm }
}
$ErrorActionPreference = 'Continue'
& $Studio capacity $Out
exit $LASTEXITCODE
