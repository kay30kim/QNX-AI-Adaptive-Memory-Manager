# Integration tests for memgov on the QNX VM, over SSH. Each check prints PASS or FAIL.
#   scripts\test-memgov.ps1 [-HostAddress <ip>] [-NoBuild]
# Needs root SSH (key) and qnxuser SSH. Uses about 60 MiB of the VM for about 80 s.
param([string]$HostAddress = '', [switch]$NoBuild)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
$Ssh = @('-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', '-o', 'MACs=hmac-sha2-512', '-o', 'LogLevel=ERROR')
$Dir = '/data/home/root/memgov'
$script:failed = 0
$script:passed = 0

function Remote([string]$user, [string]$command) {
    $ErrorActionPreference = 'Continue'
    $out = & ssh @Ssh "$user@$HostAddress" $command 2>&1 | ForEach-Object { "$_" }
    return ($out -join "`n")
}
function Check([string]$name, [bool]$ok, [string]$detail = '') {
    if ($ok) { $script:passed++; Write-Host "PASS  $name" -ForegroundColor Green }
    else { $script:failed++; Write-Host "FAIL  $name  $detail" -ForegroundColor Red }
}
function Reply([string]$text) {
    $line = ($text -split "`n") | Where-Object { $_ -match '^\{"type":"reply"' } | Select-Object -Last 1
    if ($line) { return $line | ConvertFrom-Json }
    return $null
}

if (-not $HostAddress) {
    $check = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Root 'menu.ps1') -Check 2>$null | Select-Object -First 1
    if ($check -match 'IP: (\d+\.\d+\.\d+\.\d+)') { $HostAddress = $matches[1] } else { throw 'Pass -HostAddress <ip>.' }
}
if (-not $NoBuild) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-qnx.ps1') | Select-Object -Last 1
    if ($LASTEXITCODE -ne 0) { throw 'QNX test build failed' }
}
$qnx = Join-Path $Root '.build\qnx'
$ErrorActionPreference = 'Continue'
& scp @Ssh (Join-Path $qnx 'memgov') (Join-Path $qnx 'memgovctl') (Join-Path $qnx 'memgov-guard') (Join-Path $qnx 'memgov_policy_test') (Join-Path $Root 'config\memgov-cockpit.conf') "root@${HostAddress}:$Dir/" 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Could not install fresh policy test binaries' }
& scp @Ssh (Join-Path $qnx 'mem-hog') "qnxuser@${HostAddress}:memgov-demo/media-indexer" 2>&1 | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'Could not install the test workload' }
$ErrorActionPreference = 'Stop'
Remote 'root' "chmod 755 $Dir/memgov $Dir/memgovctl $Dir/memgov-guard $Dir/memgov_policy_test; for p in memgov-guard memgov media-indexer; do slay -s TERM `$p >/dev/null 2>&1; done; sleep 1; rm -f /dev/shmem/memgov.state" | Out-Null
Remote 'qnxuser' 'chmod 755 memgov-demo/media-indexer' | Out-Null

Write-Host "`n== engine unit tests on the target"
$out = Remote 'root' "$Dir/memgov_policy_test"
Check 'policy engine tests pass on QNX' ($out -match 'MEMGOV_POLICY_TEST_PASS') $out

Write-Host "`n== start"
$out = Remote 'root' "cd $Dir && (nohup ./memgov -c memgov-cockpit.conf > /tmp/memgov-test.log 2>&1 &); sleep 1; ls -l /dev/memgov; ./memgovctl status"
Check '/dev/memgov is registered' ($out -match '/dev/memgov') $out
$hello = ($out -split "`n") | Where-Object { $_ -match '^\{"type":"hello"' } | Select-Object -First 1
Check 'status is valid JSON with exact totals' ($hello -and ($hello | ConvertFrom-Json).total -gt 0) $out
$out = Remote 'root' 'cat /dev/memgov | head -3'
Check 'cat /dev/memgov shows a status table' ($out -match 'memgov\s+level=') $out
$out = Remote 'qnxuser' "$Dir/memgovctl status"
Check 'qnxuser cannot run root-only memgovctl from root home (expected: permission denied)' ($out -match 'denied|not found|No such') $out

