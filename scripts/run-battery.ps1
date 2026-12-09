# Runs the preloaded scenario battery (scenarios/battery.json) on the QNX VM with the live view.
#   scripts\run-battery.ps1 [-HostAddress <ip>] [-Port 22] [-Only cockpit,slow-leak] [-Modes managed] [-NoBuild] [-NoDeploy] [-Open]
# -Port is the target's SSH port for memgov-studio (for example a QEMU guest behind a host port forward;
# deploy.ps1 then needs an ~/.ssh/config Host entry with that port, used as -HostAddress).
# Each scenario restarts memgov under memgov-guard, records a session in sessions\, injects its
# faults and checks its expectations. A summary table is printed and saved as sessions\<stamp>-battery\.
# A nonzero exit indicates a failed expectation, recording, or experiment output.
param([string]$HostAddress = '', [ValidateRange(1,65535)][int]$Port = 22, [string]$Only = '', [string]$Modes = '', [ValidateRange(1,100)][int]$Repeat = 1, [switch]$NoBuild, [switch]$NoDeploy, [switch]$Open)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'vm-common.ps1')
$HostAddress = Resolve-VmAddress $Root $HostAddress
$Studio = Join-Path $Root 'host\memgov-studio\target\release\memgov-studio.exe'

$busy = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -like 'qnx-menu-*' }
if ($busy) { throw "A QNX menu is open ($($busy.ProcessName -join ', ')); close it so the battery has the VM to itself." }
if (-not $NoDeploy) {
    $deployArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $PSScriptRoot 'deploy.ps1'), '-HostAddress', $HostAddress)
    if ($NoBuild) { $deployArgs += '-NoBuild' }
    & powershell @deployArgs
    if ($LASTEXITCODE -ne 0) { throw 'deploy failed' }
}
$studioArgs = @('battery', '--host', $HostAddress, '--port', [string]$Port, '--repeat', [string]$Repeat, '--sessions', (Join-Path $Root 'sessions'))
if ($Only) { $studioArgs += @('--only', $Only) }
if ($Modes) { $studioArgs += @('--modes', $Modes) }
if ($Open) { $studioArgs += '--open' }
$ErrorActionPreference = 'Continue'
& $Studio @studioArgs 2>&1 | ForEach-Object { "$_" }
exit $LASTEXITCODE
