# The memgov demonstration, start to finish, in one command:
#
#   powershell -ExecutionPolicy Bypass -File scripts\demo.ps1
#
# It needs Windows, the QNX SDP 8.0, QEMU, the Rust toolchain and a QNX image built in the image
# repository (README, "Quick start"). It does not need administrator rights, VirtualBox, physical
# hardware or any AI service credential: the AI advisor of the controller-failure drill is the
# built-in mock.
#
# Steps, each a separate check (a failed check stops the run with a nonzero exit code and the path
# of its log):
#    1 preflight      tools and the image are present
#    2 build          QNX programs (qcc), memgov-studio (cargo), host unit tests (when gcc is present)
#    3 qemu           a fresh QEMU guest on a private copy of the image (scripts\qemu-target.ps1)
#    4 ssh            the console prints the guest's SSH host key; ssh accepts only that key and logs in as root
#    5 qnx            the guest runs QNX 8.0.0
#    6 deploy         memgov, the workloads and the tests are installed in the guest
#    7 identity       memgov-identify on the guest classifies it as the requested profile (qemu), with evidence
#    8 app            memgov starts, answers memgovctl and publishes the same platform; the workloads are installed
#    9 tests          unit tests on the guest and on this PC, then scripts\test-memgov.ps1 (integration)
#   10 cockpit        the digital-cockpit A/B: the same workload observed only (dry-run), then enforced
#   11 drill          controller failures: AI advisor hang, solver hang, studio hang, memgov hang
#   12 restart        the guest is halted and started again on the same virtual disk; what was
#                     deployed, the SSH host key and memgov's readiness must survive
# Results: sessions\demo-<stamp>\ with demo-report.md (open this first), demo-report.json, one log per
# step, the recorded sessions (stream.ndjson, CSVs, workload logs) and the guest's console log.
#
# Options:
#   -Seconds 60          cockpit duration (both modes use exactly the same workload settings)
#   -MemoryMiB 2048      guest RAM; -Cpus 2
#   -ImageRepo <dir>     the image repository (default ..\qnx_amd_image or $env:MEMGOV_IMAGE_REPO)
#   -IdentityFile <key>  the private key matching the public key baked into the image
#   -SdkEnv <bat>        qnxsdp-env.bat when it is not in the default place (see build-qnx.ps1)
#   -NoBuild             use the binaries already in .build\qnx and host\memgov-studio\target
#   -SkipTests -SkipDrill -SkipRestart   leave out those steps (the report says so)
#   -KeepTarget          leave the guest running at the end (otherwise it is stopped and, after a
#                        successful run, its disk removed; a failed run keeps the disk for inspection)
#   -HostAddress <host> -TargetProfile bare-metal
#                        run the same checks on an existing target instead of starting QEMU (for
#                        example the physical laptop); the restart step then needs physical access and is skipped
#   -Open                open memgov studio's live view in the browser during the scenarios
param(
    [ValidateRange(20, 600)][int]$Seconds = 60,
    [ValidateRange(1024, 16384)][int]$MemoryMiB = 2048,
    [ValidateRange(1, 8)][int]$Cpus = 2,
    [string]$ImageRepo = '',
    [string]$IdentityFile = '',
    [string]$SdkEnv = '',
    [string]$HostAddress = '',
    [ValidateSet('qemu', 'bare-metal')][string]$TargetProfile = '',
    [switch]$NoBuild,
    [switch]$SkipTests,
    [switch]$SkipDrill,
    [switch]$SkipRestart,
    [switch]$KeepTarget,
    [switch]$Open
)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
# qemu-target.ps1 has its own parameters: dot-source it with the same values, so ours are kept
. (Join-Path $PSScriptRoot 'qemu-target.ps1') -MemoryMiB $MemoryMiB -Cpus $Cpus -IdentityFile $IdentityFile -ImageRepo $ImageRepo
if (-not $HostAddress) { Remove-Item Env:MEMGOV_SSH_CONFIG -ErrorAction SilentlyContinue }
. (Join-Path $PSScriptRoot 'vm-common.ps1')
$Studio = Join-Path $Root 'host\memgov-studio\target\release\memgov-studio.exe'
$Dir = '/data/home/root/memgov'
$UseQemu = -not $HostAddress
if (-not $TargetProfile) { $TargetProfile = if ($UseQemu) { 'qemu' } else { 'bare-metal' } }
if ($UseQemu -and $TargetProfile -ne 'qemu') { throw '-TargetProfile bare-metal needs -HostAddress (QEMU is always the qemu profile)' }
$Stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$RunDir = Join-Path $Root "sessions\demo-$Stamp"
New-Item -ItemType Directory -Force $RunDir | Out-Null
$env:MEMGOV_TARGET_PROFILE = $TargetProfile
$script:Target = $null
$script:Checks = New-Object System.Collections.ArrayList
$script:Facts = [ordered]@{}
$script:StepNo = 0
$T0 = Get-Date

