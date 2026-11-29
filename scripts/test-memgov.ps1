# Integration tests for memgov on the QNX VM, over SSH. Each check prints PASS or FAIL.
#   scripts\test-memgov.ps1 [-HostAddress <ip>] [-NoBuild]
# Needs root SSH (key) and qnxuser SSH. Uses about 60 MiB of the VM for about 40 s.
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
}
$qnx = Join-Path $Root '.build\qnx'
$ErrorActionPreference = 'Continue'
& scp @Ssh (Join-Path $qnx 'memgov') (Join-Path $qnx 'memgovctl') (Join-Path $qnx 'memgov_policy_test') (Join-Path $Root 'config\memgov-cockpit.conf') "root@${HostAddress}:$Dir/" 2>&1 | Out-Null
& scp @Ssh (Join-Path $qnx 'mem-hog') "qnxuser@${HostAddress}:memgov-demo/media-indexer" 2>&1 | Out-Null
$ErrorActionPreference = 'Stop'
Remote 'root' "chmod 755 $Dir/memgov $Dir/memgovctl $Dir/memgov_policy_test; for p in memgov media-indexer; do slay -s TERM `$p >/dev/null 2>&1; done; sleep 1" | Out-Null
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
Remote 'qnxuser' '(nohup memgov-demo/media-indexer --rate-mib 20 --seconds 25 > /tmp/memgov-test-leak.log 2>&1 &); echo ok' | Out-Null
Start-Sleep -Seconds 10
# memgovctl itself must be the background job (not a subshell), so that kill stops it and ssh returns.
$out = Remote 'root' "cd $Dir; ./memgovctl stream 400 > /tmp/memgov-test-stream.ndjson 2>&1 & p=`$!; sleep 1; kill `$p; wait; grep 'media-indexer' /tmp/memgov-test-stream.ndjson | grep 'action.:.cap' | head -1; rm -f /tmp/memgov-test-stream.ndjson"
Check 'leak detected and frozen (cap decision applied)' ($out -match '"action":"cap"' -and $out -match '"applied":true') $out
$a = Remote 'qnxuser' 'tail -1 /tmp/memgov-test-leak.log'
Start-Sleep -Seconds 3
$b = Remote 'qnxuser' 'tail -1 /tmp/memgov-test-leak.log'
$held = { param($l) if ($l -match 'held_bytes=(\d+)') { [int64]$matches[1] } else { -1 } }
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
Check 'released leaker can allocate again' ((& $held $c) -gt (& $held $b)) "$b | $c"
Remote 'root' 'slay -s TERM media-indexer >/dev/null 2>&1; sleep 1; grep pages_free /proc/vm/stats' | Write-Host

Write-Host "`n$script:passed passed, $script:failed failed"
exit $script:failed
