# Learned-rules and distributed-control experiments on a QNX target (bare metal or VM).
#   tools\experiments\run-learning.ps1 -Mode <mode> [-HostAddress qnx-amd.local] [-Iterations 8] [-Kb <name>] [-CutAfter 4]
# Modes (docs/experiments.md):
#   plain   memgov alone, no learned rules (the baseline)
#   rules   memgov alone with the learned ruleset of an earlier run (-Kb): autonomous, offline
#   A       memgov + memgov-agent + memgov-supervisor, all on the target, no network, no AI
#   C       memgov + memgov-agent on the target, memgov-supervisor on this PC over SSH, no AI
#   B       like C with ai.provider=openai (needs OPENAI_API_KEY in this PC's environment)
#   D       like C, but after -CutAfter iterations the PC side is killed: the target goes on alone
#   E, F    link failures without a workload, -Repeat times: E kills the target-side link process,
#           F stops it (SIGSTOP, a stalled link); measures how fast memgov falls back
# Every run gets its own knowledge base on the target (kb-<run>) unless -Kb names an earlier one.
# Results: measurements\learning\<run>\ (memgov stream, scenario output, supervisor log, report).
param(
    [ValidateSet('plain', 'rules', 'A', 'B', 'C', 'D', 'E', 'F')][string]$Mode = 'A',
    [string]$HostAddress = 'qnx-amd.local',
    [ValidateRange(1, 200)][int]$Iterations = 8,
    [string]$Kb = '',
    [int]$CutAfter = 4,
    [ValidateRange(1, 50)][int]$Repeat = 5,
    [int]$Tiles = 384,
    [int]$BurstMiB = 1024,
    [int]$Gap = 20,
    [double]$FreePct = 36,
    [string]$Label = '',
    [string]$SupervisorArgs = ''
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
$Dir = '/data/home/root/memgov'
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$run = "learn-$stamp-$Mode"
if ($Label) { $run += "-$Label" }
$kbName = if ($Kb) { $Kb } else { $run }
$kbDir = "$Dir/kb-$kbName"
$tDir = "$Dir/runs/$run"
$Out = Join-Path $Root "measurements\learning\$run"
New-Item -ItemType Directory -Force $Out | Out-Null
$Supervisor = Join-Path $Root '.build\host\memgov-supervisor.exe'
$Report = Join-Path $Root '.build\host\memgov-learn-report.exe'
$SshOpts = @('-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5')
# a QEMU guest started by scripts\target.ps1 is reached through its own ssh config
$SshF = ''
if ($env:MEMGOV_SSH_CONFIG) {
    $SshOpts = @('-F', $env:MEMGOV_SSH_CONFIG) + $SshOpts
    if ($env:MEMGOV_SSH_CONFIG -match '\s') { throw 'MEMGOV_SSH_CONFIG must not contain spaces here (the supervisor runs the link command line)' }
    $SshF = "-F $($env:MEMGOV_SSH_CONFIG -replace '\\', '/') "
}

function Invoke-Target([string]$User, [string]$Script) {
    # Scripts go to the target's shell on stdin: no quoting through Windows PowerShell, LF only.
    # (Windows PowerShell appends CRLF to piped text: the final "exit" keeps sh from running a "\r" line)
    $text = ($Script -replace "`r", '') + "`nexit`n"
    $ErrorActionPreference = 'Continue'
    $o = $text | & ssh @SshOpts "$User@$HostAddress" 'sh -s' 2>&1 | ForEach-Object { "$_" }
    $ErrorActionPreference = 'Stop'
    return $o
}

function Note([string]$m) { $line = "[$(Get-Date -Format 'HH:mm:ss')] $m"; Write-Host $line; Add-Content -Path (Join-Path $Out 'harness.log') -Value $line }

$meta = [ordered]@{ run = $run; mode = $Mode; host = $HostAddress; iterations = $Iterations; kb = $kbName; cut_after = $CutAfter; repeat = $Repeat;
    tiles = $Tiles; burst_mib = $BurstMiB; gap_s = $Gap; free_pct = $FreePct; started = (Get-Date).ToString('s') }

# ---- prepare the target: nothing of ours left running, fresh run directory
Note "run $run on $HostAddress (mode $Mode, knowledge base kb-$kbName)"
$prep = @"
cd $Dir || exit 1
for p in memgov-supervisor memgov-agent memgovctl memgov-guard memgov map-updater map-tiles media-thumbs hmi-app; do slay -s TERM `$p >/dev/null 2>&1; done
sleep 1
mkdir -p $kbDir $tDir
rm -f /dev/shmem/memgov.state
grep -E '^(page_count|pages_free)=' /proc/vm/stats
"@
$vm = Invoke-Target 'root' $prep
$pageCount = 0; $pagesFree = 0
foreach ($l in $vm) {
    if ($l -match '^page_count=(0x[0-9a-fA-F]+|\d+)') { $pageCount = [Convert]::ToInt64($Matches[1], $(if ($Matches[1] -like '0x*') { 16 } else { 10 })) }
    if ($l -match '^pages_free=(0x[0-9a-fA-F]+|\d+)') { $pagesFree = [Convert]::ToInt64($Matches[1], $(if ($Matches[1] -like '0x*') { 16 } else { 10 })) }
}
if (-not $pageCount) { throw "could not read /proc/vm/stats on the target: $vm" }
$totalMiB = [math]::Floor($pageCount * 4096 / 1MB)
$freeMiB = [math]::Floor($pagesFree * 4096 / 1MB)
# hmi-app fills RAM so that, with both donors' caches, free RAM sits at FreePct% before the burst.
$fill = [int][math]::Max(256, $freeMiB - $totalMiB * $FreePct / 100 - 2 * $Tiles)
$meta.total_mib = $totalMiB; $meta.free_mib_at_start = $freeMiB; $meta.fill_mib = $fill
Note "RAM $totalMiB MiB, free $freeMiB MiB; hmi-app fill $fill MiB, donors 2 x $Tiles MiB, burst $BurstMiB MiB"

# ---- memgov, its stream, and (for every mode but plain/rules) the agent
$agent = if ($Mode -in @('plain', 'rules')) { '' } else { "(nohup ./memgov-agent -k $kbDir -v > $tDir/agent.log 2>&1 < /dev/null &)" }
$start = @"
cd $Dir || exit 1
(nohup ./memgov -c memgov-learned.conf -r $kbDir/ruleset.mgr > $tDir/memgov.log 2>&1 < /dev/null &)
sleep 1
(nohup ./memgovctl stream 0 > $tDir/stream.ndjson 2> $tDir/stream.err < /dev/null &)
$agent
sleep 1
./memgovctl status | head -3
"@
Invoke-Target 'root' $start | ForEach-Object { Note "  $_" }

# ---- the supervisor, where the mode puts it
$hostSup = $null
$stopFile = Join-Path $Out 'stop'
$perIt = 10 + 18 + $Gap + 3
$runS = 60 + $Iterations * $perIt + 120
$link = "ssh $SshF-T -o BatchMode=yes -o ConnectTimeout=5 -o ServerAliveInterval=1 -o ServerAliveCountMax=3 root@$HostAddress $Dir/memgov-agent --link"
function Start-HostSupervisor([string]$extra) {
    if (-not (Test-Path $Supervisor)) { throw "build the host programs first: scripts\build-host.ps1" }
    $kbHost = Join-Path $Out 'sup-kb'
    $logHost = Join-Path $Out 'supervisor.ndjson'
    $argList = @('"name=sup-pc"', "`"link=$link`"", "`"kb_dir=$kbHost`"", "`"log=$logHost`"", "run_s=$runS", "`"stop_file=$stopFile`"", '"plan.donors=m*-t*"')
    if ($extra) { $argList += ($extra -split ' ' | Where-Object { $_ } | ForEach-Object { "`"$_`"" }) }
    if ($SupervisorArgs) { $argList += ($SupervisorArgs -split ' ' | Where-Object { $_ } | ForEach-Object { "`"$_`"" }) }
    return Start-Process -FilePath $Supervisor -ArgumentList $argList -NoNewWindow -PassThru `
        -RedirectStandardOutput (Join-Path $Out 'summary.json') -RedirectStandardError (Join-Path $Out 'supervisor.err')
}
function Stop-HostSupervisor($p, [switch]$Kill) {
    if (-not $p -or $p.HasExited) { return }
    if ($Kill) {
        # the PC side is lost: the supervisor and its ssh link die without a goodbye
        Get-CimInstance Win32_Process -Filter "ParentProcessId=$($p.Id)" | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue
        return
    }
    New-Item -ItemType File -Force $stopFile | Out-Null
    if (-not $p.WaitForExit(15000)) { Stop-HostSupervisor $p -Kill }
}

if ($Mode -eq 'A') {
    $extra = $SupervisorArgs
    Invoke-Target 'root' "cd $Dir; (nohup ./memgov-supervisor name=sup-target kb_dir=$kbDir/sup 'link=$Dir/memgov-agent --link' log=$tDir/supervisor.ndjson run_s=$runS stop_file=$tDir/stop 'plan.donors=m*-t*' $extra > $tDir/summary.json 2> $tDir/supervisor.err < /dev/null &); sleep 2; tail -3 $tDir/supervisor.ndjson" | ForEach-Object { Note "  $_" }
} elseif ($Mode -in @('B', 'C', 'D', 'E', 'F')) {
    $extra = if ($Mode -eq 'B') { 'ai.provider=openai' } else { '' }
    $hostSup = Start-HostSupervisor $extra
    Start-Sleep -Seconds 4
    Note "supervisor on this PC: pid $($hostSup.Id)"
}

$scenarioLog = Join-Path $Out 'scenario.log'
function Invoke-Scenario([int]$n, [int]$first) {
    Note "scenario: iterations $first..$($first + $n - 1)"
    $o = Invoke-Target 'qnxuser' "sh memgov-demo/burst-scenario.sh $n $fill $Tiles $BurstMiB $Gap $first"
    $o | Add-Content -Path $scenarioLog
    $o | Where-Object { $_ -like '@@R*' } | ForEach-Object { Note "  $_" }
}

$signals = Join-Path $Out 'signals.ndjson'
if ($Mode -in @('E', 'F')) {
    $sig = if ($Mode -eq 'E') { 9 } else { 23 }
    $kind = if ($Mode -eq 'E') { 'kill' } else { 'stall' }
    for ($r = 1; $r -le $Repeat; $r++) {
        # wait for the PC supervisor to hold the lease again, then break its link on the target side
        $ok = $false
        for ($w = 0; $w -lt 40 -and -not $ok; $w++) {
            $st = Invoke-Target 'root' "cd $Dir; ./memgovctl status | grep -i lease | head -2"
            if (($st -join ' ') -match 'sup-pc') { $ok = $true } else { Start-Sleep -Milliseconds 500 }
        }
        if (-not $ok) { Note "repeat ${r}: the supervisor did not get the lease back within 20 s"; continue }
        Start-Sleep -Seconds 2
        $o = Invoke-Target 'root' @"
cd $Dir
pid=`$(pidin -F '%a %A' | awk '/memgov-agent --link/ {print `$1}' | head -1)
test -n "`$pid" || { echo nolink; exit 1; }
./memgov-agent --signal `$pid $sig
"@
        $line = ($o | Where-Object { $_ -like '{*' } | Select-Object -First 1)
        if (-not $line) { Note "repeat ${r}: no link process found ($o)"; continue }
        $line = $line.TrimEnd('}') + ",`"kind`":`"$kind`",`"repeat`":$r}"
        Add-Content -Path $signals -Value $line
        Note "repeat ${r}: $kind $line"
        Start-Sleep -Seconds 10
        if ($Mode -eq 'F') {
            # resume the stalled link: its ssh session is gone, so it sees end of input and exits;
            # its stale lease token is refused by memgov (fencing)
            Invoke-Target 'root' "cd $Dir; for p in `$(pidin -F '%a %A' | awk '/memgov-agent --link/ {print `$1}'); do kill -CONT `$p; done" | Out-Null
            Start-Sleep -Seconds 3
        }
    }
} elseif ($Mode -eq 'D') {
    Invoke-Scenario $CutAfter 1
    Note "cut: the PC side (supervisor and its ssh link) is killed now"
    Stop-HostSupervisor $hostSup -Kill
    Add-Content -Path $signals -Value ('{"t_ns":0,"kind":"pc_lost"}')
    Start-Sleep -Seconds 5
    Invoke-Scenario ($Iterations - $CutAfter) ($CutAfter + 1)
} else {
    Invoke-Scenario $Iterations 1
}

# ---- stop everything, collect
if ($hostSup) { Stop-HostSupervisor $hostSup }
$stop = @"
cd $Dir
for p in memgov memgov-agent memgov-supervisor memgovctl; do pidin -P `$p times 2>/dev/null | tail -n +2; done > $tDir/cpu.txt
touch $tDir/stop
sleep 3
for p in memgov-supervisor memgov-agent; do slay -s TERM `$p >/dev/null 2>&1; done
sleep 2
slay -s TERM memgovctl >/dev/null 2>&1
slay -s TERM memgov >/dev/null 2>&1
sleep 1
cp -r $kbDir $tDir/kb
ls $tDir
"@
Invoke-Target 'root' $stop | Out-Null
$ErrorActionPreference = 'Continue'
& scp -q -r @SshOpts "root@${HostAddress}:$tDir/*" "$Out\" 2>&1 | ForEach-Object { Note "scp: $_" }
$ErrorActionPreference = 'Stop'
$meta.finished = (Get-Date).ToString('s')
$meta | ConvertTo-Json | Set-Content -Encoding ASCII (Join-Path $Out 'meta.json')
if (Test-Path $Report) {
    & $Report $Out | Out-Null
    if (Test-Path (Join-Path $Out 'report.md')) { Get-Content (Join-Path $Out 'report.md') | ForEach-Object { Write-Host $_ } }
}
Note "results in $Out"
