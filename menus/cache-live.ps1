# Pure parsing/rendering helpers; telemetry is application payload, not QNX RAM.
function Reset-CacheLive {
    $script:cacheLive = $null
    $script:cacheBaseline = $null
    $script:cacheCase = 'building'
    $script:cacheReceived = [datetime]::MinValue
    $script:cacheFinished = $false
    $script:cacheExit = $null
}
function Receive-CacheLive([string]$line) {
    if ($line -match '^BEGIN_(baseline|absent|budget|reclaim|disconnect)$') {
        $script:cacheCase = $Matches[1]; $script:cacheLive = $null
        return $true
    }
    if (!$line.StartsWith('@@CACHE ')) { return $false }
    $sample = @{}
    foreach ($part in $line.Substring(8).Split(' ')) {
        if ($part -notmatch '^([a-z]+)=([a-zA-Z0-9]+)$') { return $true }
        if ($sample.ContainsKey($Matches[1])) { return $true }
        $sample[$Matches[1]] = $Matches[2]
    }
    if ($sample.state -notin @('running','complete','failed','interrupted') -or $sample.sequence -notmatch '^[0-9a-f]{16}$') { return $true }
    foreach ($key in @('managed','connected','requested','capacity','owned','peak','hits','misses','completed','total','released','checksum')) {
        [uint64]$value = 0
        if (![uint64]::TryParse([string]$sample[$key], [ref]$value)) { return $true }
        $sample[$key] = $value
    }
    if ($sample.managed -gt 1 -or $sample.connected -gt 1 -or $sample.total -eq 0 -or $sample.completed -gt $sample.total -or $sample.capacity -gt $sample.requested) { return $true }
    if ($sample.state -eq 'complete' -and $sample.completed -ne $sample.total) { return $true }
    $script:cacheLive = $sample
    $script:cacheReceived = [datetime]::UtcNow
    if ($script:cacheCase -eq 'baseline' -and $sample.state -eq 'complete' -and $sample.managed -eq 0) {
        $script:cacheBaseline = $sample.Clone()
    }
    return $true
}
function Format-CacheBar([double]$value, [double]$max) {
    $count = if ($max -gt 0) { [int][math]::Round(16 * [math]::Max(0.0, [math]::Min(1.0, $value / $max))) } else { 0 }
    return '[' + (([string][char]0x2588) * $count) + ('.' * (16 - $count)) + ']'
}
function Get-CacheLiveLines {
    ' CACHE CONTROL / LIVE QNX'
    ' Case: ' + $script:cacheCase
    ' Rules control (not AI API)'
    if ($script:cacheFinished) { ' Test exited: ' + $script:cacheExit }
    if (!$script:cacheLive) { ' Waiting for live samples...'; ' Build/boot may take a moment'; ' M: memory | A: saved AI'; return }
    $s = $script:cacheLive
    $age = ([datetime]::UtcNow - $script:cacheReceived).TotalSeconds
    ' State: ' + $s.state + $(if ($s.state -eq 'running' -and $age -gt 2) { ' (STALE)' } else { '' })
    ' Control: ' + $(if (!$s.managed) { 'fixed cache' } elseif ($s.connected) { 'connected' } else { 'fallback / no cache' })
    ' Requests: {0}/{1}' -f $s.completed, $s.total
    ' Capacity / configured maximum'
    ' ' + (Format-CacheBar $s.capacity $s.requested)
    ' {0:N2} / {1:N2} MiB' -f ($s.capacity / 1MB), ($s.requested / 1MB)
    ' Owned payload / maximum'
    ' ' + (Format-CacheBar $s.owned $s.requested)
    ' Owned {0:N2} MiB' -f ($s.owned / 1MB)
    ' Peak  {0:N2} MiB' -f ($s.peak / 1MB)
    $hit = if (($s.hits + $s.misses) -gt 0) { '{0:N1}%' -f (100.0 * $s.hits / ($s.hits + $s.misses)) } else { 'N/A' }
    ' Hit ratio: ' + $hit
    ' Released total {0:N2} MiB' -f ($s.released / 1MB)
    ' Release = client payload count'
    ' Verified credit: final test log'
    if ($script:cacheBaseline -and $s.managed) {
        $b = $script:cacheBaseline
        if ($s.state -eq 'complete' -and $s.sequence -eq $b.sequence -and $s.checksum -eq $b.checksum -and $s.total -eq $b.total) {
            ' Same work/results: VERIFIED'
            ' Fixed peak {0:N2} MiB' -f ($b.peak / 1MB)
            ' This peak  {0:N2} MiB' -f ($s.peak / 1MB)
        } else { ' Comparison: awaiting same work' }
    }
    ' Payload only, not RAM or RSS'
    ' M: memory | A: saved AI'
    ' L: rerun demo | K: stop'
}
