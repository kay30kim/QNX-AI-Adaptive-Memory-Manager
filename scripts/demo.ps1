# One command for the whole memgov demo on the QNX VM.
#
#   scripts\demo.ps1 [-Scenario baseline|managed|both] [-Seconds 60] [-HostAddress <ip>] [-NoBuild] [-Open]
#
# baseline: memgov runs in dry-run (observes and logs what it would do, changes nothing).
# managed:  memgov enforces its policies and the studio optimizer is on.
# Each scenario runs the same digital-cockpit workload and is recorded as a session in sessions\:
#   t=0     cluster (critical, 60 fps), nav-cache (normal, 160 MiB spikes), media-indexer (leaks 20 MiB/s)
#   t=25 s  ota-update (background) asks for 600 MiB at once and holds it for 20 s
# At the end the workload logs are copied into the session and a comparison report is printed.
param(
    [ValidateSet('baseline', 'managed', 'both')][string]$Scenario = 'both',
    [int]$Seconds = 60,
    [string]$HostAddress = '',
    [switch]$NoBuild,
    [switch]$Open
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
$Studio = Join-Path $Root 'host\memgov-studio\target\release\memgov-studio.exe'
$Sessions = Join-Path $Root 'sessions'
$Ssh = @('-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', '-o', 'MACs=hmac-sha2-512', '-o', 'LogLevel=ERROR')
$RootDir = '/data/home/root/memgov'
$DemoDir = 'memgov-demo'   # in qnxuser's home

function Step([string]$text) { Write-Host "`n== $text" -ForegroundColor Cyan }
# Remote commands use single quotes only: Windows PowerShell 5.1 mangles embedded double quotes
# when it passes arguments to native programs.
function Invoke-Remote([string]$user, [string]$command) {
    $ErrorActionPreference = 'Continue'   # ssh writes to stderr; do not turn that into exceptions
    $out = & ssh @Ssh "$user@$HostAddress" $command 2>&1 | ForEach-Object { "$_" }
    if ($LASTEXITCODE -ne 0) { throw "ssh $user@$HostAddress failed ($LASTEXITCODE): $out" }
    return $out
}
function Copy-ToVm([string]$user, [string[]]$files, [string]$dest) {
    $ErrorActionPreference = 'Continue'
    & scp @Ssh @files "$user@${HostAddress}:$dest" 2>&1 | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "scp to $user@${HostAddress}:$dest failed" }
}

if (-not $HostAddress) {
    $config = Join-Path $Root 'qnx.local.json'
    if (Test-Path $config) { $HostAddress = [string](Get-Content -Raw $config | ConvertFrom-Json).Host }
    if (-not $HostAddress) {
        $check = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Root 'menu.ps1') -Check 2>$null | Select-Object -First 1
        if ($check -match 'IP: (\d+\.\d+\.\d+\.\d+)') { $HostAddress = $matches[1] }
    }
    if (-not $HostAddress) { throw 'Cannot find the VM address. Pass -HostAddress <ip>.' }
}

if (-not $NoBuild) {
    Step 'Build (qcc for QNX 8.0, cargo for the studio)'
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-qnx.ps1')
    if ($LASTEXITCODE -ne 0) { throw 'QNX build failed' }
    Push-Location (Join-Path $Root 'host\memgov-studio')
    $ErrorActionPreference = 'Continue'
    & cargo build --release 2>&1 | Where-Object { $_ -match 'error|warning: unused|Finished' } | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    Pop-Location
    if ($code -ne 0) { throw 'studio build failed' }
}

Step "Check the VM at $HostAddress"
$busy = Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.ProcessName -like 'qnx-menu-*' }
if ($busy) { throw "A QNX menu is open ($($busy.ProcessName -join ', ')); close it so the demo has the VM to itself." }
$running = Invoke-Remote 'root' "pidin -F '%N' | grep -cE '^(memgov|cluster|nav-cache|media-indexer|ota-update)`$' || true"
Write-Output "processes from earlier runs: $running"
Invoke-Remote 'root' 'for p in memgov cluster nav-cache media-indexer ota-update; do slay -s TERM $p >/dev/null 2>&1; done; sleep 1; grep pages_free /proc/vm/stats' | Write-Output

Step 'Deploy'
$qnx = Join-Path $Root '.build\qnx'
Invoke-Remote 'root' "mkdir -p $RootDir" | Out-Null
Copy-ToVm 'root' @((Join-Path $qnx 'memgov'), (Join-Path $qnx 'memgovctl'), (Join-Path $Root 'config\memgov-cockpit.conf')) "$RootDir/"
Invoke-Remote 'root' "chmod 755 $RootDir/memgov $RootDir/memgovctl" | Out-Null
Invoke-Remote 'qnxuser' "mkdir -p $DemoDir" | Out-Null
Copy-ToVm 'qnxuser' @((Join-Path $qnx 'cluster'), (Join-Path $qnx 'nav-cache'), (Join-Path $qnx 'mem-hog')) "$DemoDir/"
Invoke-Remote 'qnxuser' "cd $DemoDir && cp mem-hog media-indexer && cp mem-hog ota-update && chmod 755 cluster nav-cache mem-hog media-indexer ota-update" | Out-Null