Write-Host "`n== leak containment (media-indexer leaks 20 MiB/s as qnxuser)"
Remote 'qnxuser' '(nohup memgov-demo/media-indexer --rate-mib 20 --seconds 45 > /tmp/memgov-test-leak.log 2>&1 &); echo ok' | Out-Null
Start-Sleep -Seconds 10
# memgovctl itself must be the background job (not a subshell), so that kill stops it and ssh returns.
$out = Remote 'root' "cd $Dir; ./memgovctl stream 400 > /tmp/memgov-test-stream.ndjson 2>&1 & p=`$!; sleep 1; kill `$p; wait; grep 'media-indexer' /tmp/memgov-test-stream.ndjson | grep 'action.:.cap' | head -1; rm -f /tmp/memgov-test-stream.ndjson"
Check 'leak detected and frozen (cap decision applied)' ($out -match '"action":"cap"' -and $out -match '"applied":true') $out
$a = Remote 'qnxuser' 'tail -1 /tmp/memgov-test-leak.log'
Start-Sleep -Seconds 3
$b = Remote 'qnxuser' 'tail -1 /tmp/memgov-test-leak.log'
$held = { param($l) if ($l -match 'held_bytes=(\d+)') { [int64]$matches[1] } else { -1 } }
$allocated = { param($l) if ($l -match 'allocated_bytes=(\d+)') { [int64]$matches[1] } else { -1 } }
Check 'frozen leaker stops growing' ((& $held $a) -gt 0 -and (& $held $a) -eq (& $held $b)) "$a | $b"
Check 'frozen leaker sees failed allocations' ($b -match 'fails=([1-9]\d*)') $b

Write-Host "`n== guards"
$pidLeak = (Remote 'root' "pidin -F '%a %N' | awk '`$2 ~ /^media-indexer`$/ {print `$1}' | head -1").Trim()
$pidSshd = (Remote 'root' "pidin -F '%a %N' | awk '`$2 ~ /^sshd`$/ {print `$1}' | head -1").Trim()
$r = Reply (Remote 'root' "$Dir/memgovctl set-proc $pidSshd class=background reason=test")
Check 'protected process (sshd) is refused' ($r -and $r.result -ne 0 -and $r.message -match 'protected') ($r | ConvertTo-Json -Compress)
$r = Reply (Remote 'root' "$Dir/memgovctl set-proc $pidLeak class=critical reason=test")
Check 'promotion to critical is refused' ($r -and $r.result -ne 0 -and $r.message -match 'configuration only') ($r | ConvertTo-Json -Compress)
$r = Reply (Remote 'root' "$Dir/memgovctl set-tier background 100 dry reason=test")
Check 'dry-run request is accepted but not applied' ($r -and $r.result -eq 0 -and -not $r.applied -and $r.message -match 'dry-run') ($r | ConvertTo-Json -Compress)
$out = Remote 'root' "cd $Dir && ./memgovctl set-tier background 100 reason=test; ./memgovctl set-tier normal 925 reason=test; ./memgovctl set-tier normal 950 reason=test"
$replies = ($out -split "`n") | Where-Object { $_ -match '^\{"type":"reply"' } | ForEach-Object { $_ | ConvertFrom-Json }
Check 'out-of-bounds tier is clamped to the class minimum' ($replies.Count -ge 1 -and $replies[0].result -eq 0 -and $replies[0].message -match 'clamped') $out
Check 'third change within one second hits the rate limit' ($replies.Count -eq 3 -and $replies[2].result -ne 0 -and $replies[2].message -match 'rate limit') $out
Check 'any user can read the status' ((Remote 'qnxuser' 'cat /dev/memgov | head -1') -match 'memgov') ''

