# Invoked by menu.ps1, which supplies configuration and discovery functions.
# With menu.ps1 -Serve it runs headless as the engine of the compiled front ends
# (menus/ratatui, menus/ftxui): state frames go to stdout and commands come from stdin.
$script:serve = [bool]$Serve
$script:serveOut = $null
if (-not $script:serve -and ([Console]::IsInputRedirected -or [Console]::IsOutputRedirected)) {
    Write-Host 'The dashboard requires an interactive terminal. Use menu.ps1 -Check for a non-interactive check.'
    return
}

$lines = New-Object 'System.Collections.Generic.List[string]'
$cache = @{}
$script:task = $null
$script:external = $null
$script:lastSample = $null
$script:info = @{}
$script:address = ''
$script:inputText = ''
$script:inputMode = 'command'
$script:focus = 'menu'
$script:programInput = ''
$script:configDraft = @{}
$script:page = 0
$script:logTop = $null
$script:logMaxTop = 0
$script:latestLogIndex = 0
$script:lastCommandIndex = $null
$script:maxPage = 0
$script:nextProbe = [datetime]::MinValue
$script:nextDiscovery = [datetime]::MinValue
$script:addressKey = ''
$script:nextAddressCheck = [datetime]::MinValue
$script:sources = @()
$script:treeMode = $false
$script:treeEntries = @()
$script:treeCursor = 0
$script:treeExpanded = @{}
$script:treeExpanded[(Join-Path $Root 'src')] = $true
$script:treeExpanded[(Join-Path $Root 'src-host')] = $true
$script:memoryOpen = $true
$script:aiChart = $null
. (Join-Path $Root 'menus/cache-live.ps1')
Reset-CacheLive
$script:cacheLiveOpen = $false
$script:memoryHistory = New-Object 'System.Collections.Generic.List[double]'
$script:baselineUsed = $null
$script:peakUsed = $null
$script:currentUsed = $null
$script:lastUsedChange = $null
$script:historyTarget = ''
$script:recordPath = $null
$script:recording = $false
# Guest telemetry: one persistent SSH session sampling pidin/top inside QNX (toggle with P).
$script:guestProbe = $null
$script:guestLines = $null
$script:guest = $null
$script:guestHistory = New-Object 'System.Collections.Generic.List[double]'
$script:cpuHistory = New-Object 'System.Collections.Generic.List[double]'
$script:HistoryLimit = 240   # samples kept for the live charts (2 minutes at 2 Hz)
# Latest per-core CPU busy % from the background top in the probe session (updated once per second).
$script:guestCpu = [ordered]@{}
$script:guestCpuTime = [datetime]::MinValue
$script:guestNextStart = [datetime]::MinValue
$script:guestStatus = ''
# Program launched from this dashboard (/tmp/qnx-menu-<hex>) and its pidin memory figures.
$script:programRemote = ''
$script:programSource = ''   # src-relative path of the program launched from the menu (CSV 'program' column)
$script:program = $null
$script:programPeakData = $null
$script:programPeakHeap = $null
# Host program launched from src-host. It runs on this PC next to the QNX program (one of each).
$script:hostTask = $null
$script:hostSource = ''      # src-relative path of the running host program
# Application metrics: the latest "@@M key=value ..." line of the QNX program, and their maxima.
$script:app = $null
$script:appMax = @{}
# Active run: measurements\runs\<id>\ of the QNX program launched from the menu (see Start-Run).
$script:run = $null
# Receive times of the latest guest samples, for the achieved sampling rate.
$script:guestTimes = New-Object 'System.Collections.Generic.Queue[datetime]'
# Recorded files are UTF-8 without a BOM: a BOM would end up in the first CSV column name.
$script:Utf8 = New-Object Text.UTF8Encoding($false)
$script:LogColors = @{ cmd = [ConsoleColor]::Magenta; err = [ConsoleColor]::Red; ok = [ConsoleColor]::Green; host = [ConsoleColor]::Yellow; text = [ConsoleColor]::Gray }

