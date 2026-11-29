# One command for the memgov A/B demo on the QNX VM (the "cockpit" scenario of the battery).
#
#   scripts\demo.ps1 [-Scenario baseline|managed|both] [-Seconds 60] [-HostAddress <ip>] [-NoBuild] [-Open]
#
# baseline: memgov runs in dry-run (observes and logs what it would do, changes nothing).
# managed:  memgov enforces its policies; the studio plans with the MILP solver and holds the lease.
# Both run the same digital-cockpit workload (scenarios/battery.json, "cockpit"), each recorded as a
# session in sessions\:
#   t=0     cluster (critical, 60 fps), nav-cache (normal, 160 MiB spikes), media-indexer (leaks 20 MiB/s)
#   t=25 s  ota-update (background) asks for 600 MiB at once and holds it for 20 s
# At the end a comparison report of the two sessions is printed.
param(
    [ValidateSet('baseline', 'managed', 'both')][string]$Scenario = 'both',
    [int]$Seconds = 60,
    [string]$HostAddress = '',
    [switch]$NoBuild,
    [switch]$Open
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'vm-common.ps1')
$HostAddress = Resolve-VmAddress $Root $HostAddress
$Studio = Join-Path $Root 'host\memgov-studio\target\release\memgov-studio.exe'

$busy = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -like 'qnx-menu-*' }
if ($busy) { throw "A QNX menu is open ($($busy.ProcessName -join ', ')); close it so the demo has the VM to itself." }
$deployArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $PSScriptRoot 'deploy.ps1'), '-HostAddress', $HostAddress)
if ($NoBuild) { $deployArgs += '-NoBuild' }
& powershell @deployArgs
if ($LASTEXITCODE -ne 0) { throw 'deploy failed' }

$modes = switch ($Scenario) { 'baseline' { 'baseline' } 'managed' { 'managed' } default { 'baseline,managed' } }
$studioArgs = @('battery', '--host', $HostAddress, '--only', 'cockpit', '--modes', $modes, '--seconds', [string]$Seconds, '--sessions', (Join-Path $Root 'sessions'))
if ($Open) { $studioArgs += '--open' }
$ErrorActionPreference = 'Continue'
& $Studio @studioArgs 2>&1 | ForEach-Object { "$_" } | Tee-Object -Variable lines
$batteryExit = $LASTEXITCODE
$dirs = @($lines | Where-Object { $_ -match '^\s+-> \w+ \((.+)\)$' } | ForEach-Object { $matches[1] })
if ($dirs.Count -gt 0) {
    Write-Host "`n== Report" -ForegroundColor Cyan
    & $Studio report @dirs
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
exit $batteryExit