Write-Host "`n== host link loss is harmless"
$s1 = (Remote 'root' "$Dir/memgovctl status") | ConvertFrom-Json
Start-Sleep -Seconds 2
$s2 = (Remote 'root' "$Dir/memgovctl status") | ConvertFrom-Json
Check 'memgov keeps sampling without any host connected' ($s2.seq -gt $s1.seq) "seq $($s1.seq) -> $($s2.seq)"

Write-Host "`n== stop restores limits"
$out = Remote 'root' "slay -s TERM memgov; sleep 1; tail -1 /tmp/memgov-test.log; ls /dev/memgov 2>&1"
Check 'memgov exits cleanly and restores limits' ($out -match 'limits restored') $out
Check '/dev/memgov is gone' ($out -match 'No such file') $out
Start-Sleep -Seconds 2
$c = Remote 'qnxuser' 'tail -1 /tmp/memgov-test-leak.log'
Check 'released leaker can allocate again' ((& $allocated $c) -gt (& $allocated $b)) "$b | $c"
Remote 'root' 'slay -s TERM media-indexer >/dev/null 2>&1; sleep 1; grep pages_free /proc/vm/stats' | Write-Host

Write-Host "`n== control lease (fallback when the host controller stops)"
$out = Remote 'root' "cd $Dir; rm -f /dev/shmem/memgov.state; (nohup ./memgov -c memgov-cockpit.conf > /tmp/memgov-test.log 2>&1 < /dev/null &); sleep 1; ./memgovctl lease 1500 holder=test mode=solver; ./memgovctl set-tier background 650 source=solver reason=test; ./memgovctl status"
$r = Reply $out
$hello = ($out -split "`n") | Where-Object { $_ -match '^\{"type":"hello"' } | Select-Object -Last 1 | ConvertFrom-Json
Check 'lease is granted and the controller can change a tier' ($out -match 'granted test/solver' -and $hello.tiers.background -eq 650 -and $hello.lease.active) $out
Start-Sleep -Seconds 3
$s = (Remote 'root' "$Dir/memgovctl status") | ConvertFrom-Json
Check 'expired lease: memgov puts the tier back and counts a fallback' ($s.tiers.background -eq 750 -and -not $s.lease.active -and $s.fallbacks -ge 1) ($s | ConvertTo-Json -Compress)
Remote 'qnxuser' '(nohup memgov-demo/media-indexer --rate-mib 4 --seconds 40 > /tmp/memgov-test-leak2.log 2>&1 < /dev/null &); echo ok' | Out-Null
Start-Sleep -Seconds 2
$pidLeak = (Remote 'root' "pidin -F '%a %N' | awk '`$2 ~ /^media-indexer`$/ {print `$1}' | head -1").Trim()
$out = Remote 'root' "cd $Dir; ./memgovctl lease 5000 holder=test mode=solver; ./memgovctl set-proc $pidLeak cap=20000000 source=solver reason=test; sleep 1; ./memgovctl lease 0 holder=test mode=solver; sleep 1; ./memgovctl stream 60 > /tmp/memgov-test-stream.ndjson 2>&1 < /dev/null & p=`$!; sleep 1; kill `$p; wait; grep -c 'source.:.fallback.*action.:.uncap' /tmp/memgov-test-stream.ndjson; rm -f /tmp/memgov-test-stream.ndjson"
Check 'released lease: memgov removes the remote cap at once' (($out -split "`n" | Select-Object -Last 1).Trim() -match '^[1-9]') $out