function Run-Scenario([string]$name) {
    $ErrorActionPreference = 'Continue'   # native tools write progress to stderr; failures are checked explicitly
    $dry = $name -eq 'baseline'
    Step "Scenario '$name' ($Seconds s): memgov $(if ($dry) { 'dry-run (observe only)' } else { 'enforcing, optimizer on' })"
    $flag = if ($dry) { '-n' } else { '' }
    Invoke-Remote 'root' "cd $RootDir && (nohup ./memgov -c memgov-cockpit.conf $flag > /tmp/memgov-demo-memgov.log 2>&1 &); sleep 1; ./memgovctl status" | ForEach-Object { Write-Host $_ }
    $log = Join-Path $env:TEMP "memgov-studio-$name.log"
    $studioArgs = @('live', '--host', $HostAddress, '--record', $name, '--sessions', $Sessions, '--duration', [string]($Seconds + 8))
    if ($dry) { $studioArgs += '--dry-run' }
    if ($Open) { $studioArgs += '--open' }
    $studio = Start-Process -FilePath $Studio -ArgumentList $studioArgs -RedirectStandardOutput $log -RedirectStandardError "$log.err" -NoNewWindow -PassThru
    Start-Sleep -Seconds 3
    if ($studio.HasExited) {
        Invoke-Remote 'root' 'slay -s TERM memgov' | Out-Null
        throw "memgov-studio exited early: $(Get-Content "$log.err" -Raw)"
    }
    $ui = Get-Content $log | Where-Object { $_ -match 'UI at (\S+)' } | ForEach-Object { $matches[1] } | Select-Object -First 1
    $workload = "cd $DemoDir && " +
        "(nohup ./cluster --seconds $Seconds > /tmp/memgov-demo-cluster.log 2>&1 &); " +
        "(nohup ./nav-cache --seconds $Seconds > /tmp/memgov-demo-nav-cache.log 2>&1 &); " +
        "(nohup ./media-indexer --rate-mib 20 --seconds $Seconds > /tmp/memgov-demo-media-indexer.log 2>&1 &); " +
        "(nohup ./ota-update --start-s 25 --burst-mib 600 --hold-s 20 --seconds $Seconds > /tmp/memgov-demo-ota-update.log 2>&1 &); echo started"
    Invoke-Remote 'qnxuser' $workload | ForEach-Object { Write-Host $_ }
    Write-Host "UI: $ui  (recording; waiting $Seconds s)"
    $studio.WaitForExit(($Seconds + 30) * 1000) | Out-Null
    if (-not $studio.HasExited) { Stop-Process -Id $studio.Id -Force }
    # Stop everything this scenario started, then wait until the VM has its memory back.
    Invoke-Remote 'root' 'for p in cluster nav-cache media-indexer ota-update; do slay -s TERM $p >/dev/null 2>&1; done; sleep 1; slay -s TERM memgov; sleep 1; tail -2 /tmp/memgov-demo-memgov.log' | ForEach-Object { Write-Host $_ }
    Invoke-Remote 'root' 'i=0; while [ $i -lt 20 ] && pidin -F %N | grep -qE ''^(cluster|nav-cache|media-indexer|ota-update)$''; do sleep 1; i=$((i+1)); done; grep pages_free /proc/vm/stats' | ForEach-Object { Write-Host $_ }
    $dir = (Get-Content $log | Where-Object { $_ -match 'recording to (.+)$' } | ForEach-Object { $matches[1].Trim() } | Select-Object -First 1)
    if (-not $dir -or -not (Test-Path $dir)) { throw "the studio did not create a session (see $log and $log.err)" }
    foreach ($w in @('cluster', 'nav-cache', 'media-indexer', 'ota-update')) {
        & scp @Ssh "qnxuser@${HostAddress}:/tmp/memgov-demo-$w.log" (Join-Path $dir "$w.log") | Out-Null
    }
    & scp @Ssh "root@${HostAddress}:/tmp/memgov-demo-memgov.log" (Join-Path $dir 'memgov.log') | Out-Null
    Write-Host "session: $dir"
    return $dir
}

$dirs = @()
if ($Scenario -in @('baseline', 'both')) { $dirs += Run-Scenario 'baseline' }
if ($Scenario -eq 'both') { Start-Sleep -Seconds 3 }
if ($Scenario -in @('managed', 'both')) { $dirs += Run-Scenario 'managed' }

Step 'Report'
& $Studio report @dirs