class DemoFailure : System.Exception { DemoFailure([string]$m) : base($m) {} }

function Log-Path([string]$name) { return (Join-Path $RunDir ('{0:D2}-{1}.log' -f $script:StepNo, $name)) }

# Runs a block, writing every output line to the log and the console. Returns the exit code.
function Invoke-Logged([string]$Log, [scriptblock]$Block) {
    $w = New-Object System.IO.StreamWriter($Log, $true, (New-Object System.Text.UTF8Encoding($false)))
    try {
        $ErrorActionPreference = 'Continue'
        $global:LASTEXITCODE = 0
        & $Block 2>&1 | ForEach-Object { $l = "$_"; $w.WriteLine($l); $w.Flush(); Write-Host "   $l" }
        return $global:LASTEXITCODE
    } finally { $w.Dispose() }
}

function Write-LogLine([string]$Log, [string]$Text) { Add-Content -Encoding UTF8 -Path $Log -Value $Text }

function Add-Check([string]$Name, [string]$Status, [string]$Detail, [string]$Log, [double]$Seconds) {
    $c = [ordered]@{ step = $script:StepNo; name = $Name; status = $Status; detail = $Detail; log = $Log; seconds = [math]::Round($Seconds, 1) }
    [void]$script:Checks.Add($c)
    $color = switch ($Status) { 'pass' { 'Green' } 'skipped' { 'DarkYellow' } default { 'Red' } }
    Write-Host ("[{0,-7}] {1}: {2}" -f $Status.ToUpper(), $Name, $Detail) -ForegroundColor $color
}

# One step: its body returns the detail text, or throws (DemoFailure or any error) to fail the run.
function Step([string]$Name, [scriptblock]$Body) {
    $script:StepNo++
    $log = Log-Path $Name
    Write-Host "`n== $($script:StepNo). $Name" -ForegroundColor Cyan
    $t = Get-Date
    try {
        $detail = & $Body $log
        Add-Check $Name 'pass' ([string]($detail | Select-Object -Last 1)) $(if (Test-Path $log) { $log } else { '' }) ((Get-Date) - $t).TotalSeconds
    } catch {
        $msg = $_.Exception.Message
        Write-LogLine $log "FAILED: $msg"
        Add-Check $Name 'fail' $msg $log ((Get-Date) - $t).TotalSeconds
        throw [DemoFailure]::new("$Name failed: $msg (log: $log)")
    }
}

function Skip([string]$Name, [string]$Why) { $script:StepNo++; Add-Check $Name 'skipped' $Why '' 0 }

function Fail([string]$m) { throw [DemoFailure]::new($m) }

# Runs a command on the target as root (or qnxuser) through the run's ssh settings.
function Remote([string]$User, [string]$Command) {
    $ErrorActionPreference = 'Continue'
    $out = & ssh @script:Ssh "$User@$script:TargetHost" $Command 2>&1 | ForEach-Object { "$_" }
    return @{ code = $LASTEXITCODE; out = ($out -join "`n") }
}

function Run-Script([string]$Log, [string]$Script, [string[]]$ScriptArgs) {
    return (Invoke-Logged $Log { & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot $Script) @ScriptArgs })
}

function Read-Json([string]$path) { return (Get-Content -Raw -Encoding UTF8 $path | ConvertFrom-Json) }