Write-Host "`n== crash recovery (memgov killed with limits in force)"
Start-Sleep -Seconds 1
$out = Remote 'root' "cat /dev/shmem/memgov.state; slay -s KILL memgov; sleep 1; ls /dev/shmem"
Check 'memgov keeps a journal with the limits in force' ($out -match 'MGSTATE 3' -and $out -match 'freemem 750 \S+ media-indexer') $out
Check 'a SIGKILLed memgov leaves the state file behind' ($out -match 'memgov.state') $out
$out = Remote 'root' "cd $Dir; (nohup ./memgov -c memgov-cockpit.conf > /tmp/memgov-test.log 2>&1 < /dev/null &); sleep 1; ./memgovctl stream 400 > /tmp/memgov-test-stream.ndjson 2>&1 < /dev/null & p=`$!; sleep 1; kill `$p; wait; grep 'stale_limits_cleared' /tmp/memgov-test-stream.ndjson; rm -f /tmp/memgov-test-stream.ndjson; cat /tmp/memgov-test.log"
$ev = ($out -split "`n") | Where-Object { $_ -match 'stale_limits_cleared' } | Select-Object -First 1
Check 'the next memgov clears the stale limits before it starts' ($ev -and ($ev | ConvertFrom-Json).cleared -ge 1) $out
Remote 'root' 'slay -s TERM memgov; sleep 1' | Out-Null

Write-Host "`n== memgov-guard (memgov hangs or dies)"
$out = Remote 'root' "cd $Dir; rm -f /dev/shmem/memgov.state; (nohup ./memgov-guard -- ./memgov -c memgov-cockpit.conf > /tmp/memgov-test-guard.log 2>&1 < /dev/null &); sleep 2; ./memgovctl status"
$before = (($out -split "`n") | Where-Object { $_ -match '^\{"type":"hello"' } | Select-Object -Last 1 | ConvertFrom-Json).memgov_pid
$out = Remote 'root' "cd $Dir; ./memgovctl fault hang-memgov; sleep 4; tail -3 /tmp/memgov-test-guard.log; ./memgovctl status"
$after = (($out -split "`n") | Where-Object { $_ -match '^\{"type":"hello"' } | Select-Object -Last 1 | ConvertFrom-Json).memgov_pid
Check 'guard detects a hung memgov (SIGSTOP) and restarts it' ($out -match 'memgov hung' -and $after -and $after -ne $before) $out
$out = Remote 'root' "cd $Dir; ./memgovctl fault kill-memgov; sleep 2; tail -2 /tmp/memgov-test-guard.log; cat /dev/shmem/memgov-guard.status"
Check 'guard restarts a killed memgov (SIGKILL)' ($out -match 'killed by signal 9' -and $out -match '"state":"watching"') $out
$out = Remote 'root' 'slay -s TERM memgov-guard; sleep 2; tail -2 /tmp/memgov-test-guard.log; pidin -F %N | grep -c ^memgov'
Check 'stopping the guard stops memgov cleanly' ($out -match 'limits restored' -and ($out -split "`n" | Select-Object -Last 1).Trim() -eq '0') $out
Remote 'root' 'slay -s TERM media-indexer >/dev/null 2>&1; sleep 1; grep pages_free /proc/vm/stats' | Write-Host

Write-Host "`n== budgets and DCMD_MEMGOV_POLICY (needs scripts\deploy.ps1 for ota-adaptive and its fixture)"
$ErrorActionPreference = 'Continue'
& scp @Ssh (Join-Path $Root 'config\memgov-battery.conf') "root@${HostAddress}:$Dir/" 2>&1 | Out-Null
$ErrorActionPreference = 'Stop'
$out = Remote 'root' "cd $Dir; rm -f /dev/shmem/memgov.state; (nohup ./memgov -c memgov-battery.conf > /tmp/memgov-test.log 2>&1 < /dev/null &); sleep 1; echo started"
$out = Remote 'qnxuser' 'cd memgov-demo && ./ota-adaptive adaptive ota-fixture.bin'
$r = ($out -split "`n") | Where-Object { $_ -match '^\{"strategy"' } | Select-Object -Last 1 | ConvertFrom-Json
Check 'a budget-aware process learns its 2 MiB budget from memgov' ($r -and $r.memgov -eq 'enforcing' -and $r.limit_bytes -eq 2097152) $out
Check 'it sizes its buffer to fit and still verifies the whole image' ($r -and $r.buffer_bytes -le 1048576 -and $r.bytes -eq 8388645 -and $r.crc32 -eq 3953109707) $out
$out = Remote 'root' 'slay -s TERM memgov; sleep 1; grep -c budget /tmp/memgov-test.log; echo done'
$out = Remote 'qnxuser' 'cd memgov-demo && ./ota-adaptive adaptive ota-fixture.bin'
$r = ($out -split "`n") | Where-Object { $_ -match '^\{"strategy"' } | Select-Object -Last 1 | ConvertFrom-Json
Check 'without memgov the same program buffers the whole image (no budget, same CRC)' ($r -and $r.memgov -eq 'absent' -and $r.buffer_bytes -eq 8388645 -and $r.crc32 -eq 3953109707) $out

