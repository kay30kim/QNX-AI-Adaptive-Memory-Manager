param([string]$LogPath)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
. (Join-Path $repo 'menus/cache-live.ps1')
function Require($value, $message) { if (!$value) { throw $message } }
Reset-CacheLive
Require ((Get-CacheLiveLines) -join "`n" -match 'Waiting for live samples') 'No data must show waiting.'
$base = '@@CACHE state=complete managed=0 connected=0 requested=16777216 capacity=16777216 owned=8388608 peak=8388608 hits=10 misses=190 completed=200 total=200 released=0 sequence=0123456789abcdef checksum=12345'
Receive-CacheLive 'BEGIN_baseline' | Out-Null
Receive-CacheLive $base | Out-Null
Require ($script:cacheBaseline.peak -eq 8388608) 'Capture a completed baseline.'
Receive-CacheLive 'BEGIN_budget' | Out-Null
Require ($null -eq $script:cacheLive) 'New runs must clear old samples.'
$managed = $base.Replace('managed=0 connected=0','managed=1 connected=1').Replace('capacity=16777216','capacity=4194304').Replace('owned=8388608 peak=8388608','owned=2097152 peak=4194304')
Receive-CacheLive ($managed.Replace('state=complete','state=running')) | Out-Null
Require (((Get-CacheLiveLines) -join "`n") -match 'awaiting same work') 'No savings comparison before completion.'
$script:cacheReceived = [datetime]::UtcNow.AddSeconds(-5)
Require (((Get-CacheLiveLines) -join "`n") -match 'STALE') 'Stale data must be marked.'
Receive-CacheLive $managed | Out-Null
Require (((Get-CacheLiveLines) -join "`n") -match 'Same work/results: VERIFIED') 'Compare matching completed work.'
Require ((Format-CacheBar 4 16) -eq ('[' + (([string][char]0x2588) * 4) + '............]')) 'Bar has proportional fill.'
Receive-CacheLive ($managed.Replace('checksum=12345','checksum=999')) | Out-Null
Require (((Get-CacheLiveLines) -join "`n") -notmatch 'Same work/results: VERIFIED') 'Do not compare mismatched results.'
$before = $script:cacheLive
Receive-CacheLive ($managed.Replace('capacity=4194304','capacity=999999999999999999999999')) | Out-Null
Require ($script:cacheLive -eq $before) 'Malformed overflow must not replace a valid sample.'
Receive-CacheLive ($managed.Replace('connected=1','connected=0')) | Out-Null
Require (((Get-CacheLiveLines) -join "`n") -match 'fallback') 'Disconnected must not look connected.'
Reset-CacheLive
Require ($null -eq $script:cacheBaseline) 'New demo must clear previous baseline.'
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseFile((Join-Path $repo 'menus/dashboard.ps1'), [ref]$null, [ref]$errors)
Require (!$errors) 'Dashboard parses.'
foreach ($name in @('Receive-TaskLine','Start-Action')) {
    $fn = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -eq $name }, $true)
    Invoke-Expression $fn.Extent.Text
}
function Start-LogSection {}
function Add-Log($line) {}
function Start-Captured($file, $arguments) { $script:launchArgs = $arguments; return @{kind='ordinary'} }
$Root = $repo
$script:task = $null
Start-Action 'L'
Require ($script:task.kind -eq 'cache-live' -and $script:launchArgs -match '-Live' -and $script:cacheLiveOpen) 'L launches the real live runner.'
Receive-TaskLine $script:task 'BEGIN_baseline'
Receive-TaskLine $script:task $base
Require ($script:cacheLive.completed -eq 200) 'Runner output reaches panel state.'
Start-Action 'M'
Require (!$script:cacheLiveOpen) 'M returns to memory panel.'
Write-Output 'PASS: live parsing, bars, stale state, safe comparison, reset, fallback and dashboard routing.'
if ($LogPath) {
    Reset-CacheLive
    $count = 0
    $capacities = @{}
    foreach ($line in Get-Content -LiteralPath $LogPath) {
        Receive-CacheLive $line | Out-Null
        if ($line.StartsWith('@@CACHE ') -and $script:cacheLive) {
            $count++; $capacities[[string]$script:cacheLive.capacity] = $true
        }
    }
    Require ($count -ge 50 -and $capacities.Count -ge 3) 'Actual QNX stream must update at several capacities.'
    Require ($script:cacheLive.state -eq 'complete' -and !$script:cacheLive.connected) 'Actual stream finishes in disconnected fallback.'
    Require (((Get-CacheLiveLines) -join "`n") -match 'Same work/results: VERIFIED') 'Actual baseline and managed results match.'
    Write-Output "PASS: replayed $count real QNX samples through the live panel."
}