function Add-TreeEntries([string]$path, [int]$depth, $result) {
    foreach ($item in @(Get-ChildItem -LiteralPath $path -Force -ErrorAction SilentlyContinue | Where-Object { $_.Name -ne '__pycache__' } | Sort-Object @{Expression={-not $_.PSIsContainer}}, Name)) {
        if ($item.PSIsContainer) {
            $expanded = $script:treeExpanded.ContainsKey($item.FullName) -and $script:treeExpanded[$item.FullName]
            $result.Add(@{ Path = $item.FullName; Name = $item.Name; Depth = $depth; Directory = $true; Expanded = $expanded })
            if ($expanded -and -not ($item.Attributes -band [IO.FileAttributes]::ReparsePoint)) { Add-TreeEntries $item.FullName ($depth + 1) $result }
        } else {
            $result.Add(@{ Path = $item.FullName; Name = $item.Name; Depth = $depth; Directory = $false; Runnable = (Test-Runnable $item.FullName) })
        }
    }
}
# The tree has two roots: src (QNX programs) and src-host (host programs).
function Refresh-Tree {
    $list = New-Object 'System.Collections.Generic.List[object]'
    foreach ($name in @('src', 'src-host')) {
        $dir = Join-Path $Root $name
        if (-not (Test-Path -LiteralPath $dir -PathType Container)) { continue }
        $expanded = [bool]$script:treeExpanded[$dir]
        $list.Add(@{ Path = $dir; Name = $name; Depth = 0; Directory = $true; Expanded = $expanded })
        if ($expanded) { Add-TreeEntries $dir 1 $list }
    }
    $script:treeEntries = @($list.ToArray())
    $script:treeCursor = [math]::Max(0, [math]::Min($script:treeCursor, $script:treeEntries.Count - 1))
}
function ConvertTo-Long($value) {
    $number = [long]0
    if ([long]::TryParse([string]$value, [ref]$number)) { return $number }
    return $null
}
function Get-ProbePeriod { return [math]::Max(0.2, [double]$Config.GuestProbeSeconds) }
# One CSV row per QNX sample (2 Hz), or per host sample when no guest sample is available
# (probe off or SSH down). Only exact values; an empty cell means unavailable or only rounded.
# The first 7 columns are the original format; the others were appended (schema 2).
function New-MeasurementRecord {
    $host_ = $script:external; $g = $script:guest; $p = $script:program; $a = $script:app
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $cap = if ($a) { [string]$a['max_ram_mib'] } else { '' }
    [PSCustomObject][ordered]@{
        timestamp_utc = $(if ($g) { $g.Time } else { [datetime]::UtcNow }).ToString('o')
        program = if ($script:programRemote) { $script:programSource.Replace('\', '/') } else { $null }
        guest_used_bytes = if ($g -and $g.MemoryExact) { $g.UsedBytes } else { $null }
        guest_free_bytes = if ($g -and $g.MemoryExact) { $g.FreeBytes } else { $null }
        guest_cpu_busy_percent = if ($g -and $null -ne $g.CpuMean) { ([decimal]$g.CpuMean).ToString('0.############', $inv) } else { $null }
        program_heap_bytes = if ($p -and $p.HeapExact) { $p.HeapBytes } else { $null }
        host_resident_bytes = if ($host_) { $script:currentUsed } else { $null }
        # Receive time of the top sample behind guest_cpu_busy_percent: top updates once per second,
        # so consecutive rows with the same time repeat one measurement.
        guest_cpu_sample_utc = if ($g -and $null -ne $g.CpuMean -and $g.CpuTime) { $g.CpuTime.ToString('o') } else { $null }
        # From the latest "@@M" line of the QNX program (exact integers it counts itself).
        app_sample_seq = if ($a) { ConvertTo-Long $a['seq'] } else { $null }
        app_allocated_bytes = if ($a) { ConvertTo-Long $a['allocated_bytes'] } else { $null }
        policy_seq = if ($a) { ConvertTo-Long $a['policy_seq'] } else { $null }
        policy_max_ram_mib = if ($cap -match '^\d+$') { $cap } else { $null }   # empty with app data = no cap
        host_program = if ($script:hostTask) { $script:hostSource.Replace('\', '/') } else { $null }
        phase = if ($script:run) { $script:run.Phase } else { $null }
    }
}
function Write-Measurement {
    if (-not ($script:external -or $script:guest)) { return }
    $manual = $script:recording -and $script:recordPath
    if (-not $manual -and -not $script:run) { return }
    $record = New-MeasurementRecord
    $row = @($record | ConvertTo-Csv -NoTypeInformation)[1]
    if ($manual) {
        try { [IO.File]::AppendAllText($script:recordPath, $row + "`r`n", $script:Utf8) }
        catch { $script:recording = $false; Add-Log "[CSV recording failed: $_]" }
    }
    if ($script:run) {
        try { $script:run.Samples.WriteLine($row); Update-RunStats $record }
        catch { Add-Log "[run recording failed: $_]"; Complete-Run 'recording_failed' }
    }
}

# --- Runs: every QNX program launched from the menu is recorded in measurements\runs\<id>\ ---
#  run.json         what ran and where (program, host program, git commit, target, probe, status)
#  samples.csv      the 2 Hz rows above, from "> RUN" (build and upload = idle baseline, phase pre)
#                   to 3 s after the program exits (phase post)
#  app-metrics.csv  every "@@M" line of the program, unchanged (exact)
#  output.log       every line of the output pane during the run, with UTC times
#  summary.json     the run report, also printed in the output pane
function Format-Utc($time) { if ($null -eq $time) { return $null }; return ([datetime]$time).ToString('o') }
# Commit, branch and uncommitted changes (tracked or untracked), from one git call.
function Get-GitInfo {
    $info = [ordered]@{ commit = $null; branch = $null; dirty = $null }
    try {
        $status = @(& git -C $Root status --porcelain=v2 --branch 2>$null)
        if ($LASTEXITCODE -eq 0) {
            foreach ($line in $status) {
                if ($line -match '^# branch\.oid ([0-9a-f]{40})$') { $info.commit = $matches[1] }
                elseif ($line -match '^# branch\.head (.+)$') { $info.branch = $matches[1] }
            }
            $info.dirty = @($status | Where-Object { -not $_.StartsWith('#') }).Count -gt 0
        }
    } catch { }
    return $info
}
function Write-RunJson {
    $run = $script:run
    $data = [ordered]@{
        schema_version = 2
        run_id = $run.Id
        program = $run.Program
        host_programs = @($run.HostPrograms)
        status = $run.Status
        exit_code = $run.ExitCode
        started_utc = Format-Utc $run.StartUtc
        program_started_utc = Format-Utc $run.ProgramStartUtc
        program_ended_utc = Format-Utc $run.ProgramEndUtc
        ended_utc = Format-Utc $run.EndUtc
        git = $run.Git
        target = $run.Target
        probe = $run.Probe
        policy_file = $PolicyFile
        files = [ordered]@{ samples = 'samples.csv'; app_metrics = 'app-metrics.csv'; log = 'output.log'; summary = 'summary.json' }
    }
    [IO.File]::WriteAllText((Join-Path $run.Dir 'run.json'), ($data | ConvertTo-Json -Depth 5), $script:Utf8)
}
function Start-Run([string]$relative) {
    if ($script:run) { Complete-Run $(if ($script:run.Status -eq 'running') { 'superseded' } else { $script:run.Status }) }
    $id = [datetime]::UtcNow.ToString('yyyyMMdd-HHmmss') + '-' + ([IO.Path]::GetFileNameWithoutExtension($relative) -replace '[^A-Za-z0-9_.-]', '_')
    $dir = Join-Path $Root "measurements\runs\$id"
    if (Test-Path -LiteralPath $dir) { $id += '-' + [guid]::NewGuid().ToString('N').Substring(0, 4); $dir = Join-Path $Root "measurements\runs\$id" }
    try {
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        $run = @{
            Id = $id; Dir = $dir; Program = $relative.Replace('\', '/'); Phase = 'pre'; Status = 'running'; ExitCode = $null
            StartUtc = [datetime]::UtcNow; ProgramStartUtc = $null; ProgramEndUtc = $null; EndUtc = $null; FinalizeAt = $null
            HostPrograms = New-Object 'System.Collections.Generic.List[string]'
            Git = Get-GitInfo
            Target = [ordered]@{ backend = $script:info.Backend; vm = $Config.Vm; address = $script:address; user = $Config.User; port = $Config.Port }
            Probe = [ordered]@{ enabled = [bool](Test-GuestProbeEnabled); period_s = (Get-ProbePeriod) }
            Rows = 0; Empty = [ordered]@{}; Used = @{}; CpuSum = [decimal]0; CpuCount = 0; CpuMax = $null; LastCpuTime = $null
            GuestSamples = 0; FirstGuestTime = $null; LastGuestTime = $null; Gaps = 0
            AppSamples = 0; AllocOps = [decimal]0; AllocNsTotal = [decimal]0; PolicyApplied = 0; PolicyRejected = 0
            AppColumns = $null; Samples = $null; AppWriter = $null; Log = $null
        }
        if ($script:hostTask) { $run.HostPrograms.Add($script:hostSource.Replace('\', '/')) }
        $run.Samples = New-Object IO.StreamWriter -ArgumentList (Join-Path $dir 'samples.csv'), $false, $script:Utf8
        $run.Samples.AutoFlush = $true
        $run.Samples.WriteLine(@(New-MeasurementRecord | ConvertTo-Csv -NoTypeInformation)[0])
        $run.Log = New-Object IO.StreamWriter -ArgumentList (Join-Path $dir 'output.log'), $false, $script:Utf8
        $run.Log.AutoFlush = $true
        $script:run = $run
        Write-RunJson
        Add-Log "[run $id`: recording to measurements\runs\$id]"
    } catch { $script:run = $null; Add-Log "[run recording unavailable: $_]" }
}
function Update-RunStats($record) {
    $run = $script:run
    $run.Rows++
    foreach ($property in $record.PSObject.Properties) {
        if ($null -eq $property.Value -or [string]$property.Value -eq '') { $run.Empty[$property.Name] = 1 + [int]$run.Empty[$property.Name] }
    }
    if ($null -ne $record.guest_used_bytes) {
        $value = [long]$record.guest_used_bytes
        $stats = $run.Used[$run.Phase]
        if (-not $stats) { $stats = @{ N = 0; Sum = [decimal]0; Min = $value; Max = $value }; $run.Used[$run.Phase] = $stats }
        $stats.N++; $stats.Sum += $value
        if ($value -lt $stats.Min) { $stats.Min = $value }
        if ($value -gt $stats.Max) { $stats.Max = $value }
    }
    # CPU statistics count each top sample once (rows repeat it, see guest_cpu_sample_utc).
    if ($run.Phase -eq 'run' -and $record.guest_cpu_sample_utc -and $record.guest_cpu_sample_utc -ne $run.LastCpuTime) {
        $run.LastCpuTime = $record.guest_cpu_sample_utc
        $cpu = [decimal]::Parse($record.guest_cpu_busy_percent, [Globalization.CultureInfo]::InvariantCulture)
        $run.CpuSum += $cpu; $run.CpuCount++
        if ($null -eq $run.CpuMax -or $cpu -gt $run.CpuMax) { $run.CpuMax = $cpu }
    }
}
# "@@M key=value ..." lines printed by the QNX program: kept as the latest sample (UI and samples.csv)
# and written unchanged to app-metrics.csv. They are not shown in the output pane.
function Receive-AppMetric([string]$text) {
    $values = [ordered]@{}; $count = 0
    foreach ($pair in ($text.Trim() -split '\s+')) {
        if ($pair -match '^([a-z][a-z0-9_]{0,40})=([A-Za-z0-9._:+-]{0,40})$') { $values[$matches[1]] = $matches[2]; $count++ }
    }
    if (-not $count) { return }
    $script:app = $values
    foreach ($key in @('alloc_ns_max', 'late_ns_max', 'allocated_bytes')) {
        $number = ConvertTo-Long $values[$key]
        if ($null -ne $number -and ($null -eq $script:appMax[$key] -or $number -gt $script:appMax[$key])) { $script:appMax[$key] = $number }
    }
    $run = $script:run
    if (-not $run) { return }
    $run.AppSamples++
    $ops = ConvertTo-Long $values['alloc_ops']; if ($null -ne $ops) { $run.AllocOps += $ops }
    $total = ConvertTo-Long $values['alloc_ns_total']; if ($null -ne $total) { $run.AllocNsTotal += $total }
    try {
        if (-not $run.AppWriter) {
            $run.AppColumns = @($values.Keys)
            $run.AppWriter = New-Object IO.StreamWriter -ArgumentList (Join-Path $run.Dir 'app-metrics.csv'), $false, $script:Utf8
            $run.AppWriter.AutoFlush = $true
            $run.AppWriter.WriteLine('host_received_utc,' + ($run.AppColumns -join ','))
        }
        $cells = @([datetime]::UtcNow.ToString('o')) + @(foreach ($column in $run.AppColumns) { [string]$values[$column] })
        $run.AppWriter.WriteLine($cells -join ',')
    } catch { Add-Log "[app-metrics.csv failed: $_]" }
}
function Get-RunSummary($run) {
    $used = [ordered]@{}
    foreach ($phase in @('pre', 'run', 'post')) {
        $stats = $run.Used[$phase]
        if ($stats -and $stats.N) { $used[$phase] = [ordered]@{ samples = $stats.N; min = $stats.Min; max = $stats.Max; mean = [math]::Round($stats.Sum / $stats.N, 0) } }
    }
    $rate = $null
    if ($run.GuestSamples -ge 2) {
        $span = ($run.LastGuestTime - $run.FirstGuestTime).TotalSeconds
        if ($span -gt 0) { $rate = [math]::Round(($run.GuestSamples - 1) / $span, 3) }
    }
    $programSeconds = if ($run.ProgramStartUtc -and $run.ProgramEndUtc) { [math]::Round(($run.ProgramEndUtc - $run.ProgramStartUtc).TotalSeconds, 1) } else { $null }
    return [ordered]@{
        schema_version = 2
        run_id = $run.Id
        program = $run.Program
        host_programs = @($run.HostPrograms)
        status = $run.Status
        exit_code = $run.ExitCode
        duration_s = [math]::Round(($run.EndUtc - $run.StartUtc).TotalSeconds, 1)
        program_duration_s = $programSeconds
        rows = $run.Rows
        guest_samples = $run.GuestSamples
        guest_rate_hz = $rate
        guest_target_hz = [math]::Round(1 / $run.Probe.period_s, 3)
        gaps = $run.Gaps
        gap_rule = 'interval between guest samples > 2 x probe period'
        guest_used_bytes = $used
        peak_over_idle_bytes = if ($used.Contains('pre') -and $used.Contains('run')) { $used['run'].max - $used['pre'].mean } else { $null }
        guest_cpu_busy_percent = [ordered]@{
            program_mean = if ($run.CpuCount) { [math]::Round($run.CpuSum / $run.CpuCount, 2) } else { $null }
            program_max = $run.CpuMax
            top_samples = $run.CpuCount
        }
        app = [ordered]@{
            samples = $run.AppSamples
            allocated_bytes_max = $script:appMax['allocated_bytes']
            alloc_ops = $run.AllocOps
            alloc_ns_total = $run.AllocNsTotal
            alloc_ns_max = $script:appMax['alloc_ns_max']
            alloc_ns_mean = if ($run.AllocOps) { [math]::Round($run.AllocNsTotal / $run.AllocOps, 0) } else { $null }
            loop_late_ns_max = $script:appMax['late_ns_max']
        }
        policy = [ordered]@{ applied = $run.PolicyApplied; rejected = $run.PolicyRejected }
        empty_cells = $run.Empty
    }
}
function Format-RunSummary($summary) {
    $lines = @('[run summary] measurements\runs\{0}  status {1}{2}' -f $summary.run_id, $summary.status, $(if ($null -ne $summary.exit_code) { ", exit $($summary.exit_code)" } else { '' }))
    $time = '  time    {0:N1} s' -f $summary.duration_s
    if ($null -ne $summary.program_duration_s) { $time += ' (program {0:N1} s)' -f $summary.program_duration_s }
    $time += ", $($summary.rows) rows"
    if ($null -ne $summary.guest_rate_hz) { $time += ', guest {0:N2} of {1:N2} Hz, {2} gaps' -f $summary.guest_rate_hz, $summary.guest_target_hz, $summary.gaps }
    $lines += $time
    $used = $summary.guest_used_bytes
    if ($used.Contains('run')) {
        $text = '  QNX RAM '
        if ($used.Contains('pre')) { $text += 'idle {0:N0} MiB -> ' -f ($used['pre'].mean / 1MB) }
        $text += 'peak {0:N0} MiB' -f ($used['run'].max / 1MB)
        if ($null -ne $summary.peak_over_idle_bytes) { $text += ' (+{0:N0} MiB)' -f ($summary.peak_over_idle_bytes / 1MB) }
        $lines += $text + (', program mean {0:N0} MiB' -f ($used['run'].mean / 1MB))
    }
    $cpu = $summary.guest_cpu_busy_percent
    if ($null -ne $cpu.program_mean) { $lines += '  QNX CPU program mean {0:N1}%, max {1:N1}%' -f $cpu.program_mean, $cpu.program_max }
    $app = $summary.app
    if ($app.samples) {
        $text = '  app     {0} samples' -f $app.samples
        if ($null -ne $app.allocated_bytes_max) { $text += ', peak {0:N0} MiB allocated' -f ($app.allocated_bytes_max / 1MB) }
        if ($app.alloc_ops) { $text += ', {0:N0} allocs (mean {1:N2} ms, max {2:N2} ms)' -f $app.alloc_ops, ($app.alloc_ns_mean / 1e6), ($app.alloc_ns_max / 1e6) }
        if ($null -ne $app.loop_late_ns_max) { $text += ', loop late max {0:N2} ms' -f ($app.loop_late_ns_max / 1e6) }
        $lines += $text
    }
    if ($summary.policy.applied -or $summary.policy.rejected) { $lines += '  policy  {0} applied, {1} rejected' -f $summary.policy.applied, $summary.policy.rejected }
    $empty = @(foreach ($column in @('guest_used_bytes', 'guest_cpu_busy_percent', 'program_heap_bytes', 'host_resident_bytes', 'app_allocated_bytes')) {
        if ($summary.empty_cells[$column]) { '{0} {1}/{2}' -f $column, $summary.empty_cells[$column], $summary.rows }
    })
    if ($empty.Count) { $lines += '  empty   ' + ($empty -join ', ') }
    return $lines
}
function Complete-Run([string]$status) {
    $run = $script:run
    if (-not $run) { return }
    $run.Status = $status; $run.EndUtc = [datetime]::UtcNow; $run.FinalizeAt = $null
    $summary = Get-RunSummary $run
    try { [IO.File]::WriteAllText((Join-Path $run.Dir 'summary.json'), ($summary | ConvertTo-Json -Depth 6), $script:Utf8) } catch { Add-Log "[run summary not saved: $_]" }
    try { Write-RunJson } catch { Add-Log "[run.json not updated: $_]" }
    foreach ($line in (Format-RunSummary $summary)) { Add-Log $line }
    foreach ($writer in @($run.Samples, $run.AppWriter, $run.Log)) { if ($writer) { try { $writer.Dispose() } catch { } } }
    $script:run = $null
}
function Get-GuestRate {
    $times = $script:guestTimes.ToArray()
    if ($times.Count -lt 3 -or -not $script:guest) { return $null }
    $span = ($times[$times.Count - 1] - $times[0]).TotalSeconds
    if ($span -le 0) { return $null }
    return ($times.Count - 1) / $span
}
function Test-HostInteractive { return [bool]($script:hostTask -and -not $script:hostTask.stopRequested -and -not $script:hostTask.process.HasExited) }
# Lines shown under PROGRAM from the latest "@@M" sample and its maxima (display only).
function Get-AppLines {
    $a = $script:app
    if (-not $a) { return @() }
    $result = @()
    $allocated = ConvertTo-Long $a['allocated_bytes']
    if ($null -ne $allocated) {
        $text = ' app {0:N0} MiB allocated' -f ($allocated / 1MB)
        if ($a.Contains('wave_mib')) { $text += "  wave $($a['wave_mib'])" }
        $result += $text
    }
    if ($a.Contains('policy_seq')) {
        $result += $(if ([string]$a['policy_seq'] -eq '0') { ' policy none (no cap)' }
            elseif ([string]$a['max_ram_mib'] -match '^\d+$') { " policy #$($a['policy_seq']): max $($a['max_ram_mib']) MiB" }
            else { " policy #$($a['policy_seq']): no cap" })
    }
    $parts = @()
    if ($null -ne $script:appMax['alloc_ns_max']) { $parts += 'alloc max {0:N2} ms' -f ($script:appMax['alloc_ns_max'] / 1e6) }
    if ($null -ne $script:appMax['late_ns_max']) { $parts += 'late max {0:N2} ms' -f ($script:appMax['late_ns_max'] / 1e6) }
    if ($parts.Count) { $result += ' ' + ($parts -join '  ') }
    return $result
}
# Bottom status line: what is running, the active run and the achieved guest sampling rate.
function Get-StatusText {
    $parts = New-Object 'System.Collections.Generic.List[string]'
    if ($script:task) {
        $name = if ($script:programSource) { Split-Path -Leaf $script:programSource } else { '' }
        if ($script:task.kind -eq 'interactive') {
            $since = if ($script:run -and $script:run.ProgramStartUtc) { ' {0} s' -f [int][math]::Floor(([datetime]::UtcNow - $script:run.ProgramStartUtc).TotalSeconds) } else { '' }
            $parts.Add("QNX $name$since")
        } elseif ($script:task.kind -eq 'prepare') { $parts.Add("QNX build+upload $name") }
        else { $parts.Add('BUSY') }
    }
    if ($script:hostTask) { $parts.Add('HOST ' + (Split-Path -Leaf $script:hostSource)) }
    if ($script:run) { $parts.Add(('RUN {0} {1} {2} rows' -f $script:run.Id, $script:run.Phase, $script:run.Rows)) }
    if ($script:recording) { $parts.Add('REC ' + (Split-Path -Leaf $script:recordPath)) }
    if (-not (Test-GuestProbeEnabled)) { $parts.Add('guest probe off') }
    else {
        $rate = Get-GuestRate
        $text = if ($null -ne $rate) { 'guest {0:N2}/{1:N2} Hz' -f $rate, (1 / (Get-ProbePeriod)) } else { 'guest waiting' }
        if ($script:run) { $text += " $($script:run.Gaps) gaps" }
        $parts.Add($text)
    }
    $parts.Add('? help')
    return $parts -join ' | '
}
function Show-Help {
    Start-LogSection
    foreach ($line in @(
        '[keys] type a key, then Enter',
        '  <n>        run program n. src: compile, upload and run in QNX. src-host: run on this PC.',
        '             One QNX program and one host program can run at the same time.',
        '  Tab        type into the running program (QNX first, then the host program)',
        '  K, Ctrl+C  stop everything that runs;  KQ stops the QNX program;  KH stops the host program',
        '  T tree   M metrics panel   H pidin details   G free CSV recording   P guest probe on/off',
        '  S SSH command   I start the VM   C connection settings   V hypervisor diagnostics   Q quit',
        '  Up/Down, PgUp/PgDn, End: scroll the output',
        '[runs] each QNX program is recorded in measurements\runs\<id>\: run.json, samples.csv,',
        '       app-metrics.csv, output.log and summary.json (also printed here when it ends)'
    )) { Add-Log $line }
}
function Format-Size($bytes) {
    if ($null -eq $bytes) { return '?' }
    if ($bytes -lt 1MB) { return '{0:N0}K' -f ($bytes / 1KB) }
    return '{0:N1}M' -f ($bytes / 1MB)
}
# Splits a command into "$ ..." lines that fit the metrics column (continuation lines are indented).
function Split-CommandLine([string]$command, [int]$width) {
    if (-not $command) { return @() }
    $room = [math]::Max(8, $width - 3)
    $result = @(); $rest = $command
    while ($rest.Length) {
        $take = $rest.Length
        if ($take -gt $room) { $space = $rest.LastIndexOf(' ', $room); $take = if ($space -gt 0) { $space } else { $room } }   # break at a space when possible
        $result += $(if ($result.Count) { '   ' } else { ' $ ' }) + $rest.Substring(0, $take)
        $rest = $rest.Substring($take).TrimStart()
    }
    return $result
}
function Format-Sparkline($values) {
    $history = @($values)
    if (-not $history.Count) { return $null }
    $low = ($history | Measure-Object -Minimum).Minimum; $high = ($history | Measure-Object -Maximum).Maximum
    $chartLow = [math]::Max(0, [math]::Floor($low / 10) * 10); $chartHigh = [math]::Max($chartLow + 10, [math]::Ceiling($high / 10) * 10)
    $bars = -join @($history | ForEach-Object { [char](0x2581 + [math]::Min(7, [math]::Max(0, [int][math]::Floor(8 * ($_ - $chartLow) / ($chartHigh - $chartLow))))) })
    return @{ Bars = $bars; Low = $chartLow; High = $chartHigh }
}
function Set-GuestStatus([string]$status, [string]$message) {
    if ($script:guestStatus -eq $status) { return }
    $script:guestStatus = $status
    if ($message) { Add-Log $message }
}
# The probe's output is read by .NET on a background thread (OutputDataReceived), and every line is
# queued as a PowerShell event stamped with the time it arrived (TimeGenerated). Sample times
# therefore do not depend on how long one engine iteration takes (VBoxManage, rendering, ...).
function Start-GuestProbeProcess([string]$arguments) {
    $start = New-Object System.Diagnostics.ProcessStartInfo 'ssh.exe', $arguments
    $start.WorkingDirectory = $Root; $start.UseShellExecute = $false; $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true; $start.RedirectStandardError = $true; $start.RedirectStandardInput = $true
    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $start
    $id = 'qnx-probe-' + [guid]::NewGuid().ToString('N')
    Register-ObjectEvent -InputObject $process -EventName OutputDataReceived -SourceIdentifier "$id-out" | Out-Null
    Register-ObjectEvent -InputObject $process -EventName ErrorDataReceived -SourceIdentifier "$id-err" | Out-Null
    if (-not $process.Start()) { throw 'Failed to start ssh.exe' }
    $process.StandardInput.Close()
    $process.BeginOutputReadLine(); $process.BeginErrorReadLine()
    return @{ process = $process; id = $id; outOpen = $true; errOpen = $true; lastError = ''; memoryTime = $null }
}
function Stop-GuestProbe {
    $job = $script:guestProbe
    if ($job) {
        try { if (-not $job.process.HasExited) { $job.process.Kill() } } catch {}
        foreach ($stream in @('out', 'err')) {
            Unregister-Event -SourceIdentifier "$($job.id)-$stream" -ErrorAction SilentlyContinue
            @(Get-Event -SourceIdentifier "$($job.id)-$stream" -ErrorAction SilentlyContinue) | Remove-Event -ErrorAction SilentlyContinue
        }
        $job.process.Dispose()
    }
    $script:guestProbe = $null; $script:guestLines = $null
    $script:guestCpu = [ordered]@{}; $script:guestCpuTime = [datetime]::MinValue
    $script:guestTimes.Clear()
}
function Receive-GuestSample([string[]]$sampleLines, $time) {
    $sample = ConvertFrom-GuestSample $sampleLines
    if (-not $sample) { return }
    if ($time) { $sample.Time = $time }   # arrival of the page counters (see Poll-GuestProbe)
    # Memory arrives twice per second; CPU comes from the continuous top (once per second).
    if (-not $sample.Cores.Count -and $script:guestCpu.Count -and ([datetime]::UtcNow - $script:guestCpuTime).TotalSeconds -lt 5) {
        foreach ($core in $script:guestCpu.Keys) { $sample.Cores[$core] = $script:guestCpu[$core] }
        $sample.CpuMean = Get-CpuMean $sample.Cores; $sample.CpuTime = $script:guestCpuTime
    }
    $script:guest = $sample
    $script:guestTimes.Enqueue($sample.Time)
    while ($script:guestTimes.Count -gt 21) { [void]$script:guestTimes.Dequeue() }
    $run = $script:run
    if ($run) {
        if ($run.LastGuestTime -and ($sample.Time - $run.LastGuestTime).TotalSeconds -gt 2 * (Get-ProbePeriod)) { $run.Gaps++ }
        if (-not $run.FirstGuestTime) { $run.FirstGuestTime = $sample.Time }
        $run.LastGuestTime = $sample.Time; $run.GuestSamples++
    }
    $script:guestHistory.Add($sample.UsedBytes / 1MB)
    while ($script:guestHistory.Count -gt $script:HistoryLimit) { $script:guestHistory.RemoveAt(0) }
    if ($null -ne $sample.CpuMean) {
        $script:cpuHistory.Add([double]$sample.CpuMean)
        while ($script:cpuHistory.Count -gt $script:HistoryLimit) { $script:cpuHistory.RemoveAt(0) }
    }
    $script:program = $null
    if ($script:programRemote) {
        foreach ($candidate in $sample.Programs) { if ($candidate.Name.Length -ge 8 -and $script:programRemote.EndsWith($candidate.Name)) { $script:program = $candidate } }
    }
    if ($script:program) {
        if ($null -ne $script:program.DataBytes -and ($null -eq $script:programPeakData -or $script:program.DataBytes -gt $script:programPeakData)) { $script:programPeakData = $script:program.DataBytes }
        if ($null -eq $script:programPeakHeap -or $script:program.HeapBytes -gt $script:programPeakHeap) { $script:programPeakHeap = $script:program.HeapBytes }
    }
    Write-Measurement
    Set-GuestStatus 'ok' '[guest probe: receiving pidin/top samples over SSH]'
}
function Poll-GuestProbe {
    $job = $script:guestProbe
    foreach ($stream in @('out', 'err')) {
        foreach ($event in @(Get-Event -SourceIdentifier "$($job.id)-$stream" -ErrorAction SilentlyContinue)) {
            Remove-Event -EventIdentifier $event.EventIdentifier
            $value = $event.SourceEventArgs.Data
            if ($null -eq $value) { $job["${stream}Open"] = $false; continue }   # end of the stream
            $time = $event.TimeGenerated.ToUniversalTime()   # when the line arrived
            if ($stream -eq 'err') { if ($value.Trim()) { $job.lastError = $value.Trim() }; continue }
            if ($value.StartsWith('@@CPU ')) {
                $cpu = ConvertFrom-CpuLine $value.Substring(6)
                if ($cpu) { $script:guestCpu[$cpu.Core] = $cpu.Busy; $script:guestCpuTime = $time }
            }
            elseif ($value -eq '@@BEGIN') { $script:guestLines = New-Object 'System.Collections.Generic.List[string]'; $job.memoryTime = $null }
            # Compare with $null explicitly: an empty List is falsy in PowerShell.
            elseif ($value -eq '@@END') {
                if ($null -ne $script:guestLines) { Receive-GuestSample $script:guestLines.ToArray() $(if ($job.memoryTime) { $job.memoryTime } else { $time }) }
                $script:guestLines = $null
            }
            elseif ($null -ne $script:guestLines -and $script:guestLines.Count -lt 500) {
                if ($value.StartsWith('pages_free=')) { $job.memoryTime = $time }   # the RAM figures were read just now
                $script:guestLines.Add($value)
            }
        }
    }
    return ($job.process.HasExited -and -not $job.outOpen -and -not $job.errOpen)
}
function Update-GuestProbe {
    $ready = (Test-GuestProbeEnabled) -and $script:info.VMState -eq 'running' -and $script:address -match '^[a-zA-Z0-9.:-]+$'
    $job = $script:guestProbe
    if ($job -and (-not $ready -or $job.address -ne $script:address)) { Stop-GuestProbe; $job = $null }
    if ($job -and (Poll-GuestProbe)) {
        $code = $job.process.ExitCode; $detail = if ($job.lastError) { ": $($job.lastError)" } else { '' }
        Stop-GuestProbe
        Set-GuestStatus "stopped$code" "[guest probe stopped (exit $code)$detail; retrying in 10 s]"
        $script:guestNextStart = [datetime]::UtcNow.AddSeconds(10)
    } elseif (-not $job -and $ready -and [datetime]::UtcNow -ge $script:guestNextStart) {
        $seconds = Get-ProbePeriod
        $args = "-o BatchMode=yes -o ConnectTimeout=3 -o ServerAliveInterval=5 -o ServerAliveCountMax=2 -o MACs=hmac-sha2-512 -o LogLevel=ERROR -p $($Config.Port) $($Config.User)@$($script:address) $(Quote-WindowsArgument (Get-GuestProbeScript $seconds))"
        $script:guestProbe = Start-GuestProbeProcess $args
        $script:guestProbe.address = $script:address
        $script:guestNextStart = [datetime]::UtcNow.AddSeconds(10)
    }
    # Drop a stale sample so the panel never presents old figures as current.
    $maxAge = [math]::Max(10, 3 * [double]$Config.GuestProbeSeconds + 4)
    if ($script:guest -and ([datetime]::UtcNow - $script:guest.Time).TotalSeconds -gt $maxAge) { $script:guest = $null; $script:program = $null }
}

function ConvertTo-CleanText([string]$value) { return [regex]::Replace($value, '[\x00-\x08\x0B-\x1F\x7F]', '?').Replace("`t", '    ') }
function Get-LogKind([string]$clean) {
    # The output colors of every interface: cmd magenta, err red, host yellow, ok green, text gray.
    if ($clean -match '^\s*(\+|> RUN|> HOST)') { return 'cmd' }
    # Host program lines are yellow; only its errors and a non-zero exit are red.
    if ($clean.StartsWith('host| ')) { if ($clean -match '(?i)^host\| (error|\[process exited: [1-9])') { return 'err' }; return 'host' }
    if ($clean -match '(?i)(error|failed|invalid|unavailable|rejected|exit(ed)?: [1-9])') { return 'err' }
    if ($clean -match '(?i)\[process exited: 0\]|^\[policy\] applied|^\[run summary\]') { return 'ok' }
    return 'text'
}
function Add-Log([string]$line) {
    if ($null -eq $line) { return }
    if ($line -match '^\s*\+') { $script:lastCommandIndex = $lines.Count }
    $clean = if ($script:serveOut -or $script:run) { ConvertTo-CleanText $line } else { $null }
    if ($script:serveOut) { $script:serveOut.Write("@@LOG`t$(Get-LogKind $clean)`t$clean`n") }
    if ($script:run -and $script:run.Log) { try { $script:run.Log.WriteLine([datetime]::UtcNow.ToString('o') + '  ' + $clean) } catch { } }
    $lines.Add($line)
    while ($lines.Count -gt 2000) {
        $lines.RemoveAt(0); $script:latestLogIndex = [math]::Max(0, $script:latestLogIndex - 1)
        if ($null -ne $script:lastCommandIndex) { if ($script:lastCommandIndex -eq 0) { $script:lastCommandIndex = $null } else { $script:lastCommandIndex-- } }
    }
}
function Start-LogSection {
    $script:latestLogIndex = $lines.Count
    $script:lastCommandIndex = $null
    $script:logTop = $null
}
function Quote-WindowsArgument([string]$value) {
    # Preserve quotes and backslashes through Windows' native argument parser.
    return '"' + ($value -replace '(\\*)"', '$1$1\"' -replace '(\\+)$', '$1$1') + '"'
}
function Start-Captured([string]$file, [string]$arguments, [bool]$allowInput = $false, [hashtable]$environment = $null) {
    $start = New-Object System.Diagnostics.ProcessStartInfo
    $start.FileName = $file; $start.Arguments = $arguments
    $start.WorkingDirectory = $Root; $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.RedirectStandardOutput = $true; $start.RedirectStandardError = $true
    $start.RedirectStandardInput = $true
    if ($environment) { foreach ($key in $environment.Keys) { $start.EnvironmentVariables[$key] = [string]$environment[$key] } }
    $process = New-Object System.Diagnostics.Process
    $process.StartInfo = $start
    if (-not $process.Start()) { throw "Failed to start $file" }
    if (-not $allowInput) { $process.StandardInput.Close() }
    # prefix: put in front of every output line (host programs: "host| ").
    $job = @{ process = $process; sample = New-Object 'System.Collections.Generic.List[string]'; input = $allowInput; kind = 'ordinary'; partial = ''; remote = ''; prefix = '' }
    if ($allowInput) {
        $job.outBuffer = New-Object char[] 1024; $job.errBuffer = New-Object char[] 1024
        $job.out = $process.StandardOutput.ReadAsync($job.outBuffer, 0, $job.outBuffer.Length)
        $job.err = $process.StandardError.ReadAsync($job.errBuffer, 0, $job.errBuffer.Length)
    } else { $job.out = $process.StandardOutput.ReadLineAsync(); $job.err = $process.StandardError.ReadLineAsync() }
    return $job
}
function Start-Remote([string]$command) {
    $wrapped = "stty -echo 2>/dev/null; $command"
    $args = "-tt -o BatchMode=yes -o ConnectTimeout=3 -o MACs=hmac-sha2-512 -o LogLevel=ERROR -p $($Config.Port) $($Config.User)@$($script:address) $(Quote-WindowsArgument $wrapped)"
    $job = Start-Captured 'ssh.exe' $args $true
    $job.kind = 'interactive'
    return $job
}
# One complete output line of a task. The QNX program's "@@M" metric lines are recorded, not shown.
function Receive-TaskLine($job, [string]$line) {
    if ($job.kind -eq 'cache-live' -and (Receive-CacheLive $line)) { return }
    if ($job.kind -eq 'interactive') {
        if ($line.StartsWith('@@M ')) { Receive-AppMetric $line.Substring(4); return }
        if ($script:run) {
            if ($line -match '^\[policy\] applied') { $script:run.PolicyApplied++ }
            elseif ($line -match '^\[policy\] rejected') { $script:run.PolicyRejected++ }
        }
    }
    Add-Log ($job.prefix + $line)
}
function Poll-Captured($job) {
    if (-not $job) { return $false }
    foreach ($stream in @('out', 'err')) {
        while ($job[$stream] -and $job[$stream].IsCompleted) {
            $value = $job[$stream].GetAwaiter().GetResult()
            if ($job.input) {
                if ($value -eq 0) { $job[$stream] = $null; break }
                $buffer = if ($stream -eq 'out') { $job.outBuffer } else { $job.errBuffer }
                $chunk = -join $buffer[0..($value - 1)]
                $chunk = $chunk.Replace("`r", '')
                $parts = ($job.partial + $chunk).Split("`n")
                for ($i = 0; $i -lt $parts.Length - 1; $i++) { Receive-TaskLine $job $parts[$i] }
                $job.partial = $parts[$parts.Length - 1]
                if ($stream -eq 'out') { $job.out = $job.process.StandardOutput.ReadAsync($job.outBuffer, 0, $job.outBuffer.Length) }
                else { $job.err = $job.process.StandardError.ReadAsync($job.errBuffer, 0, $job.errBuffer.Length) }
                continue
            }
            if ($null -eq $value) { $job[$stream] = $null; break }
            if ($job.kind -eq 'prepare' -and $value -match '^QNX_PREPARED_PATH=(/tmp/qnx-menu-[0-9a-f]{32})$') { $job.remote = $matches[1] }
            elseif ($job.kind -eq 'prepare' -and $value -match '^QNX_UPLOAD_PATH=(/tmp/qnx-menu-[0-9a-f]{32})$') { $job.uploading = $matches[1] }
            else { Receive-TaskLine $job $value }
            $reader = if ($stream -eq 'out') { $job.process.StandardOutput } else { $job.process.StandardError }
            $job[$stream] = $reader.ReadLineAsync()
        }
    }
    if ($job.process.HasExited -and -not $job.out -and -not $job.err) {
        if ($job.input -and $job.partial) { Receive-TaskLine $job $job.partial; $job.partial = '' }
        $job.exitCode = $job.process.ExitCode
        if ($job.kind -eq 'cache-live') { $script:cacheFinished = $true; $script:cacheExit = $job.exitCode }
        if ($job.kind -ne 'prepare') { Add-Log ($job.prefix + "[process exited: $($job.exitCode)]") }
        $job.process.Dispose()
        return $true
    }
    return $false
}
# Stops the running task (K + Enter, Ctrl+C, or "stop" from a front end).
# - Program running in QNX: first Ctrl+C through the remote terminal (SIGINT), so the wrapper still
#   removes the uploaded binary; if it is still running 3 s later it is forced (see Step-Engine).
# - Forced, or any other task (build/upload, VBoxManage, ssh): the whole local process tree is killed;
#   for a remote program the QNX process is killed too and its binary removed.
function Stop-Task([switch]$Force) {
    $job = $script:task
    if (-not $job) { Add-Log '[nothing is running]'; return }
    if ($job.process.HasExited) { return }
    if (-not $Force -and $job.kind -eq 'interactive' -and -not $job.stopRequested) {
        try {
            $job.process.StandardInput.Write([char]3); $job.process.StandardInput.Flush()
            $job.stopRequested = [datetime]::UtcNow
            Add-Log '[stop: Ctrl+C (SIGINT) sent to the remote program; forced in 3 s if it is still running]'
            return
        } catch { }
    }
    $job.stopped = $true
    $remote = if ($job.kind -eq 'interactive') { $script:programRemote } elseif ($job.kind -eq 'prepare') { [string]$job.uploading } else { '' }
    Stop-ProcessTree $job.process
    Add-Log "[stop: $($job.kind) task terminated (taskkill /T /F /PID $($job.process.Id))]"
    if ($remote -match '^/tmp/qnx-menu-[0-9a-f]{32}$' -and $script:address -match '^[a-zA-Z0-9.:-]+$') {
        # pidin %N keeps only the end of the path, so the process is found by suffix (at least 8 characters).
        $cleanup = 'pidin -F "%a %N" | while read pid name; do case "' + $remote + '" in *"$name") [ ${#name} -ge 8 ] && kill -9 $pid;; esac; done; rm -f ' + $remote
        $start = New-Object Diagnostics.ProcessStartInfo 'ssh.exe', "-o BatchMode=yes -o ConnectTimeout=3 -o MACs=hmac-sha2-512 -o LogLevel=ERROR -p $($Config.Port) $($Config.User)@$($script:address) $(Quote-WindowsArgument $cleanup)"
        $start.UseShellExecute = $false; $start.CreateNoWindow = $true
        [void][Diagnostics.Process]::Start($start)
        Add-Log "+ ssh $($Config.User)@$($script:address) kill -9 <program>; rm -f $remote"
    }
}
# Kills a local process and all its children.
function Stop-ProcessTree($process) {
    # taskkill runs as a plain process: its stderr (e.g. a child that already exited) must not become a PowerShell error.
    $kill = New-Object Diagnostics.ProcessStartInfo 'taskkill.exe', "/T /F /PID $($process.Id)"
    $kill.UseShellExecute = $false; $kill.CreateNoWindow = $true; $kill.RedirectStandardOutput = $true; $kill.RedirectStandardError = $true
    try { $killer = [Diagnostics.Process]::Start($kill); [void]$killer.WaitForExit(5000) } catch { }
    try { if (-not $process.HasExited) { $process.Kill() } } catch { }
}
# Stops the host program (KH, or K/Ctrl+C together with the QNX program). It first closes the
# program's stdin, the agreed "please stop" signal, so a policy can remove its policy file; if it is
# still running 3 s later its process tree is killed (see Step-Engine).
function Stop-HostTask([switch]$Force) {
    $job = $script:hostTask
    if (-not $job -or $job.process.HasExited) { return }
    if ($script:focus -eq 'host') { $script:focus = 'menu'; $script:programInput = '' }
    if (-not $Force -and -not $job.stopRequested) {
        try { $job.process.StandardInput.Close() } catch { }
        $job.stopRequested = [datetime]::UtcNow
        Add-Log '[stop: stdin of the host program closed so it can clean up; forced in 3 s if it is still running]'
        return
    }
    $job.stopped = $true
    Stop-ProcessTree $job.process
    Add-Log "[stop: host program terminated (taskkill /T /F /PID $($job.process.Id))]"
}
function Stop-All {
    if (-not $script:task -and -not $script:hostTask) { Add-Log '[nothing is running]'; return }
    if ($script:task) { Stop-Task }
    if ($script:hostTask) { Stop-HostTask }
}
function Start-Program([string]$path) {
        if ($script:task) { Add-Log '[a command is already running]'; return }
        $relative = $path.Substring($Root.Length + 1)
        if ($relative -match '["\r\n]') { Add-Log '[unsupported source path]'; return }
        Start-LogSection; $script:programSource = $relative
        $script:app = $null; $script:appMax = @{}
        Start-Run $relative
        Add-Log "> RUN $relative"
        $ps = Join-Path $PSHOME 'powershell.exe'
        $args = "-NoProfile -ExecutionPolicy Bypass -File `"$Root\menu.ps1`" -NonInteractive -Prepare -Run `"$relative`""
        $script:task = Start-Captured $ps $args
        $script:task.kind = 'prepare'
}
function Get-PythonCommand {
    if ($Config.Python) { return @{ File = [string]$Config.Python; Arguments = @() } }
    foreach ($name in @('python', 'py')) {
        # Skip the Microsoft Store "python" stub, which only opens the Store.
        $command = @(Get-Command $name -CommandType Application -ErrorAction SilentlyContinue | Where-Object { $_.Source -notmatch '\\WindowsApps\\python' })[0]
        if ($command) { return @{ File = $command.Source; Arguments = $(if ($name -eq 'py') { @('-3') } else { @() }) } }
    }
    return $null
}
# Runs a src-host program on this PC: .py with Python, .ps1 with Windows PowerShell. It gets the
# QNX connection in environment variables, so it can talk to the QNX program over SSH.
function Start-HostProgram([string]$path) {
    if ($script:hostTask) { Add-Log '[a host program is already running; KH stops it]'; return }
    $relative = $path.Substring($Root.Length + 1)
    if ($path -match '["\r\n]') { Add-Log '[unsupported source path]'; return }
    switch ([IO.Path]::GetExtension($path).ToLowerInvariant()) {
        '.py' {
            $python = Get-PythonCommand
            if (-not $python) { Add-Log '[Python not found: install it or set "Python" in qnx.local.json]'; return }
            $file = $python.File; $arguments = (@($python.Arguments) + @('-u', "`"$path`"")) -join ' '
        }
        '.ps1' { $file = Join-Path $PSHOME 'powershell.exe'; $arguments = "-NoProfile -ExecutionPolicy Bypass -File `"$path`"" }
        default { Add-Log '[host programs must be .py or .ps1]'; return }
    }
    $environment = @{
        QNX_HOST = $script:address; QNX_PORT = $Config.Port; QNX_USER = $Config.User
        QNX_SSH_OPTIONS = (@($SshOptions) + @('-o', 'BatchMode=yes')) -join ' '
        QNX_POLICY_FILE = $PolicyFile; QNX_ROOT = $Root
        PYTHONUNBUFFERED = '1'; PYTHONIOENCODING = 'utf-8'
    }
    Add-Log "> HOST $relative  ($([IO.Path]::GetFileName($file)) $arguments)"
    $job = Start-Captured $file $arguments $true $environment
    $job.kind = 'host'; $job.prefix = 'host| '
    $script:hostTask = $job; $script:hostSource = $relative
    if ($script:run -and -not $script:run.HostPrograms.Contains($relative.Replace('\', '/'))) { $script:run.HostPrograms.Add($relative.Replace('\', '/')) }
}
function Start-Action([string]$choice) {
    if ($choice -eq '') { return }
    if ($choice -match '^\d+$') {
        $index = [int]$choice - 1
        if ($index -lt 0 -or $index -ge $script:sources.Count) { Add-Log '[invalid program number]'; return }
        $path = $script:sources[$index].FullName
        if (Test-HostPath $path) { Start-HostProgram $path } else { Start-Program $path }
        return
    }
    switch ($choice.ToUpperInvariant()) {
        'L' {
            if ($script:task -and $script:task.kind -eq 'cache-live') {
                $script:cacheLiveOpen = $true; $script:aiChart = $null; $script:memoryOpen = $true; return
            }
            if ($script:task) { Add-Log '[a command is already running; K stops it]'; return }
            Reset-CacheLive
            $script:cacheLiveOpen = $true; $script:aiChart = $null; $script:memoryOpen = $true
            Start-LogSection
            Add-Log '[LIVE cache demo: isolated QNX/QEMU, five real runs; no SSH needed]'
            $ps = Join-Path $PSHOME 'powershell.exe'
            $script:task = Start-Captured $ps "-NoProfile -ExecutionPolicy Bypass -File `"$Root\scripts\test-cache-memgov.ps1`" -Live"
            $script:task.kind = 'cache-live'
        }
        'A' {
            $script:cacheLiveOpen = $false
            Start-LogSection
            foreach ($line in (& (Join-Path $Root 'scripts/show-ai-status.ps1'))) { Add-Log $line }
            $script:aiChart = @(& (Join-Path $Root 'scripts/show-ai-chart.ps1'))
            $script:memoryOpen = $true
        }
        'Q' { $script:quitting = $true }
        'K' { Stop-All }
        'KQ' { Stop-Task }
        'KH' { if ($script:hostTask) { Stop-HostTask } else { Add-Log '[no host program is running]' } }
        '?' { Show-Help }
        'HELP' { Show-Help }
        'I' {
            if ($script:task) { Add-Log '[a command is already running]'; return }
            if ($script:info.VMState -eq 'running') { Add-Log '[VM is already running]'; return }
            if ($script:info.Backend -eq 'qemu') {
                if (-not $Config.QemuExecutable -or -not (Test-Path -LiteralPath $Config.QemuExecutable)) { Add-Log '[configure QemuExecutable and QemuArguments in qnx.local.json]'; return }
                $launch = @{ FilePath = $Config.QemuExecutable; WindowStyle = 'Hidden'; PassThru = $true }
                if ($Config.QemuArguments) { $launch.ArgumentList = $Config.QemuArguments }
                $qemu = Start-Process @launch
                Start-LogSection; Add-Log "+ QEMU start: $($Config.QemuExecutable) $($Config.QemuArguments)"; Add-Log "[QEMU started: PID $($qemu.Id)]"
                $script:nextDiscovery = [datetime]::MinValue; return
            }
            if (-not (Test-Path $VBox)) { Add-Log '[VirtualBox not found]'; return }
            if ($Config.Vm -match '["\r\n]') { Add-Log '[invalid VM name]'; return }
            Start-LogSection; Add-Log "+ VBoxManage startvm $($Config.Vm) --type gui"
            $script:task = Start-Captured $VBox "startvm `"$($Config.Vm)`" --type gui"
            $script:nextDiscovery = [datetime]::MinValue
        }
        'M' {
            if ($script:cacheLiveOpen) { $script:cacheLiveOpen = $false; return }
            if ($script:serve) { return }   # the front end owns its layout
            if ($null -ne $script:aiChart) { $script:aiChart = $null; return }
            $script:memoryOpen = -not $script:memoryOpen; $script:cache = @{}; [Console]::Clear()
            if ($script:memoryOpen -and [Console]::WindowWidth -lt 100) { Add-Log '[widen terminal to 100 columns to show metrics panel]' }
        }
        'H' {
            Start-LogSection
            if ($script:external) {
                Add-Log "[host view: $($script:external.Source), backend $($script:info.Backend)]"
                Add-Log "[VM host resident: $([math]::Round($script:external.ResidentBytes / 1MB, 1)) MiB]"
                if ($script:external.ConfiguredBytes -gt 0) { Add-Log "[configured guest RAM: $([math]::Round($script:external.ConfiguredBytes / 1MB)) MiB]" }
            } else { Add-Log '[VM host memory unavailable; check the hypervisor and selected VM.]' }
            if ($script:task) { Add-Log '[a command is already running; pidin details skipped]'; return }
            if ($script:address -notmatch '^[a-zA-Z0-9.:-]+$' -or $Config.User -notmatch '^[a-zA-Z0-9_.-]+$') { Add-Log '[guest address unavailable; pidin details skipped]'; return }
            # Guest view: one-off pidin run inside QNX (visibility limited to the SSH user's processes).
            Add-Log "+ ssh $($Config.User)@$($script:address) pidin info; pidin mem"
            $script:task = Start-Captured 'ssh.exe' "-o BatchMode=yes -o ConnectTimeout=3 -o MACs=hmac-sha2-512 -o LogLevel=ERROR -p $($Config.Port) $($Config.User)@$($script:address) `"pidin info; pidin mem`""
        }
        'P' {
            $Config.GuestProbe = -not [bool]$Config.GuestProbe
            $Config | ConvertTo-Json | Set-Content -Encoding UTF8 $ConfigPath
            if ($Config.GuestProbe) { $script:guestNextStart = [datetime]::MinValue; $script:guestStatus = ''; Add-Log '[guest probe ON: pidin/top run inside QNX over one SSH session]' }
            else { Stop-GuestProbe; $script:guest = $null; $script:program = $null; $script:guestStatus = 'off'; Add-Log '[guest probe OFF: host-only measurement, nothing runs inside QNX]' }
        }
        'V' {
            if ($script:task) { Add-Log '[a command is already running]'; return }
            Start-LogSection; Add-Log '[Host hypervisor diagnostics]'
            Add-Log "[VirtualBox: $(if (Test-Path $VBox) { 'installed' } else { 'not found' })]"
            $qemuProcesses = @(Get-Process -Name 'qemu-system-*' -ErrorAction SilentlyContinue)
            Add-Log "[QEMU processes running: $($qemuProcesses.Count)]"
            Add-Log "[Selected backend: $($script:info.Backend); state: $($script:info.VMState)]"
        }
        'T' { $script:treeMode = $true; $script:treeCursor = 0; Refresh-Tree }
        'G' {
            if ($script:recording) { $script:recording = $false; Add-Log "[CSV recording stopped: $($script:recordPath)]" }
            else {
                $dir = Join-Path $Root 'measurements'; New-Item -ItemType Directory -Force -Path $dir | Out-Null
                $script:recordPath = Join-Path $dir ('qnx-metrics-' + [datetime]::UtcNow.ToString('yyyyMMdd-HHmmss') + '-' + [guid]::NewGuid().ToString('N').Substring(0, 8) + '.csv')
                [IO.File]::WriteAllText($script:recordPath, @(New-MeasurementRecord | ConvertTo-Csv -NoTypeInformation)[0] + "`r`n", $script:Utf8)
                $script:recording = $true; Add-Log "[CSV recording started: $($script:recordPath)]"
            }
        }
        'S' {
            if ($script:task) { Add-Log '[a command is already running]'; return }
            if (-not $script:address) { Add-Log '[guest address unavailable]'; return }
            $script:inputMode = 'ssh'
        }
        'C' { $script:configDraft = @{}; $script:inputMode = 'host'; Add-Log '[configure connection in the left panel; Enter keeps the current value]' }
        '[' { $script:page = [math]::Max(0, $script:page - 1) }
        ']' { $script:page++ }
        default { Add-Log '[unknown option]' }
    }
}
function Submit-Input {
    $value = $script:inputText.Trim(); $script:inputText = ''
    switch ($script:inputMode) {
        'command' { Start-Action $value }
        'ssh' {
            if (-not $value) { $script:inputMode = 'command'; return }
            if ($script:task) { Add-Log '[a command is already running]'; $script:inputMode = 'command'; return }
            if ($script:address -notmatch '^[a-zA-Z0-9.:-]+$' -or $Config.User -notmatch '^[a-zA-Z0-9_.-]+$') { Add-Log '[invalid SSH address or username]'; $script:inputMode = 'command'; return }
            Start-LogSection; Add-Log "+ ssh $($Config.User)@$($script:address) $value"
            $script:task = Start-Remote $value
            $script:inputMode = 'command'
        }
        'host' { $script:configDraft.Host = if ($value -eq '-') { '' } elseif ($value) { $value } else { $Config.Host }; $script:inputMode = 'user' }
        'user' { $script:configDraft.User = if ($value) { $value } else { $Config.User }; $script:inputMode = 'port' }
        'port' {
            if ($value -and ($value -notmatch '^\d+$' -or [int]$value -lt 1 -or [int]$value -gt 65535)) { Add-Log '[invalid SSH port]'; return }
            $script:configDraft.Port = if ($value) { [int]$value } else { $Config.Port }; $script:inputMode = 'vm'
        }
        'vm' {
            $script:configDraft.Vm = if ($value) { $value } else { $Config.Vm }
            if ($script:configDraft.User -notmatch '^[a-zA-Z0-9_.-]+$' -or ($script:configDraft.Host -and $script:configDraft.Host -notmatch '^[a-zA-Z0-9.:-]+$')) { Add-Log '[invalid host or SSH user; settings unchanged]'; $script:inputMode = 'command'; return }
            foreach ($key in $script:configDraft.Keys) { $Config[$key] = $script:configDraft[$key] }
            $Config | ConvertTo-Json | Set-Content -Encoding UTF8 $ConfigPath
            $script:inputMode = 'command'; $script:nextDiscovery = [datetime]::MinValue; Add-Log '[connection settings saved]'
        }
    }
}
function Get-PromptText {
    if ($script:treeMode) { return '  Tree: ' }
    switch ($script:inputMode) {
        'host' { '  Host/IP (- for auto): ' } 'user' { '  SSH user: ' }
        'port' { '  SSH port: ' } 'vm' { '  VM name: ' } 'ssh' { '  SSH command: ' } default { '  Select: ' }
    }
}
function Send-TaskInput($job, [string]$text) {
    try {
        if (-not $job -or -not $job.input -or $job.stopRequested -or $job.process.HasExited) { throw 'Program is no longer running.' }
        if ($job.partial) { Receive-TaskLine $job $job.partial; $job.partial = '' }
        $job.process.StandardInput.WriteLine($text)
        $job.process.StandardInput.Flush()
        Add-Log ($job.prefix + '> ' + $text)
        return $true
    } catch { Add-Log "[input error: $_]"; return $false }
}
function Send-ProgramInput([string]$text) { return Send-TaskInput $script:task $text }
function Send-HostInput([string]$text) { return Send-TaskInput $script:hostTask $text }
# Tab: menu -> QNX program -> host program -> menu (skipping what is not running).
function Get-NextFocus {
    $qnx = $script:task -and $script:task.input -and -not $script:treeMode
    $hostProgram = (Test-HostInteractive) -and -not $script:treeMode
    switch ($script:focus) {
        'menu' { if ($qnx) { return 'program' } elseif ($hostProgram) { return 'host' } else { return 'menu' } }
        'program' { if ($hostProgram) { return 'host' } else { return 'menu' } }
        default { return 'menu' }
    }
}
function Invoke-TreeKey([string]$key) {
    $entry = if ($script:treeEntries.Count -gt 0) { $script:treeEntries[$script:treeCursor] } else { $null }
    switch ($key) {
        'enter' {
            if (-not $entry) { return }
            if ($entry.Directory) { $script:treeExpanded[$entry.Path] = -not $entry.Expanded; Refresh-Tree }
            elseif ($entry.Runnable) {
                $script:treeMode = $false
                try { if (Test-HostPath $entry.Path) { Start-HostProgram $entry.Path } else { Start-Program $entry.Path } } catch { Add-Log "[error: $_]" }
            }
            else { Add-Log '[select a C/C++ file in src (runs in QNX) or a .py/.ps1 file in src-host (runs on this PC)]' }
        }
        'up' { $script:treeCursor = [math]::Max(0, $script:treeCursor - 1) }
        'down' { $script:treeCursor = [math]::Min([math]::Max(0, $script:treeEntries.Count - 1), $script:treeCursor + 1) }
        'esc' { $script:treeMode = $false }
        'right' { if ($entry -and $entry.Directory) { $script:treeExpanded[$entry.Path] = $true; Refresh-Tree } }
        'left' { if ($entry -and $entry.Directory) { $script:treeExpanded[$entry.Path] = $false; Refresh-Tree } }
    }
}
function Get-KeyHelp {
    ' KEYS: type a key, then Enter'
    ' A  Saved AI charts (not live)'
    ' L  Run live cache demo (QEMU)'
    if ($null -ne $script:aiChart -or $script:cacheLiveOpen) { ' M  Return to live memory panel' }
    elseif ($script:memoryOpen) { ' M  Hide memory panel' }
    else { ' M  Show memory panel (100+ cols)' }
    ' C  Edit SSH/VM settings'
    if ($Config.GuestProbe) { ' P  Turn QNX sampling OFF' }
    else { ' P  Turn QNX sampling ON' }
    if ($script:recording) { ' G  Stop recording memory CSV' }
    else { ' G  Start recording memory CSV' }
    ' T  Browse source files as a tree'
    ' I  Start configured VM'
    ' H  Show host/QNX memory details'
    ' S  Enter and run an SSH command'
    ' V  Show VM diagnostics'
    ' K  Stop task    Q  Quit dashboard'
    ' PgUp/PgDn: logs | Tab: app input'
}

function Render {
    $width = [Console]::WindowWidth; $height = [Console]::WindowHeight
    if ($width -lt 70 -or $height -lt 28) {
        [Console]::SetCursorPosition(0, 0); [Console]::Write('Expand terminal: 70+ columns, 28+ rows. Q + Enter quits.'.PadRight([math]::Max(1, $width - 1)).Substring(0, [math]::Max(1, $width - 1)))
        $script:cache = @{}; return
    }
    $showMemory = $script:memoryOpen -and $width -ge 100
    $leftWidth = if ($showMemory) { [math]::Min(42, [math]::Max(34, [int]($width * 0.30))) } else { [math]::Min(60, [math]::Max(38, [int]($width * 0.46))) }
    $middleWidth = if ($showMemory) { [math]::Min(60, [math]::Max(32, [int]($width * 0.35))) } else { 0 }   # room for the command lines
    $rightWidth = $width - $leftWidth - 4 - $(if ($showMemory) { $middleWidth + 3 } else { 0 })
    $state = if ($script:info.VMState) { $script:info.VMState.ToUpperInvariant() } else { 'UNKNOWN' }
    $guest = if ($script:address) { $script:address } else { 'not detected' }
    $busy = $script:task -or $script:hostTask
    $left = New-Object 'System.Collections.Generic.List[string]'
    $g = $script:guest
    $memoryColor = if ($g -and $g.UsedPercent -ge 90) { [ConsoleColor]::Red } elseif ($g -and $g.UsedPercent -ge 75) { [ConsoleColor]::Yellow } else { [ConsoleColor]::Cyan }
    if ($height -ge 38) {
        foreach ($item in @('    ___  _   _ __  __','   / _ \| \ | |\ \/ /','  | | | |  \| | \  /','  | |_| | |\  | /  \','   \__\_\_| \_|/_/\_\')) { $left.Add($item) }
    }
    foreach ($item in @('  CONTROL CENTER',"  TARGET  $($Config.Vm)  |  $state","  ADDRESS $guest",'  ----------------------------------------')) { $left.Add($item) }
    if ($g) { $left.Add(('  QNX RAM  {0:N0}/{1:N0} MiB  {2:N0}%' -f ($g.UsedBytes / 1MB), ($g.TotalBytes / 1MB), $g.UsedPercent)) }
    elseif (-not (Test-GuestProbeEnabled)) { $left.Add('  QNX RAM  probe off (P)') }
    else { $left.Add('  QNX RAM  waiting for pidin...') }
    if ($script:external) { $left.Add(('  VM HOST  {0:N0} MiB resident' -f ($script:external.ResidentBytes / 1MB))) } else { $left.Add('  VM HOST  unavailable') }
    $cpuText = if ($g -and $null -ne $g.CpuMean) { '  CPU {0:N1}%' -f $g.CpuMean } else { '' }
    $left.Add(('  Backend: {0}{1}' -f $script:info.Backend, $cpuText))
    $left.Add('  ----------------------------------------')
    if ($script:treeMode) { $left.Add('  SRC TREE  Up/Down Enter Esc') } elseif ($busy) { $left.Add('  PROGRAMS  [BUSY] K/Ctrl+C: stop') } else { $left.Add('  PROGRAMS  [READY] (number + Enter)') }
    $keyHelp = @(Get-KeyHelp)
    # Reserve footer, page navigation, prompt and the final console row.
    $pageSize = [math]::Max(1, $height - $left.Count - $keyHelp.Count - 3)
    $maxPage = [math]::Max(0, [math]::Ceiling($script:sources.Count / $pageSize) - 1)
    $script:maxPage = $maxPage
    $script:page = [math]::Min($script:page, $maxPage)
    if ($script:treeMode) {
        $treeStart = [math]::Max(0, $script:treeCursor - $pageSize + 1)
        for ($i = $treeStart; $i -lt [math]::Min($script:treeEntries.Count, $treeStart + $pageSize); $i++) {
            $entry = $script:treeEntries[$i]; $pointer = if ($i -eq $script:treeCursor) { '>' } else { ' ' }
            $icon = if ($entry.Directory) { if ($entry.Expanded) { '[-]' } else { '[+]' } } else { '   ' }
            $left.Add(($pointer + ' ' + ('  ' * $entry.Depth) + $icon + ' ' + $entry.Name))
        }
        if ($script:treeEntries.Count -eq 0) { $left.Add('  The src folder is empty') }
    } else {
        for ($i = $script:page * $pageSize; $i -lt [math]::Min($script:sources.Count, ($script:page + 1) * $pageSize); $i++) {
            $relative = $script:sources[$i].FullName.Substring($Root.Length + 1)
            $left.Add(('  {0}. {1}' -f ($i + 1), $relative))
        }
    }
    while ($left.Count -lt $height - $keyHelp.Count - 3) { $left.Add('') }
    if ($script:treeMode) { $left.Add('  Up/Down move  Enter open  Esc back') } else { $left.Add("  Page $($script:page + 1)/$($maxPage + 1)  <-/-> programs") }
    foreach ($helpLine in $keyHelp) { $left.Add($helpLine) }
    $prompt = Get-PromptText
    $availableInput = [math]::Max(1, $leftWidth - $prompt.Length)
    $visibleInput = if ($script:inputText.Length -gt $availableInput) { $script:inputText.Substring($script:inputText.Length - $availableInput) } else { $script:inputText }
    $left.Add($prompt + $visibleInput)
    $middle = New-Object 'System.Collections.Generic.List[string]'
    if ($showMemory -and $script:cacheLiveOpen) {
        foreach ($chartLine in (Get-CacheLiveLines)) { $middle.Add($chartLine) }
    } elseif ($showMemory -and $null -ne $script:aiChart) {
        foreach ($chartLine in $script:aiChart) { $middle.Add($chartLine) }
    } elseif ($showMemory) {
        # Guest view: what QNX itself reports (pidin/top over SSH).
        $addCommand = { param([string]$command) foreach ($commandLine in (Split-CommandLine $command ($middleWidth - 3))) { $middle.Add($commandLine) } }
        $middle.Add(' QNX GUEST  pidin/top via SSH')
        $middle.Add($(if ($script:recording) { ' [REC] CSV recording active' } else { ' -----------------------------' }))
        if (-not (Test-GuestProbeEnabled)) { $middle.Add(' Probe OFF: host-only mode'); $middle.Add(' P + Enter to enable') }
        elseif ($g) {
            & $addCommand "ssh $($Config.User)@$($script:address)  (1 session, every $([double]$Config.GuestProbeSeconds) s)"
            $middle.Add((' RAM {0:N0}/{1:N0} MiB  {2:N1}%' -f ($g.UsedBytes / 1MB), ($g.TotalBytes / 1MB), $g.UsedPercent))
            & $addCommand "$($GuestCommands.Ram)  (pages x getconf PAGESIZE)"
            $filled = [int][math]::Round($g.UsedPercent * 0.26)
            $middle.Add(' [' + ('#' * $filled) + ('-' * (26 - $filled)) + ']')
            $middle.Add((' Visible procs {0}  threads {1}' -f $g.Processes, $g.Threads))
            & $addCommand $GuestCommands.Procs
            if ($g.Cores.Count) { $middle.Add(' CPU ' + (@($g.Cores.GetEnumerator() | ForEach-Object { '{0}:{1:N1}%' -f $_.Key, $_.Value }) -join ' ')); & $addCommand "$($GuestCommands.Cpu)  (busy = 100 - idle per CPU)" }
            # 26 columns of 2 samples each (highest of the pair): about 26 s at 2 Hz.
            $recent = @($script:guestHistory.ToArray() | Select-Object -Last 52)
            $pairs = New-Object 'System.Collections.Generic.List[double]'
            for ($end = $recent.Count; $end -gt 0; $end -= 2) { $pairs.Insert(0, [math]::Max($recent[[math]::Max(0, $end - 2)], $recent[$end - 1])) }
            $trend = Format-Sparkline $pairs.ToArray()
            if ($trend) { $middle.Add(' ' + $trend.Bars); $middle.Add((' used {0:N0}..{1:N0} MiB -> now' -f $trend.Low, $trend.High)) }
        } else { $middle.Add(' Waiting for guest sample...') }
        if ($script:programRemote) {
            $middle.Add(' PROGRAM (pidin mem)')
            if ($script:program) {
                & $addCommand ($GuestCommands.Program -f $script:program.Pid)
                $middle.Add((' pid {0}' -f $script:program.Pid))
                $middle.Add((' data {0}  heap {1}' -f (Format-Size $script:program.DataBytes), (Format-Size $script:program.HeapBytes)))
                $middle.Add((' peak data {0}  heap {1}' -f (Format-Size $script:programPeakData), (Format-Size $script:programPeakHeap)))
            } elseif (Test-GuestProbeEnabled) { $middle.Add(' waiting for pidin...') }
            else { $middle.Add(' needs guest probe (P)') }
            foreach ($appLine in @(Get-AppLines)) { $middle.Add($appLine) }
        }
        $middle.Add('')
        # Host view: what the hypervisor process costs on Windows (nothing runs in QNX).
        $middle.Add(' VM HOST  hypervisor process')
        $middle.Add(' -----------------------------')
        if ($script:external) {
            $middle.Add((' Resident {0:N0} MiB' -f ($script:external.ResidentBytes / 1MB)))
            if ($null -ne $script:baselineUsed -and $null -ne $script:currentUsed) {
                $middle.Add((' Since start {0:+0;-0;0}  peak {1:N0} MiB' -f (($script:currentUsed - $script:baselineUsed) / 1MB), ($script:peakUsed / 1MB)))
            }
            & $addCommand (Get-HostMetricCommand $script:info)
        } else { $middle.Add(' Unavailable') }
        $middle.Add($(if ($script:recording) { ' G stop CSV  P guest probe' } else { ' G record CSV  P guest probe' }))
        $middle.Add('')
        $middle.Add(' AI / CACHE  A + Enter: results')
        $middle.Add(' AI control: not connected')
        $middle.Add(' Saved benchmarks + offline AI')
    }
    $wrapped = New-Object 'System.Collections.Generic.List[object]'
    $latestWrapped = 0; $entryIndex = 0; $commandStart = $null; $commandEnd = $null
    foreach ($entry in $lines) {
        if ($entryIndex -eq $script:latestLogIndex) { $latestWrapped = $wrapped.Count }
        $isLastCommand = $null -ne $script:lastCommandIndex -and $entryIndex -eq $script:lastCommandIndex
        if ($isLastCommand) { $commandStart = $wrapped.Count }
        $entryIndex++
        $clean = [regex]::Replace($entry, '[\x00-\x08\x0B-\x1F\x7F]', '?').Replace("`t", '    ')
        $entryColor = $script:LogColors[(Get-LogKind $clean)]
        if ($clean.Length -eq 0) { $wrapped.Add(@{ Text = ''; Color = $entryColor }); continue }
        for ($pos = 0; $pos -lt $clean.Length; $pos += $rightWidth) { $wrapped.Add(@{ Text = $clean.Substring($pos, [math]::Min($rightWidth, $clean.Length - $pos)); Color = $entryColor }) }
        if ($isLastCommand) { $commandEnd = $wrapped.Count }
    }
    if ($script:task -and $script:task.input -and $script:task.partial -and -not $script:task.partial.StartsWith('@@')) {
        $partial = [regex]::Replace($script:task.partial, '[\x00-\x1F\x7F]', '?')
        for ($pos = 0; $pos -lt $partial.Length; $pos += $rightWidth) { $wrapped.Add(@{ Text = $partial.Substring($pos, [math]::Min($rightWidth, $partial.Length - $pos)); Color = [ConsoleColor]::White }) }
    }
    # Input line for the QNX program and/or the host program (Tab selects which one gets it).
    $hasProgramInput = ($script:task -and $script:task.input) -or (Test-HostInteractive)
    $typing = $script:focus -in @('program', 'host')
    $inputRowCount = if ($hasProgramInput) { 1 } else { 0 }
    $commandRows = if ($null -ne $commandEnd) { $commandEnd - $commandStart } else { 0 }
    # Keep at least one output line visible; unusually tall commands remain in scrollback.
    $canPin = $commandRows -gt 0 -and $commandRows -le ($height - 5 - $inputRowCount)
    $pinnedRows = if ($canPin) { $commandRows + 1 } else { 0 }
    $liveFloor = if ($canPin) { $commandEnd } else { $latestWrapped }
    $script:logMaxTop = [math]::Max($liveFloor, $wrapped.Count - ($height - 3 - $pinnedRows - $inputRowCount))
    if ($null -eq $script:logTop) { $logStart = $script:logMaxTop }
    else { $script:logTop = [math]::Max(0, [math]::Min($script:logTop, $script:logMaxTop)); $logStart = $script:logTop }
    $pin = $canPin -and ($null -eq $script:logTop -or $logStart -ge $commandEnd)
    for ($row = 0; $row -lt $height - 1; $row++) {
        $leftText = if ($row -lt $left.Count) { $left[$row] } else { '' }
        if ($leftText.Length -gt $leftWidth) { $leftText = $leftText.Substring(0, $leftWidth - 1) + '~' }
        $rightEntry = $null
        if ($row -ge 2 -and -not ($hasProgramInput -and $row -eq $height - 2)) {
            if ($pin -and $row -lt (2 + $commandRows)) { $rightEntry = $wrapped[$commandStart + $row - 2] }
            elseif (-not $pin -or $row -gt (2 + $commandRows)) {
                $offset = if ($pin) { $row - 3 - $commandRows } else { $row - 2 }
                if (($logStart + $offset) -ge 0 -and ($logStart + $offset) -lt $wrapped.Count) { $rightEntry = $wrapped[$logStart + $offset] }
            }
        }
        $rightText = if ($row -eq 0) { if ($null -eq $script:logTop) { ' OUTPUT [LIVE]   Up/PgUp: history' } else { ' OUTPUT [PAUSED] End: live' } } elseif ($row -eq 1) { '-' * [math]::Min($rightWidth, 40) } elseif ($hasProgramInput -and $row -eq $height - 2) {
            $inputPrefix = switch ($script:focus) { 'program' { ' QNX INPUT > ' } 'host' { ' HOST INPUT > ' } default { ' [Tab] input > ' } }
            $room = [math]::Max(1, $rightWidth - $inputPrefix.Length)
            $tail = if ($script:programInput.Length -gt $room) { $script:programInput.Substring($script:programInput.Length - $room) } else { $script:programInput }
            $inputPrefix + $tail
        } elseif ($rightEntry) { $rightEntry.Text } else { '' }
        if ($rightText.Length -gt $rightWidth) { $rightText = $rightText.Substring(0, $rightWidth) }
        $leftColor = if ($row -lt 6) { [ConsoleColor]::Cyan }
            elseif ($row -eq 6) { if ($state -eq 'RUNNING') { [ConsoleColor]::Green } else { [ConsoleColor]::Yellow } }
            elseif ($row -eq 7) { [ConsoleColor]::Gray }
            elseif ($row -in @(8, 12)) { [ConsoleColor]::DarkGray }
            elseif ($row -in @(9, 10)) { $memoryColor }
            elseif ($row -eq 13) { [ConsoleColor]::Cyan }
            elseif ($leftText -match '^> ') { [ConsoleColor]::Cyan }
            elseif ($leftText -match '^  \d+\.') { [ConsoleColor]::White }
            elseif ($leftText -match '^\s+(I VM|T Tree|Q Quit|Select:|Host/IP|SSH user|SSH port|SSH command|VM name)') { [ConsoleColor]::Cyan }
            else { [ConsoleColor]::Gray }
        $rightColor = if ($row -lt 2 -or ($hasProgramInput -and $row -eq $height - 2)) { [ConsoleColor]::Cyan } elseif ($rightEntry) { $rightEntry.Color } else { [ConsoleColor]::Gray }
        $middleText = if ($showMemory -and $row -lt $middle.Count) { $middle[$row] } else { '' }
        if ($middleText.Length -gt $middleWidth -and $showMemory) { $middleText = $middleText.Substring(0, $middleWidth - 1) + '~' }
        $middleColor = if ($middleText -match '\[REC\]') { [ConsoleColor]::Red } elseif ($middleText -match '^ (\$ |  )') { [ConsoleColor]::DarkGray } elseif ($middleText -match '^ (QNX GUEST|VM HOST|PROGRAM)') { [ConsoleColor]::Cyan } elseif ($middleText -match '^ \[#') { $memoryColor } elseif ($middleText -match '[\u2581-\u2588]') { $memoryColor } else { [ConsoleColor]::Gray }
        if ($null -ne $script:aiChart) {
            $middleColor = if ($middleText -match '^ AI   ') { [ConsoleColor]::Cyan }
                elseif ($middleText -match '^ Last ') { [ConsoleColor]::Yellow }
                elseif ($middleText -match '^ Mean ') { [ConsoleColor]::Green }
                elseif ($middleText -match '^ (MEMORY|LATENCY)') { [ConsoleColor]::White }
                else { [ConsoleColor]::Gray }
        }
        $text = "$leftColor|$middleColor|$rightColor|" + $leftText.PadRight($leftWidth) + ' | ' + $(if ($showMemory) { $middleText.PadRight($middleWidth) + ' | ' } else { '' }) + $rightText.PadRight($rightWidth)
        if (-not $script:cache.ContainsKey($row) -or $script:cache[$row] -ne $text) {
            [Console]::SetCursorPosition(0, $row)
            [Console]::ForegroundColor = $leftColor
            [Console]::Write($leftText.PadRight($leftWidth))
            [Console]::ForegroundColor = [ConsoleColor]::DarkGray; [Console]::Write(' | ')
            if ($showMemory) { [Console]::ForegroundColor = $middleColor; [Console]::Write($middleText.PadRight($middleWidth)); [Console]::ForegroundColor = [ConsoleColor]::DarkGray; [Console]::Write(' | ') }
            [Console]::ForegroundColor = $rightColor
            [Console]::Write($rightText.PadRight($rightWidth)); $script:cache[$row] = $text
        }
    }
    # Status line on the last row (width - 1 characters, so the console does not scroll).
    $status = ' ' + (Get-StatusText)
    $status = if ($status.Length -gt $width - 1) { $status.Substring(0, $width - 1) } else { $status.PadRight($width - 1) }
    if ($script:cache['status'] -ne $status) {
        [Console]::SetCursorPosition(0, $height - 1); [Console]::ForegroundColor = [ConsoleColor]::DarkGray
        [Console]::Write($status); $script:cache['status'] = $status
    }
    [Console]::ResetColor()
    if ($typing -and $hasProgramInput) {
        $rightStart = $leftWidth + 3 + $(if ($showMemory) { $middleWidth + 3 } else { 0 })
        [Console]::SetCursorPosition([math]::Min($width - 2, $rightStart + $rightText.Length), $height - 2)
    } else {
        $cursorRow = [math]::Min($height - 2, $left.Count - 1)
        [Console]::SetCursorPosition([math]::Min($leftWidth - 1, ($prompt + $visibleInput).Length), $cursorRow)
    }
}

# One engine iteration: discovery, task output, host sampling, CSV and the guest probe.
function Step-Engine {
    $now = [datetime]::UtcNow
    if ($now -ge $script:nextDiscovery) {
        $script:info = Get-VmInfo; $script:sources = @(Get-Sources) + @(Get-HostSources)
        $targetKey = "$($script:info.Backend)|$($Config.Vm)|$($script:info.ProcessId)"
        # Address detection without a configured Host (VirtualBox guest properties, then the ARP
        # table) takes about 1 s, so a detected address is reused for 60 s.
        $addressKey = "$targetKey|$($script:info.VMState)|$($Config.Host)"
        if ($Config.Host -or $addressKey -ne $script:addressKey -or -not $script:address -or $now -ge $script:nextAddressCheck) {
            $script:address = Get-GuestAddress $script:info; $script:addressKey = $addressKey
            $script:nextAddressCheck = $now.AddSeconds(60)
        }
        if ($targetKey -ne $script:historyTarget) {
            $script:historyTarget = $targetKey; $script:memoryHistory.Clear(); $script:baselineUsed = $null; $script:peakUsed = $null; $script:currentUsed = $null; $script:lastUsedChange = $null; $script:external = $null; $script:lastSample = $null
            Stop-GuestProbe; $script:guest = $null; $script:guestHistory.Clear(); $script:cpuHistory.Clear(); $script:guestNextStart = [datetime]::MinValue
        }
        if ($script:treeMode) { Refresh-Tree }
        $script:nextDiscovery = $now.AddSeconds(5)
    }
    # Forced 3 s after Ctrl+C, unless it has exited and only its last output is still being read.
    if ($script:task -and $script:task.stopRequested -and -not $script:task.stopped -and -not $script:task.process.HasExited -and ([datetime]::UtcNow - $script:task.stopRequested).TotalSeconds -gt 3) {
        Add-Log '[stop: the program ignored Ctrl+C; forcing it]'; try { Stop-Task -Force } catch { Add-Log "[error: $_]"; $script:task.stopped = $true }
    }
    if ($script:task -and (Poll-Captured $script:task)) {
        $finished = $script:task; $script:task = $null; $script:nextDiscovery = [datetime]::MinValue
        if ($finished.kind -eq 'prepare') {
            if ($finished.stopped) { Add-Log '[build/upload stopped]'; Complete-Run 'stopped' }
            elseif ($finished.exitCode -eq 0 -and $finished.remote) {
                $remote = $finished.remote
                $command = Get-RemoteRunCommand $remote
                Add-Log "+ ssh -tt $($Config.User)@$($script:address) $command"
                $script:task = Start-Remote $command
                $script:programRemote = $remote; $script:program = $null; $script:programPeakData = $null; $script:programPeakHeap = $null
                if ($script:run) { $script:run.Phase = 'run'; $script:run.ProgramStartUtc = [datetime]::UtcNow }
            } else {
                Add-Log "[build or transfer failed: $($finished.exitCode)]"
                if ($script:run) { $script:run.ExitCode = $finished.exitCode }
                Complete-Run 'build_failed'
            }
        } elseif ($finished.kind -eq 'interactive') {
            if ($script:focus -eq 'program') { $script:focus = 'menu'; $script:programInput = '' }
            if ($script:programRemote -and $null -ne $script:programPeakData) { Add-Log "[program memory peak (pidin): data $(Format-Size $script:programPeakData), heap $(Format-Size $script:programPeakHeap)]" }
            $script:programRemote = ''; $script:program = $null; $script:app = $null
            # The run keeps recording for 3 s (phase post), so the release of the memory is measured too.
            if ($script:run) {
                $script:run.Phase = 'post'; $script:run.ProgramEndUtc = [datetime]::UtcNow; $script:run.ExitCode = $finished.exitCode
                $script:run.Status = if ($finished.stopRequested -or $finished.stopped) { 'stopped' } elseif ($finished.exitCode -eq 0) { 'completed' } else { 'failed' }
                $script:run.FinalizeAt = [datetime]::UtcNow.AddSeconds(3)
            }
        }
    }
    if ($script:run -and $script:run.FinalizeAt -and [datetime]::UtcNow -ge $script:run.FinalizeAt) { Complete-Run $script:run.Status }
    # Host program: forced 3 s after its stdin was closed; removed from the slot when it exits.
    if ($script:hostTask -and $script:hostTask.stopRequested -and -not $script:hostTask.stopped -and -not $script:hostTask.process.HasExited -and ([datetime]::UtcNow - $script:hostTask.stopRequested).TotalSeconds -gt 3) {
        Add-Log '[stop: the host program is still running; forcing it]'; try { Stop-HostTask -Force } catch { Add-Log "[error: $_]"; $script:hostTask.stopped = $true }
    }
    if ($script:hostTask -and (Poll-Captured $script:hostTask)) {
        $script:hostTask = $null; $script:hostSource = ''
        if ($script:focus -eq 'host') { $script:focus = 'menu'; $script:programInput = '' }
    }
    if ($now -ge $script:nextProbe) {
        $script:nextProbe = $now.AddMilliseconds(500)   # host sampling and CSV rows at 2 Hz
        try { $script:external = Get-ExternalMetrics $script:info } catch { $script:external = $null }
        if ($script:external) {
            $used = [long]$script:external.ResidentBytes
            $script:lastUsedChange = if ($null -eq $script:currentUsed) { $null } else { $used - $script:currentUsed }
            $script:currentUsed = $used
            if ($null -eq $script:baselineUsed) { $script:baselineUsed = $used }
            if ($null -eq $script:peakUsed -or $used -gt $script:peakUsed) { $script:peakUsed = $used }
            $script:memoryHistory.Add($used / 1MB)
            while ($script:memoryHistory.Count -gt $script:HistoryLimit) { $script:memoryHistory.RemoveAt(0) }
            $script:lastSample = [datetime]::UtcNow
        }
        if (-not $script:guest) { Write-Measurement }   # host-only rows; with a live guest sample, rows follow the QNX samples
    }
    if ($script:lastSample -and ([datetime]::UtcNow - $script:lastSample).TotalSeconds -gt 8) { $script:external = $null; $script:lastSample = $null }
    Update-GuestProbe
}

# --- Serve mode: the protocol spoken with the compiled front ends ---
# stdout: "@@LOG<TAB>kind<TAB>text" lines and "@@FRAME" ... "@@END" blocks of "key<TAB>value" lines.
# stdin:  "submit<TAB>text", "escape", "program<TAB>text" (QNX program input), "hostinput<TAB>text"
#         (host program input), "tree<TAB>up|down|left|right|enter|esc", "stop" (stop everything), "quit".
# Add-Field $b key value [value...]: one line, values separated by tabs.
function Add-Field($builder, [string]$key) {
    [void]$builder.Append($key)
    foreach ($value in $args) { [void]$builder.Append("`t").Append((ConvertTo-CleanText ([string]$value))) }
    [void]$builder.Append("`n")
}
function Format-Series($values) {
    $inv = [Globalization.CultureInfo]::InvariantCulture
    return [string]::Join(' ', [string[]]@(foreach ($value in $values) { $value.ToString('0.0', $inv) }))
}
function Get-ServeFrame {
    $inv = [Globalization.CultureInfo]::InvariantCulture
    $b = New-Object Text.StringBuilder
    Add-Field $b 'target' $Config.Vm
    Add-Field $b 'state' $(if ($script:info.VMState) { $script:info.VMState.ToUpperInvariant() } else { 'UNKNOWN' })
    Add-Field $b 'address' $script:address
    Add-Field $b 'backend' $script:info.Backend
    Add-Field $b 'busy' $(if ($script:task -or $script:hostTask) { 1 } else { 0 })   # Ctrl+C stops (1) or quits (0)
    Add-Field $b 'host_interactive' $(if (Test-HostInteractive) { 1 } else { 0 })
    Add-Field $b 'status' (Get-StatusText)
    Add-Field $b 'probe' $(if (Test-GuestProbeEnabled) { 1 } else { 0 })
    Add-Field $b 'recording' $(if ($script:recording) { 1 } else { 0 })
    Add-Field $b 'mode' $script:inputMode
    Add-Field $b 'prompt' (Get-PromptText)
    $interactive = $script:task -and $script:task.input
    Add-Field $b 'interactive' $(if ($interactive) { 1 } else { 0 })
    if ($interactive -and $script:task.partial -and -not $script:task.partial.StartsWith('@@')) { Add-Field $b 'partial' $script:task.partial }
    $g = $script:guest
    if ($g) {
        Add-Field $b 'guest_used' ($g.UsedBytes / 1MB).ToString('0.0', $inv)
        Add-Field $b 'guest_total' ($g.TotalBytes / 1MB).ToString('0.0', $inv)
        Add-Field $b 'guest_pct' ([double]$g.UsedPercent).ToString('0.0', $inv)
        Add-Field $b 'guest_procs' $g.Processes
        Add-Field $b 'guest_threads' $g.Threads
        if ($null -ne $g.CpuMean) { Add-Field $b 'guest_cpu' ([double]$g.CpuMean).ToString('0.0', $inv) }
        foreach ($core in $g.Cores.GetEnumerator()) { Add-Field $b 'core' $core.Key ([double]$core.Value).ToString('0.0', $inv) }
        Add-Field $b 'hist' (Format-Series $script:guestHistory)
        Add-Field $b 'hist_cpu' (Format-Series $script:cpuHistory)
    }
    if ($script:programRemote) {
        Add-Field $b 'program_active' 1
        if ($script:program) {
            Add-Field $b 'program_pid' $script:program.Pid
            Add-Field $b 'program_data' (Format-Size $script:program.DataBytes)
            Add-Field $b 'program_heap' (Format-Size $script:program.HeapBytes)
            Add-Field $b 'program_peak_data' (Format-Size $script:programPeakData)
            Add-Field $b 'program_peak_heap' (Format-Size $script:programPeakHeap)
        }
        foreach ($appLine in @(Get-AppLines)) { Add-Field $b 'app_line' $appLine }
        if ($script:cacheLiveOpen) { foreach ($cacheLine in @(Get-CacheLiveLines)) { Add-Field $b 'app_line' $cacheLine } }
    }
    if ($script:external) {
        Add-Field $b 'host_resident' ($script:external.ResidentBytes / 1MB).ToString('0.0', $inv)
        if ($null -ne $script:baselineUsed -and $null -ne $script:currentUsed) {
            Add-Field $b 'host_delta' (($script:currentUsed - $script:baselineUsed) / 1MB).ToString('0.0', $inv)
            Add-Field $b 'host_peak' ($script:peakUsed / 1MB).ToString('0.0', $inv)
        }
        Add-Field $b 'host_source' $script:external.Source
        Add-Field $b 'hist_host' (Format-Series $script:memoryHistory)
    }
    # The exact commands behind each metric (shown under each section).
    Add-Field $b 'cmd_ssh' "ssh $($Config.User)@$($script:address)  (1 session, every $([double]$Config.GuestProbeSeconds) s)"
    Add-Field $b 'cmd_ram' "$($GuestCommands.Ram)  (pages x getconf PAGESIZE)"
    Add-Field $b 'cmd_procs' $GuestCommands.Procs
    Add-Field $b 'cmd_cpu' "$($GuestCommands.Cpu)  (busy = 100 - idle per CPU)"
    Add-Field $b 'cmd_program' ($GuestCommands.Program -f $(if ($script:program) { $script:program.Pid } else { '<pid>' }))
    Add-Field $b 'cmd_host' (Get-HostMetricCommand $script:info)
    Add-Field $b 'tree' $(if ($script:treeMode) { 1 } else { 0 })
    if ($script:treeMode) {
        Add-Field $b 'tree_cursor' $script:treeCursor
        foreach ($entry in $script:treeEntries) { Add-Field $b 'node' $entry.Depth $(if ($entry.Directory) { 1 } else { 0 }) $(if ($entry.Expanded) { 1 } else { 0 }) $entry.Name }
    }
    foreach ($source in $script:sources) { Add-Field $b 'src' $source.FullName.Substring($Root.Length + 1) }
    return $b.ToString()
}
function Invoke-ServeCommand([string]$line) {
    $parts = $line.Split([char[]]@([char]9), 2)
    $argument = if ($parts.Count -gt 1) { $parts[1] } else { '' }
    try {   # a failing command is logged; it must never stop the engine
        switch ($parts[0]) {
            'submit' { $script:inputText = $argument; Submit-Input }
            'escape' { $script:inputText = ''; $script:inputMode = 'command' }
            'program' { $null = Send-ProgramInput $argument }
            'hostinput' { $null = Send-HostInput $argument }
            'tree' { Invoke-TreeKey $argument }
            'quit' { $script:quitting = $true }
            'stop' { Stop-All }
        }
    } catch { Add-Log "[error: $_]"; $script:inputMode = 'command' }
}
function Start-Serve {
    $stdin = New-Object IO.StreamReader([Console]::OpenStandardInput(), (New-Object Text.UTF8Encoding($false)))
    $pending = $stdin.ReadLineAsync()
    $lastFrame = ''
    while (-not $script:quitting) {
        $null = Step-Engine
        while ($pending.IsCompleted) {
            $command = $pending.GetAwaiter().GetResult()
            if ($null -eq $command) { $script:quitting = $true; break }   # the front end closed the pipe
            $null = Invoke-ServeCommand $command
            $pending = $stdin.ReadLineAsync()
        }
        $frame = Get-ServeFrame
        if ($frame -ne $lastFrame) { $script:serveOut.Write("@@FRAME`n$frame@@END`n"); $lastFrame = $frame }
        Start-Sleep -Milliseconds 100
    }
}

try {
    if ($script:serve) {
        $script:serveOut = New-Object IO.StreamWriter([Console]::OpenStandardOutput(), (New-Object Text.UTF8Encoding($false)))
        $script:serveOut.AutoFlush = $true
    } else {
        $script:originalOutputEncoding = [Console]::OutputEncoding
        [Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)   # the OEM code page lacks the trend characters
        [Console]::TreatControlCAsInput = $true   # Ctrl+C stops the running task instead of killing the dashboard
        [Console]::Clear()
    }
    Add-Log '[dashboard started]'
    Add-Log '[host view: VirtualBox VBoxManage metrics / QEMU process working set]'
    if (Test-GuestProbeEnabled) { Add-Log '[guest view: pidin/top inside QNX over one SSH session; P toggles it off]' }
    else { Add-Log '[guest view OFF (host-only mode); press P then Enter to enable]' }
    $script:quitting = $false
    if ($script:serve) { Start-Serve; return }
    if ([Console]::WindowWidth -lt 100) { Add-Log '[widen terminal to 100 columns to show metrics panel]' }
    while (-not $script:quitting) {
        Step-Engine
        Render
        while ([Console]::KeyAvailable) {
            $key = [Console]::ReadKey($true)
            if ($key.Key -eq 'C' -and ($key.Modifiers -band [ConsoleModifiers]::Control)) {
                if ($script:task -or $script:hostTask) { try { Stop-All } catch { Add-Log "[error: $_]" } } else { $script:quitting = $true }   # Ctrl+C: stop what runs, or quit when idle
                continue
            }
            if ($key.Key -eq 'Tab') {
                $script:focus = Get-NextFocus
                if ($script:focus -ne 'menu') { $script:logTop = $null }
            }
            elseif ($script:focus -in @('program', 'host')) {
                if ($key.Key -eq 'Enter') {
                    $sent = if ($script:focus -eq 'host') { Send-HostInput $script:programInput } else { Send-ProgramInput $script:programInput }
                    if ($sent) { $script:logTop = $null } else { $script:focus = 'menu' }
                    $script:programInput = ''
                }
                elseif ($key.Key -eq 'Backspace' -and $script:programInput.Length -gt 0) { $script:programInput = $script:programInput.Substring(0, $script:programInput.Length - 1) }
                elseif (-not [char]::IsControl($key.KeyChar) -and $script:programInput.Length -lt 2048) { $script:programInput += $key.KeyChar }
            }
            elseif ($script:treeMode) {
                $treeKey = @{ Enter = 'enter'; UpArrow = 'up'; DownArrow = 'down'; Escape = 'esc'; RightArrow = 'right'; LeftArrow = 'left' }[[string]$key.Key]
                if ($treeKey) { Invoke-TreeKey $treeKey }
            }
            elseif ($key.Key -eq 'Enter') { try { Submit-Input } catch { Add-Log "[error: $_]"; $script:inputMode = 'command' } }
            elseif ($key.Key -eq 'UpArrow') {
                if ($null -eq $script:logTop) { $script:logTop = $script:logMaxTop }
                $script:logTop = [math]::Max(0, $script:logTop - 1)
            }
            elseif ($key.Key -eq 'DownArrow' -and $null -ne $script:logTop) {
                if ($script:logTop -ge $script:logMaxTop - 1) { $script:logTop = $null }
                else { $script:logTop++ }
            }
            elseif ($key.Key -eq 'PageUp') {
                if ($null -eq $script:logTop) { $script:logTop = $script:logMaxTop }
                $script:logTop = [math]::Max(0, $script:logTop - [math]::Max(1, [Console]::WindowHeight - 4))
            }
            elseif ($key.Key -eq 'PageDown' -and $null -ne $script:logTop) {
                $script:logTop += [math]::Max(1, [Console]::WindowHeight - 4)
                if ($script:logTop -ge $script:logMaxTop) { $script:logTop = $null }
            }
            elseif ($key.Key -eq 'End') { $script:logTop = $null }
            elseif ($key.Key -eq 'LeftArrow' -and $script:inputMode -eq 'command') { $script:page = [math]::Max(0, $script:page - 1) }
            elseif ($key.Key -eq 'RightArrow' -and $script:inputMode -eq 'command') { $script:page = [math]::Min($script:maxPage, $script:page + 1) }
            elseif ($key.Key -eq 'Backspace' -and $script:inputText.Length -gt 0) { $script:inputText = $script:inputText.Substring(0, $script:inputText.Length - 1) }
            elseif ($key.Key -eq 'Escape') { $script:inputText = ''; $script:inputMode = 'command' }
            elseif (-not [char]::IsControl($key.KeyChar) -and $script:inputText.Length -lt 2048) { $script:inputText += $key.KeyChar }
        }
        Start-Sleep -Milliseconds 100
    }
} finally {
    # Closing with a program still running in QNX: stop it there and remove its binary.
    if ($script:task -and $script:task.kind -eq 'interactive' -and -not $script:task.process.HasExited) { try { Stop-Task -Force } catch { } }
    # A host program first gets its stdin closed so it can clean up (a policy removes its file).
    if ($script:hostTask -and -not $script:hostTask.process.HasExited) {
        try { $script:hostTask.process.StandardInput.Close() } catch { }
        try { if (-not $script:hostTask.process.WaitForExit(2500)) { Stop-ProcessTree $script:hostTask.process } } catch { }
    }
    foreach ($job in @($script:task, $script:hostTask)) { if ($job) { try { if (-not $job.process.HasExited) { $job.process.Kill() }; $job.process.Dispose() } catch { } } }
    if ($script:run) { try { Complete-Run $(if ($script:run.Status -eq 'running') { 'interrupted' } else { $script:run.Status }) } catch { } }
    Stop-GuestProbe
    if (-not $script:serve) {
        [Console]::ResetColor(); [Console]::Clear()
        if ($script:originalOutputEncoding) { [Console]::OutputEncoding = $script:originalOutputEncoding }
        [Console]::TreatControlCAsInput = $false
    }
}