# First stream record matching all the given fragments, as an object.
function Find-Record([string]$Stream, [string[]]$Fragments) {
    $lines = Get-Content -Encoding UTF8 $Stream
    foreach ($f in $Fragments) { $lines = @($lines | Where-Object { $_.Contains($f) }) }
    if ($lines.Count -eq 0) { return $null }
    return ($lines[0] | ConvertFrom-Json)
}

function First-SampleNs([string]$Stream) {
    $l = Get-Content -Encoding UTF8 $Stream | Where-Object { $_.Contains('"type":"sample"') } | Select-Object -First 1
    if (-not $l) { return [uint64]0 }
    return [uint64]($l | ConvertFrom-Json).t_ns
}

# Share of samples by who held control: the AI advisor, the HiGHS solver (both through memgov's
# lease), or memgov's own deterministic rules (no lease).
function Get-PolicyLayers([string]$Stream) {
    $n = @{ advisor = 0; solver = 0; rules = 0 }
    $total = 0
    foreach ($l in (Get-Content -Encoding UTF8 $Stream)) {
        if (-not $l.Contains('"type":"sample"')) { continue }
        $total++
        if ($l -match '"control":\{"lease":true,"holder":"[^"]*","mode":"(\w+)"') { if ($matches[1] -eq 'advisor') { $n.advisor++ } else { $n.solver++ } }
        else { $n.rules++ }
    }
    $pct = { param($k) if ($total) { [math]::Round(100.0 * $n[$k] / $total, 1) } else { 0 } }
    return [ordered]@{ samples = $total; advisor_pct = (& $pct 'advisor'); solver_pct = (& $pct 'solver'); rules_pct = (& $pct 'rules') }
}

function Mib($b) { if ($null -eq $b) { return '-' } ; return ('{0:N1} MiB' -f ([double]$b / 1MB)) }

