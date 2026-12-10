# Run memgov's checks on the running Arm guest (run.ps1 start): build the target programs for
# aarch64le, deploy them, run the 48 integration checks, then (unless -SkipBattery) the demo's
# cockpit A/B and controller-failure drill with memgov studio.
#   image\qemu-aarch64\test.ps1 [-Seconds 60] [-SkipBattery]
# Writes logs\test-<stamp>.log and the studio sessions under logs\sessions-<stamp>\. Needs the studio
# built (cargo build --release in host\memgov-studio, or scripts\demo.ps1 once).
param([int]$Seconds = 60, [switch]$SkipBattery)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$repo = Split-Path (Split-Path $here -Parent) -Parent
$scripts = Join-Path $repo 'scripts'
$studio = Join-Path $repo 'host\memgov-studio\target\release\memgov-studio.exe'
$env:MEMGOV_TARGET = 'memgov-arm'
$env:MEMGOV_SSH_CONFIG = Join-Path $here 'ssh_config'
$env:MEMGOV_TARGET_PROFILE = 'qemu'
if (-not (Test-Path $env:MEMGOV_SSH_CONFIG)) { throw 'no ssh_config: start the guest with run.ps1 start' }
if (-not $SkipBattery -and -not (Test-Path $studio)) { throw "memgov studio not built: $studio" }

$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$log = Join-Path $here "logs\test-$stamp.log"
$sessions = Join-Path $here "logs\sessions-$stamp"
function Out-Log { process { "$_"; Add-Content -Encoding UTF8 -Path $log -Value "$_" } }   # Tee-Object writes UTF-16 in PS 5.1
$results = [ordered]@{}
function Step([string]$name, [scriptblock]$body) {
    $ErrorActionPreference = 'Continue'   # stderr from native programs is output here, not an error
    "== $name" | Out-Log
    & $body 2>&1 | Out-Log
    $results[$name] = $LASTEXITCODE
    "== $name exit=$LASTEXITCODE" | Out-Log
}
function Run-Script([string]$file, [string[]]$a) { & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $scripts $file) @a }

"target: $(& ssh -F $env:MEMGOV_SSH_CONFIG -o BatchMode=yes -o LogLevel=ERROR root@memgov-arm 'uname -a' 2>&1)" | Out-Log
Step 'build aarch64le' { Run-Script 'build-qnx.ps1' @('-Arch', 'aarch64le') | Select-Object -Last 1 }
Step 'deploy' { Run-Script 'deploy.ps1' @('-NoBuild', '-Arch', 'aarch64le') }
Step 'integration tests' { Run-Script 'test-memgov.ps1' @('-NoBuild', '-Arch', 'aarch64le') }
if (-not $SkipBattery) {
    New-Item -ItemType Directory -Force $sessions | Out-Null
    Step 'cockpit A/B' { & $studio battery --host memgov-arm --only cockpit --modes baseline,managed --seconds $Seconds --sessions $sessions --target-profile qemu }
    Step 'controller-failure drill' { & $studio battery --host memgov-arm --only fallback-drill --sessions $sessions --target-profile qemu }
    $base = Get-ChildItem $sessions -Directory -Filter '*-cockpit-baseline' | Select-Object -Last 1
    $man = Get-ChildItem $sessions -Directory -Filter '*-cockpit-managed' | Select-Object -Last 1
    if ($base -and $man) {
        & $studio report $base.FullName $man.FullName 2>$null | Set-Content -Encoding UTF8 (Join-Path $sessions 'cockpit-report.md')
        "cockpit report: $(Join-Path $sessions 'cockpit-report.md')" | Out-Log
    }
}
'' | Out-Log
$results.GetEnumerator() | ForEach-Object { '{0,-26} {1}' -f $_.Key, $(if ($_.Value -eq 0) { 'ok' } else { "FAILED (exit $($_.Value))" }) } | Out-Log
"log: $log" | Out-Log
if ($results.Values | Where-Object { $_ -ne 0 }) { exit 1 }
