param([ValidateSet('single','multi')][string]$Apps='multi',
      [switch]$NoApi, [switch]$NoBuild, [switch]$NoBrowser,
      [ValidateRange(1,10)][int]$Repeats=3, [uint32]$Seed=42,
      [ValidateRange(1500,10000)][int]$Requests=1750,
      [ValidateSet('steady','burst','ramp')][string]$Pattern='steady',
      [ValidateRange(60,180)][int]$Seconds=60,
      [ValidateRange(0,3600)][int]$SoakSeconds=600,
      [ValidateSet('steady','burst','pressure')][string[]]$Profiles=@('steady','burst','pressure'),
      [string]$Model, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
if ($SoakSeconds -gt 0 -and $SoakSeconds -lt 60) { throw 'SoakSeconds must be 0 or 60..3600.' }
$modes = if ($NoApi) { 2 } else { 3 }
$duration = if ($Apps -eq 'multi') { $modes * ($Repeats * $Seconds * $Profiles.Count + $SoakSeconds) } else { $modes * $Repeats * $Requests * 0.06 }
$powerOptions = @()
if ($duration -ge 600) { $powerOptions += '--require-ac' }
& $PythonExe (Join-Path $repo 'host/power_activity.py') @powerOptions
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if (!$NoBuild) {
    $campaignApiKey = $env:OPENAI_API_KEY
    Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
    try {
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-shadow-evaluator.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts/build-qnx.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally { $env:OPENAI_API_KEY = $campaignApiKey }
}
if (!$NoApi) {
    Import-AdvisorKey
    if (!$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY or use -NoApi.' }
}
$options = @('--apps',$Apps,'--repeats',$Repeats,'--seed',$Seed,'--requests',$Requests,'--pattern',$Pattern,
             '--seconds',$Seconds,'--soak-seconds',$SoakSeconds,'--profiles') + $Profiles
if ($NoApi) { $options += '--no-api' }
if ($NoBrowser) { $options += '--no-browser' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $PSScriptRoot 'benchmark-advisor.py') @options
exit $LASTEXITCODE