$exitCode = 0
$failure = ''
try {
    Write-Host "memgov demo: profile $TargetProfile, results in $RunDir" -ForegroundColor Cyan
    $script:Facts.run_dir = $RunDir
    $script:Facts.started_local = $T0.ToString('s')
    $script:Facts.target_profile = $TargetProfile
    $script:Facts.git_commit = (& git -C $Root rev-parse HEAD 2>$null)
    $dirty = @(& git -C $Root status --porcelain 2>$null)
    $script:Facts.git_dirty = ($dirty.Count -gt 0)
    $script:Facts.git_dirty_files = $dirty.Count

    Step 'preflight' {
        param($log)
        $missing = @()
        foreach ($tool in @('ssh', 'scp', 'ssh-keygen', 'ssh-keyscan')) { if (-not (Get-Command $tool -ErrorAction SilentlyContinue)) { $missing += "$tool (Windows optional feature OpenSSH Client)" } }
        if (-not $NoBuild -and -not (Get-Command cargo -ErrorAction SilentlyContinue)) { $missing += 'cargo (Rust toolchain, https://rustup.rs)' }
        if ($NoBuild -and -not (Test-Path $Studio)) { $missing += "memgov-studio ($Studio; run without -NoBuild)" }
        if ($UseQemu) {
            $repo = Find-ImageRepo $ImageRepo
            $qdir = if ($env:QEMU_DIR) { $env:QEMU_DIR } else { 'C:\Program Files\qemu' }
            if (-not (Test-Path (Join-Path $qdir 'qemu-system-x86_64.exe'))) { $missing += "QEMU ($qdir\qemu-system-x86_64.exe; install it from https://qemu.org or set QEMU_DIR)" }
            $script:Facts.image_repo = $repo
            Write-LogLine $log "image repository: $repo"
        }
        if ($IdentityFile -and -not (Test-Path $IdentityFile)) { $missing += "the identity file $IdentityFile" }
        if ($missing) { Fail ("missing: " + ($missing -join '; ')) }
        "tools present$(if ($UseQemu) { ", image in $($script:Facts.image_repo)" })"
    }

    if (-not $NoBuild) {
        Step 'build' {
            param($log)
            $qa = @(); if ($SdkEnv) { $qa = @('-SdkEnv', $SdkEnv) }
            if ((Run-Script $log 'build-qnx.ps1' $qa) -ne 0) { Fail 'QNX build failed' }
            if (-not $env:LIBCLANG_PATH -and (Test-Path 'C:\Program Files\LLVM\bin\libclang.dll')) { $env:LIBCLANG_PATH = 'C:\Program Files\LLVM\bin' }
            Push-Location (Join-Path $Root 'host\memgov-studio')
            try { $code = Invoke-Logged $log { & cargo build --release } } finally { Pop-Location }
            if ($code -ne 0) { Fail 'memgov-studio build failed (cargo build --release)' }
            'QNX programs in .build\qnx, memgov-studio built'
        }
    } else { Skip 'build' '-NoBuild: using the existing binaries' }

    if ($UseQemu) {
        Step 'qemu' {
            param($log)
            $script:Target = Start-QemuTarget -Name "demo-$Stamp" -MemoryMiB $MemoryMiB -Cpus $Cpus -IdentityFile $IdentityFile -ImageRepo $ImageRepo
            Use-QemuTarget $script:Target
            $t = $script:Target
            $script:Facts.qemu_version = $t.qemu_version
            $script:Facts.qemu = [ordered]@{ exe = $t.qemu_exe; accel = 'tcg (software CPU emulation, EPYC model)'; machine = 'q35, OVMF (UEFI), SATA disk, e1000e'; memory_mib = $MemoryMiB; cpus = $Cpus; ssh_port = $t.port; state_dir = $t.dir }
            $script:Facts.image = [ordered]@{ path = $t.image.path; bytes = $t.image.bytes; sha256_recorded = $t.image.recorded }
            $h = (Get-FileHash -Algorithm SHA256 $t.image.path).Hash.ToLower()
            $script:Facts.image.sha256_measured = $h
            Write-LogLine $log ($t | ConvertTo-Json -Depth 4)
            if ($t.image.recorded -and $h -ne $t.image.recorded) { Fail "image digest $h differs from the one recorded in image.json ($($t.image.recorded))" }
            "$($t.qemu_version); $MemoryMiB MiB, $Cpus vCPUs, SSH on 127.0.0.1:$($t.port); image sha256 $($h.Substring(0, 12))..."
        }
        Step 'ssh' {
            param($log)
            $w = Wait-QemuTarget $script:Target
            $script:Facts.ssh = [ordered]@{ host_key = $w.fingerprint; console_s = $w.console_s; login_s = $w.ssh_s; config = $script:Target.ssh_config }
            Write-LogLine $log ($w | ConvertTo-Json)
            "host key $($w.fingerprint) seen on the console after $($w.console_s) s and pinned; root login after $($w.ssh_s) s"
        }
        $script:TargetHost = $script:Target.alias
    } else {
        Skip 'qemu' "existing target $HostAddress"
        $script:TargetHost = $HostAddress
        $env:MEMGOV_TARGET = $HostAddress
        Step 'ssh' {
            param($log)
            $r = Remote 'root' 'uname -a'
            Write-LogLine $log $r.out
            if ($r.code -ne 0) { Fail "no root SSH to $HostAddress ($($r.out))" }
            'root login works'
        }
    }
    . (Join-Path $PSScriptRoot 'vm-common.ps1')    # picks up MEMGOV_SSH_CONFIG for $script:Ssh

    Step 'qnx' {
        param($log)
        $r = Remote 'root' 'uname -s; uname -r; uname -n; uname -m; cat /proc/vm/stats | grep page_count'
        Write-LogLine $log $r.out
        $l = $r.out -split "`n"
        if ($r.code -ne 0 -or $l[0] -ne 'QNX') { Fail "not QNX: $($r.out)" }
        if ($l[1] -ne '8.0.0') { Fail "QNX $($l[1]), expected 8.0.0" }
        $script:Facts.qnx = [ordered]@{ system = $l[0]; release = $l[1]; node = $l[2]; machine = $l[3] }
        "QNX $($l[1]) $($l[3]) on node $($l[2])"
    }

    Step 'deploy' {
        param($log)
        if ((Run-Script $log 'deploy.ps1' @('-HostAddress', $script:TargetHost, '-NoBuild')) -ne 0) { Fail 'deploy failed' }
        'programs in /data/home/root/memgov, workloads in ~qnxuser/memgov-demo'
    }

    Step 'identity' {
        param($log)
        $r = Remote 'root' "$Dir/memgov-identify"
        $line = ($r.out -split "`n" | Where-Object { $_.StartsWith('{"probe"') } | Select-Object -First 1)
        if (-not $line) { Fail "memgov-identify gave no answer: $($r.out)" }
        $line | Set-Content -Encoding UTF8 (Join-Path $RunDir 'target-identity.json')
        Write-LogLine $log $line
        $p = $line | ConvertFrom-Json
        $script:Facts.detected = [ordered]@{ detected = $p.detected; reasons = @($p.reasons); indicators = @($p.indicators | ForEach-Object { "[$($_.source)] $($_.kind): $($_.text)" })
            cpu = $p.evidence.cpuid.brand; cpus = $p.evidence.syspage.cpus; ram_bytes = $p.evidence.context.ram_bytes; file = (Join-Path $RunDir 'target-identity.json') }
        if ($p.detected -ne $TargetProfile) { Fail "the target identifies as '$($p.detected)', the requested profile is '$TargetProfile': $($p.reasons -join '; ')" }
        "$($p.detected): $($p.reasons -join '; ')"
    }

    Step 'app' {
        param($log)
        $r = Remote 'root' "cd $Dir; slay -s TERM memgov-guard memgov >/dev/null 2>&1; sleep 1; (nohup ./memgov -c memgov-cockpit.conf -n > /tmp/memgov-demo-ready.log 2>&1 < /dev/null &); sleep 2; ./memgovctl status; slay -s TERM memgov >/dev/null 2>&1; sleep 1; cat /tmp/memgov-demo-ready.log"
        Write-LogLine $log $r.out
        $hello = ($r.out -split "`n" | Where-Object { $_.StartsWith('{"type":"hello"') } | Select-Object -First 1)
        if (-not $hello) { Fail "memgov did not answer memgovctl status: $($r.out)" }
        $h = $hello | ConvertFrom-Json
        if (-not $h.platform) { Fail 'memgov did not publish its platform' }
        if ($h.platform.detected -ne $TargetProfile) { Fail "memgov reports platform '$($h.platform.detected)'" }
        $script:Facts.guest_ram_bytes = [uint64]$h.total
        $w = Remote 'qnxuser' 'ls memgov-demo'
        Write-LogLine $log $w.out
        foreach ($need in @('cluster', 'nav-cache', 'media-indexer', 'ota-update', 'plugin-host', 'browser')) { if ($w.out -notmatch "(?m)^$need$") { Fail "workload $need is not installed" } }
        "memgov hello v$($h.version): $(Mib $h.total) RAM seen by QNX, platform $($h.platform.detected); workloads installed"
    }

    if (-not $SkipTests) {
        Step 'tests' {
            param($log)
            $counts = [ordered]@{}
            $r = Remote 'root' "cd $Dir; ./memgov_rules_test | tail -1; ./memgov_agent_test | tail -1"
            Write-LogLine $log $r.out
            if ($r.out -notmatch 'MEMGOV_RULES_TEST_PASS' -or $r.out -notmatch 'MEMGOV_AGENT_TEST_PASS') { Fail "unit tests on the target failed: $($r.out)" }
            $counts.target_unit = 'rules + agent suites pass on QNX'
            if (Get-Command gcc -ErrorAction SilentlyContinue) {
                if ((Run-Script $log 'build-host.ps1' @()) -ne 0) { Fail 'host unit tests failed (build-host.ps1)' }
                $counts.host_unit = 'rules, agent and platform suites pass on this PC'
            } else { $counts.host_unit = 'skipped: no MinGW-w64 gcc on PATH' }
            Push-Location (Join-Path $Root 'host\memgov-studio')
            try { $code = Invoke-Logged $log { & cargo test --release } } finally { Pop-Location }
            if ($code -ne 0) { Fail 'memgov-studio tests failed (cargo test --release)' }
            $studioTests = (Get-Content $log | Select-String 'test result: ok\. (\d+) passed' | ForEach-Object { [int]$_.Matches[0].Groups[1].Value } | Measure-Object -Sum).Sum
            $counts.studio = "$studioTests passed"
            $code = Run-Script $log 'test-memgov.ps1' @('-HostAddress', $script:TargetHost, '-NoBuild')
            $summary = Get-Content $log | Select-String '^\s*(\d+) passed, (\d+) failed' | Select-Object -Last 1
            if (-not $summary) { Fail 'test-memgov.ps1 printed no summary' }
            $p = [int]$summary.Matches[0].Groups[1].Value; $f = [int]$summary.Matches[0].Groups[2].Value
            $counts.integration = "$p passed, $f failed"
            $script:Facts.tests = $counts
            if ($f -ne 0 -or $code -ne 0) { Fail "integration tests: $p passed, $f failed" }
            # test-memgov.ps1 installs its own test files; deploy again so the scenarios start clean
            if ((Run-Script $log 'deploy.ps1' @('-HostAddress', $script:TargetHost, '-NoBuild')) -ne 0) { Fail 'redeploy after the tests failed' }
            "integration $p passed / $f failed; studio $studioTests passed; target and host unit suites pass"
        }
    } else { Skip 'tests' '-SkipTests' }

    Step 'cockpit' {
        param($log)
        $sa = @('battery', '--host', $script:TargetHost, '--only', 'cockpit', '--modes', 'baseline,managed', '--seconds', [string]$Seconds, '--sessions', $RunDir, '--target-profile', $TargetProfile)
        if ($Open) { $sa += '--open' }
        $code = Invoke-Logged $log { & $Studio @sa }
        $bdir = (Get-Content $log | Select-String 'battery results in (.+)$' | Select-Object -Last 1)
        if (-not $bdir) { Fail 'memgov-studio did not save battery results' }
        $bdir = $bdir.Matches[0].Groups[1].Value.Trim()
        $res = @(Read-Json (Join-Path $bdir 'battery.json') | ForEach-Object { $_ })
        $base = $res | Where-Object { $_.mode -eq 'baseline' } | Select-Object -First 1
        $man = $res | Where-Object { $_.mode -eq 'managed' } | Select-Object -First 1
        if (-not $base -or -not $man -or $base.error -or $man.error) { Fail "a cockpit run did not complete: $($res | ConvertTo-Json -Compress -Depth 6)" }
        # the same workload in both modes: compare the commands the scenario actually ran
        $wa = (Read-Json (Join-Path $base.session 'scenario.json')).workloads | ConvertTo-Json -Compress -Depth 6
        $wb = (Read-Json (Join-Path $man.session 'scenario.json')).workloads | ConvertTo-Json -Compress -Depth 6
        if ($wa -ne $wb) { Fail 'baseline and managed ran different workload settings' }
        $json = & $Studio report --json $base.session $man.session 2>$null
        $sums = @(($json -join "`n") | ConvertFrom-Json | ForEach-Object { $_ })
        $md = & $Studio report $base.session $man.session 2>$null
        ($md -join "`n") | Set-Content -Encoding UTF8 (Join-Path $RunDir 'cockpit-report.md')
        $cock = [ordered]@{ battery_dir = $bdir; baseline = $base.session; managed = $man.session; managed_pass = $man.pass; expectations = @($man.results)
            ram_scale = $man.ram_scale; workloads = ((Read-Json (Join-Path $man.session 'scenario.json')).workloads) }
        foreach ($pair in @(@('baseline', $sums[0], $base.session), @('managed', $sums[1], $man.session))) {
            $s = $pair[1]; $stream = Join-Path $pair[2] 'stream.ndjson'; $t0ns = First-SampleNs $stream
            $leak = Find-Record $stream @('"type":"decision"', '"name":"media-indexer"', '"action":"cap"')
            $leakDecision = if ($leak) { [ordered]@{ at_s = [math]::Round(([double]$leak.t_ns - $t0ns) / 1e9, 1); action = $leak.action; applied = $leak.applied; dry_run = $leak.dry_run; source = $leak.source; trigger = $leak.trigger; cap_bytes = $leak.new; reason = $leak.reason; latency_us = [math]::Round([double]$leak.latency_ns / 1000) } } else { $null }
            $cock[$pair[0] + '_metrics'] = [ordered]@{
                memgov = $s.memgov_mode; platform = $s.platform.detected; target_profile = $s.target_profile
                cluster_frame_buffers_requested = $s.cluster_frames; cluster_frames_lost_to_memory = $s.cluster_frames_lost_to_memory
                cluster_frames_late = $s.cluster_frames_late; cluster_on_time_percent = $s.cluster_on_time_percent
                min_free_bytes = $s.min_free_bytes; time_low_s = [math]::Round([double]$s.time_low_ns / 1e9, 1); time_critical_s = [math]::Round([double]$s.time_critical_ns / 1e9, 1)
                leak_peak_bytes = $s.peak_private_media_indexer; leaker_decision = $leakDecision
                decisions = $s.decisions; caps = $s.caps; policy_layers = (Get-PolicyLayers $stream)
                planning_engine = (Read-Json (Join-Path $pair[2] 'meta.json')).planning.engine
            }
        }
        $script:Facts.cockpit = $cock
        if ($code -ne 0 -or $man.pass -ne $true) {
            $bad = @($man.results | Where-Object { $_.pass -ne $true } | ForEach-Object { "$($_.metric) $($_.op) $($_.value): got $($_.actual)" })
            Fail "cockpit expectations failed: $($bad -join '; ')"
        }
        $m = $cock.managed_metrics; $b = $cock.baseline_metrics
        "frames lost to memory: observe-only $($b.cluster_frames_lost_to_memory), enforced $($m.cluster_frames_lost_to_memory); min free $(Mib $b.min_free_bytes) vs $(Mib $m.min_free_bytes)"
    }

    if (-not $SkipDrill) {
        Step 'drill' {
            param($log)
            $sa = @('battery', '--host', $script:TargetHost, '--only', 'fallback-drill', '--sessions', $RunDir, '--target-profile', $TargetProfile)
            if ($Open) { $sa += '--open' }
            $code = Invoke-Logged $log { & $Studio @sa }
            $bdir = (Get-Content $log | Select-String 'battery results in (.+)$' | Select-Object -Last 1)
            if (-not $bdir) { Fail 'memgov-studio did not save the drill results' }
            $res = @(Read-Json (Join-Path $bdir.Matches[0].Groups[1].Value.Trim() 'battery.json') | ForEach-Object { $_ })[0]
            if ($res.error) { Fail "the drill did not complete: $($res.error)" }
            $stream = Join-Path $res.session 'stream.ndjson'; $t0ns = First-SampleNs $stream
            $events = @()
            foreach ($l in (Get-Content -Encoding UTF8 $stream)) {
                $isCtl = $l.Contains('"type":"control"') -and ($l.Contains('"event":"fallback"') -or $l.Contains('"event":"recovered"'))
                $isMg = $l.Contains('"type":"event"') -and ($l.Contains('"kind":"fallback"') -or ($l.Contains('"kind":"start"') -and $l.Contains('restart_note')))
                $isFault = $l.Contains('"type":"scenario"') -and $l.Contains('"state":"fault"')
                if (-not ($isCtl -or $isMg -or $isFault)) { continue }
                $r = $l | ConvertFrom-Json
                $at = if ($r.t_ns) { [math]::Round(([double]$r.t_ns - $t0ns) / 1e9, 1) } else { $null }
                $what = if ($isCtl) { "control $($r.event): $($r.from) -> $($r.to) ($($r.reason))" } elseif ($isFault) { "fault injected: $($r.fault)" }
                        elseif ($r.kind -eq 'fallback') { "memgov lease fallback: $($r.reason)" } else { "memgov restarted by memgov-guard: $($r.restart_note)" }
                $events += [ordered]@{ at_s = $at; event = $what }
            }
            $script:Facts.drill = [ordered]@{ session = $res.session; pass = $res.pass; expectations = @($res.results); events = $events; policy_layers = (Get-PolicyLayers $stream) }
            if ($code -ne 0 -or $res.pass -ne $true) {
                $bad = @($res.results | Where-Object { $_.pass -ne $true } | ForEach-Object { "$($_.metric) $($_.op) $($_.value): got $($_.actual)" })
                Fail "drill expectations failed: $($bad -join '; ')"
            }
            $fb = @($events | Where-Object { $_.event -like 'control fallback*' }).Count
            "$fb controller fallbacks, recoveries and the memgov restart are in the event stream; the cluster lost no frame to memory"
        }
    } else { Skip 'drill' '-SkipDrill' }

    if ($UseQemu -and -not $SkipRestart) {
        Step 'restart' {
            param($log)
            $token = [guid]::NewGuid().ToString('N')
            $r = Remote 'root' "echo $token > $Dir/demo-persist.txt; sync; ls -l $Dir/memgov $Dir/memgov-identify | wc -l; df -P $Dir | tail -1"
            Write-LogLine $log "before: $($r.out)"
            if ($r.code -ne 0) { Fail "cannot write the persistence marker: $($r.out)" }
            $fp0 = $script:Facts.ssh.host_key
            $script:Target = Restart-QemuTarget $script:Target
            Use-QemuTarget $script:Target
            $w = Wait-QemuTarget $script:Target
            Write-LogLine $log ($w | ConvertTo-Json)
            if ($w.fingerprint -ne $fp0) { Fail "the guest came back with another SSH host key ($($w.fingerprint), was $fp0): /persist did not survive" }
            $r = Remote 'root' "cat $Dir/demo-persist.txt; $Dir/memgov-identify | head -c 200; echo"
            Write-LogLine $log "after: $($r.out)"
            if ($r.out -notmatch $token) { Fail 'the marker written before the restart is gone' }
            if ($r.out -notmatch '"detected":"qemu"') { Fail "memgov-identify after the restart: $($r.out)" }
            $r = Remote 'root' "cd $Dir; (nohup ./memgov -c memgov-cockpit.conf -n > /tmp/memgov-demo-ready.log 2>&1 < /dev/null &); sleep 2; ./memgovctl status; slay -s TERM memgov >/dev/null 2>&1; rm -f $Dir/demo-persist.txt"
            Write-LogLine $log $r.out
            if ($r.out -notmatch '"type":"hello"') { Fail 'memgov did not start after the restart' }
            $script:Facts.restart = [ordered]@{ same_disk = $script:Target.disk; host_key_kept = $true; marker_kept = $true; memgov_ready = $true; ssh_after_s = $w.ssh_s }
            "same disk, same host key, marker and deployed programs kept, memgov ready $($w.ssh_s) s after the new boot"
        }
    } else { Skip 'restart' $(if ($UseQemu) { '-SkipRestart' } else { 'needs a physical power cycle of the target' }) }
} catch {
    $exitCode = 1
    $failure = $_.Exception.Message
    if (-not ($_.Exception -is [DemoFailure])) { $failure = "unexpected error: $failure ($($_.InvocationInfo.PositionMessage))" }
    Write-Host "`nFAILED: $failure" -ForegroundColor Red
} finally {
    if ($script:Target) {
        if ($KeepTarget) { Write-Host "guest left running: scripts\qemu-target.ps1 stop -Name $($script:Target.name) -RemoveDisk" }
        else {
            $remove = ($exitCode -eq 0)
            Stop-QemuTarget $script:Target -Graceful -RemoveDisk:$remove
            Copy-Item $script:Target.serial_log (Join-Path $RunDir 'guest-console.log') -ErrorAction SilentlyContinue
            $script:Facts.guest = if ($remove) { "stopped; its private disk was removed" } else { "stopped; its disk is kept for inspection: $($script:Target.disk)" }
        }
    }
    $script:Facts.finished_local = (Get-Date).ToString('s')
    $script:Facts.minutes = [math]::Round(((Get-Date) - $T0).TotalMinutes, 1)
    $result = [ordered]@{ result = $(if ($exitCode -eq 0) { 'pass' } else { 'fail' }); failure = $failure; checks = $script:Checks; facts = $script:Facts }
    $result | ConvertTo-Json -Depth 12 | Set-Content -Encoding UTF8 (Join-Path $RunDir 'demo-report.json')
    & (Join-Path $PSScriptRoot 'demo-report.ps1') -RunDir $RunDir
    Write-Host "`nReport: $(Join-Path $RunDir 'demo-report.md')" -ForegroundColor Cyan
}
exit $exitCode