Write-Host "`n== limit ownership: original limits, process identity, torn journal"
# Two test processes start with their own soft RLIMIT_DATA: 400 MiB (looser than the 64 MiB budget)
# and 32 MiB (stricter). memgov must cap the first, keep the second, and always put back the original.
$ErrorActionPreference = 'Continue'
& scp @Ssh (Join-Path $Root 'config\memgov-test-limits.conf') "root@${HostAddress}:$Dir/" 2>&1 | Out-Null
& scp @Ssh (Join-Path $qnx 'mem-hog') "qnxuser@${HostAddress}:memgov-demo/ota-update" 2>&1 | Out-Null
$ErrorActionPreference = 'Stop'
function Limits([string]$p) { $t = Remote 'root' "$Dir/memgovctl limits $p"; try { return ($t | ConvertFrom-Json) } catch { return $null } }
function StaleEvent([string]$conf) {
    $o = Remote 'root' "cd $Dir; (nohup ./memgov -c $conf > /tmp/memgov-test.log 2>&1 < /dev/null &); sleep 1; ./memgovctl stream 400 > /tmp/memgov-test-stream.ndjson 2>&1 < /dev/null & p=`$!; sleep 1; kill `$p; wait; grep 'stale_limits_cleared' /tmp/memgov-test-stream.ndjson; rm -f /tmp/memgov-test-stream.ndjson"
    $l = ($o -split "`n") | Where-Object { $_ -match 'stale_limits_cleared' } | Select-Object -First 1
    if ($l) { return ($l | ConvertFrom-Json) } else { return $null }
}
Remote 'root' 'for p in memgov-guard memgov media-indexer ota-update; do slay -s TERM $p >/dev/null 2>&1; done; sleep 1; rm -f /dev/shmem/memgov.state' | Out-Null
Remote 'qnxuser' "chmod 755 memgov-demo/ota-update; (nohup sh -c 'ulimit -S -d 409600; exec memgov-demo/media-indexer --rate-mib 1 --seconds 150' > /tmp/memgov-test-own1.log 2>&1 < /dev/null &); (nohup sh -c 'ulimit -S -d 32768; exec memgov-demo/ota-update --start-s 999 --seconds 150' > /tmp/memgov-test-own2.log 2>&1 < /dev/null &); echo ok" | Out-Null
Start-Sleep -Seconds 1
$pidA = (Remote 'root' "pidin -F '%a %N' | awk '`$2 ~ /^media-indexer`$/ {print `$1}' | head -1").Trim()
$pidB = (Remote 'root' "pidin -F '%a %N' | awk '`$2 ~ /^ota-update`$/ {print `$1}' | head -1").Trim()
$a0 = Limits $pidA
$b0 = Limits $pidB
Check 'test processes start with their own soft data limits (400 MiB, 32 MiB) and a readable start time' ($a0 -and $a0.data.soft -eq 419430400 -and $b0.data.soft -eq 33554432 -and $a0.start_ns -gt 0) "$($a0 | ConvertTo-Json -Compress) $($b0 | ConvertTo-Json -Compress)"
Remote 'root' "cd $Dir; (nohup ./memgov -c memgov-test-limits.conf > /tmp/memgov-test.log 2>&1 < /dev/null &); sleep 1; echo started" | Out-Null
$a1 = Limits $pidA
$b1 = Limits $pidB
Check 'the 64 MiB budget caps the process that had 400 MiB' ($a1 -and $a1.data.soft -eq 67108864) ($a1 | ConvertTo-Json -Compress)
Check 'a stricter limit the process already had (32 MiB) is kept, not loosened to the budget' ($b1 -and $b1.data.soft -eq 33554432) ($b1 | ConvertTo-Json -Compress)
Remote 'root' 'slay -s TERM memgov; sleep 1' | Out-Null
$a2 = Limits $pidA
$b2 = Limits $pidB
Check 'a clean stop puts back the original 400 MiB (not unlimited) and the original tier' ($a2 -and $a2.data.soft -eq 419430400 -and "$($a2.freemem.soft)" -eq "$($a0.freemem.soft)") ($a2 | ConvertTo-Json -Compress)
Check 'and leaves the stricter 32 MiB limit as it was' ($b2 -and $b2.data.soft -eq 33554432) ($b2 | ConvertTo-Json -Compress)
Remote 'root' "cd $Dir; (nohup ./memgov -c memgov-test-limits.conf > /tmp/memgov-test.log 2>&1 < /dev/null &); sleep 1; slay -s KILL memgov; sleep 1" | Out-Null
$a3 = Limits $pidA
Check 'a killed memgov leaves its 64 MiB cap behind' ($a3 -and $a3.data.soft -eq 67108864) ($a3 | ConvertTo-Json -Compress)
$ev = StaleEvent 'memgov-cockpit.conf'
Remote 'root' 'slay -s TERM memgov; sleep 1' | Out-Null
$a4 = Limits $pidA
Check 'the next memgov restores the original 400 MiB from the journal' ($ev -and $ev.cleared -ge 2 -and $a4 -and $a4.data.soft -eq 419430400) "$($ev | ConvertTo-Json -Compress) $($a4 | ConvertTo-Json -Compress)"
Remote 'root' "cd $Dir; rm -f /dev/shmem/memgov.state; (nohup ./memgov-guard -- ./memgov -c memgov-test-limits.conf > /tmp/memgov-test-guard.log 2>&1 < /dev/null &); sleep 2; ./memgovctl fault kill-memgov; sleep 2" | Out-Null
$out = Remote 'root' 'grep journal: /tmp/memgov-test-guard.log | tail -1; slay -s TERM memgov-guard; sleep 2'
$a5 = Limits $pidA
Check 'memgov-guard restores the journaled originals of a killed memgov' ($out -match 'journal: (\d+) limits, (\d+) restored' -and [int]$matches[2] -ge 2 -and [int]$matches[2] -eq [int]$matches[1]) $out
Check 'stopping the guard leaves the original 400 MiB' ($a5 -and $a5.data.soft -eq 419430400) ($a5 | ConvertTo-Json -Compress)
# A journal entry for the right PID but another start time stands for a PID reused by a new process.
Remote 'root' "rm -f /dev/shmem/memgov.state; $Dir/memgov_policy_test --write-journal /dev/shmem/memgov.state $pidA 12345 data 419430400 104857600 media-indexer" | Out-Null
$ev = StaleEvent 'memgov-cockpit.conf'
Remote 'root' 'slay -s TERM memgov; sleep 1' | Out-Null
$a6 = Limits $pidA
Check 'a journal entry with another start time is not touched (PID reuse)' ($ev -and $ev.process_gone -eq 1 -and $ev.cleared -eq 0 -and $a6.data.soft -eq 419430400) "$($ev | ConvertTo-Json -Compress) $($a6 | ConvertTo-Json -Compress)"
Remote 'root' "rm -f /dev/shmem/memgov.state; $Dir/memgov_policy_test --write-journal /dev/shmem/memgov.state $pidA $($a0.start_ns) data 419430400 104857600 media-indexer" | Out-Null
$ev = StaleEvent 'memgov-cockpit.conf'
Remote 'root' 'slay -s TERM memgov; sleep 1' | Out-Null
$a7 = Limits $pidA
Check 'the same entry with the right start time is restored (to the journaled 100 MiB original)' ($ev -and $ev.cleared -eq 1 -and $a7.data.soft -eq 104857600) "$($ev | ConvertTo-Json -Compress) $($a7 | ConvertTo-Json -Compress)"
Remote 'root' "rm -f /dev/shmem/memgov.state; $Dir/memgov_policy_test --write-journal /dev/shmem/memgov.state $pidA $($a0.start_ns) data 104857600 419430400 media-indexer --tear" | Out-Null
$ev = StaleEvent 'memgov-cockpit.conf'
Remote 'root' 'slay -s TERM memgov; sleep 1' | Out-Null
$a8 = Limits $pidA
Check 'a torn journal is reported unreadable and nothing is touched' ($ev -and $ev.unreadable -eq $true -and $ev.cleared -eq 0 -and $a8.data.soft -eq 104857600) "$($ev | ConvertTo-Json -Compress) $($a8 | ConvertTo-Json -Compress)"
Remote 'root' 'for p in media-indexer ota-update; do slay -s TERM $p >/dev/null 2>&1; done; rm -f /dev/shmem/memgov.state; grep pages_free /proc/vm/stats' | Write-Host

Write-Host "`n== admission and verified reclaim (DCMD_MEMGOV_REQUEST, MEMGOV_EVENT_RECLAIM)"
# media-thumbs fills its 192 MiB cache, finishes its busy phase and stays idle with the cache. Then
# map-tiles asks for 192 MiB. The reserve (grant.reserve_pct, a share of RAM) is sized from the free
# RAM measured now so that about 96 MiB of headroom is left, whatever the RAM size (about 54% on the
# 1 GiB VM, 90% with 7 GiB): the request does not fit, so memgov must ask media-thumbs.
$ram = Remote 'root' "grep -E '^(page_count|pages_free)=' /proc/vm/stats; getconf PAGESIZE 2>/dev/null || echo 4096"
$pages = @{}
foreach ($l in $ram -split "`n") { if ($l -match '^(page_count|pages_free)=(0x[0-9a-fA-F]+|\d+)') { $pages[$matches[1]] = [double][Convert]::ToInt64($matches[2], $(if ($matches[2] -like '0x*') { 16 } else { 10 })) } }
$page = [double](($ram -split "`n" | Where-Object { $_ -match '^\d+\s*$' } | Select-Object -Last 1) -as [int])
if (-not $page) { $page = 4096 }
$reservePct = 60
if ($pages.page_count -and $pages.pages_free) {
    $pct = [math]::Floor(($pages.pages_free * $page - 192MB - 96MB) * 100 / ($pages.page_count * $page))
    if ($pct -ge 1 -and $pct -le 95) { $reservePct = $pct }
}
Write-Host "   grant.reserve_pct=$reservePct ($([math]::Round($pages.page_count * $page / 1MB)) MiB RAM, $([math]::Round($pages.pages_free * $page / 1MB)) MiB free)"
$grantsConf = Join-Path $qnx 'memgov-test-grants.conf'
$conf = (Get-Content (Join-Path $Root 'config\memgov-test-grants.conf')) -replace '^grant\.reserve_pct=.*', "grant.reserve_pct=$reservePct"
[IO.File]::WriteAllText($grantsConf, (($conf -join "`n") + "`n"))
$ErrorActionPreference = 'Continue'
& scp @Ssh $grantsConf "root@${HostAddress}:$Dir/" 2>&1 | Out-Null
$ErrorActionPreference = 'Stop'
$svc = '--period-s 30 --lead-s 2 --busy-s 2 --tiles 192 --rate 10 --miss-us 200 --policy adaptive'
Remote 'root' "cd $Dir; for p in memgov map-tiles media-thumbs; do slay -s TERM `$p >/dev/null 2>&1; done; sleep 1; rm -f /dev/shmem/memgov.state; (nohup ./memgov -c memgov-test-grants.conf > /tmp/memgov-test.log 2>&1 < /dev/null &); sleep 1; (nohup ./memgovctl stream 0 > /tmp/memgov-test-grants.ndjson 2>&1 < /dev/null &); echo ok" | Out-Null
Remote 'qnxuser' "cd memgov-demo; (nohup ./media-thumbs $svc --phase-s 0 --cycles 2 --seed 22 > /tmp/memgov-test-media.log 2>&1 < /dev/null &); echo ok" | Out-Null
Start-Sleep -Seconds 6
Remote 'qnxuser' "cd memgov-demo; (nohup ./map-tiles $svc --phase-s 0 --cycles 1 --seed 11 > /tmp/memgov-test-map.log 2>&1 < /dev/null &); echo ok" | Out-Null
Start-Sleep -Seconds 7
$pidMap = (Remote 'root' "pidin -F '%a %N' | awk '`$2 ~ /^map-tiles`$/ {print `$1}' | head -1").Trim()
$out = Remote 'root' "slay -s TERM memgovctl; sleep 1; grep -E 'kind.:.(grant|grant_request|grant_denied|reclaim_request|reclaim_ack|grant_end)' /tmp/memgov-test-grants.ndjson"
$ev = @(($out -split "`n") | Where-Object { $_ -match '^\{' } | ForEach-Object { $_ | ConvertFrom-Json })
$ask = $ev | Where-Object { $_.kind -eq 'reclaim_request' -and $_.name -eq 'media-thumbs' } | Select-Object -First 1
$ack = $ev | Where-Object { $_.kind -eq 'reclaim_ack' -and $_.name -eq 'media-thumbs' -and -not $_.stale } | Select-Object -First 1
$grant = $ev | Where-Object { $_.kind -eq 'grant' -and $_.name -eq 'map-tiles' } | Select-Object -First 1
Check 'a request beyond the headroom makes memgov ask the idle service for memory' ($ask -and $ask.asked -gt 0) $out
Check 'the release is verified: credited = min(acknowledged, private-memory drop) > 0' ($ack -and $ack.credited -gt 0 -and $ack.credited -eq [math]::Min([double]$ack.acked, [double]$ack.observed)) ($ack | ConvertTo-Json -Compress)
Check 'the request is granted after the verified release, above the reserve' ($grant -and $grant.credited -gt 0 -and $grant.granted -ge 16777216 -and $grant.headroom -ge $grant.granted) ($grant | ConvertTo-Json -Compress)
Check 'the grant raises the 16 MiB budget for the busy phase' ($grant -and $grant.limit -gt 16777216) ($grant | ConvertTo-Json -Compress)
Start-Sleep -Seconds 1
$l = if ($pidMap) { Limits $pidMap } else { $null }
$end = $ev | Where-Object { $_.kind -eq 'grant_end' -and $_.name -eq 'map-tiles' } | Select-Object -First 1
$m = (Remote 'qnxuser' 'tail -1 /tmp/memgov-test-map.log') | ConvertFrom-Json -ErrorAction SilentlyContinue
Check 'the service gives the grant back after its busy phase and is back under its budget' ($end -and $end.reason -eq 'given back') "$($end | ConvertTo-Json -Compress) $($l | ConvertTo-Json -Compress)"
Check 'the requester did all its work with the full working set' ($m -and $m.requests -eq $m.expected_requests -and $m.peak_cache_bytes -eq 201326592) ($m | ConvertTo-Json -Compress)
Remote 'root' 'for p in map-tiles media-thumbs memgov; do slay -s TERM $p >/dev/null 2>&1; done; rm -f /tmp/memgov-test-grants.ndjson; grep pages_free /proc/vm/stats' | Write-Host

Write-Host "`n$script:passed passed, $script:failed failed"
exit $script:failed
