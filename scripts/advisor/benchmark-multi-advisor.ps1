param([switch]$NoApi, [switch]$NoBuild, [switch]$NoBrowser,
      [ValidateRange(1,10)][int]$Repeats=3, [ValidateRange(60,180)][int]$Seconds=60,
      [ValidateRange(0,3600)][int]$SoakSeconds=600,
      [ValidateSet('steady','burst','pressure')][string[]]$Profiles=@('steady','burst','pressure'),
      [uint32]$Seed=42, [string]$Model, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe) { $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source }
$campaignModes = if ($NoApi) { 2 } else { 3 }
$campaignSeconds = $campaignModes * ($Repeats * $Seconds * $Profiles.Count + $SoakSeconds)
$powerOptions = @()
if ($campaignSeconds -ge 600) { $powerOptions += '--require-ac' }
& $PythonExe (Join-Path $repo 'host/power_activity.py') @powerOptions
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if (!$NoBuild) {
    $campaignApiKey = $env:OPENAI_API_KEY
    Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
    try {
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-shadow-evaluator.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally { $env:OPENAI_API_KEY = $campaignApiKey }
}
if (!$NoApi) {
    if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','User') }
    if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','Machine') }
    if (!$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY or use -NoApi.' }
}
$options = @('--repeats',$Repeats,'--seconds',$Seconds,'--soak-seconds',$SoakSeconds,'--seed',$Seed)
if ($NoApi) { $options += '--no-api' }
if ($NoBrowser) { $options += '--no-browser' }
if ($Model) { $options += @('--model',$Model) }
$options += '--profiles'
$options += $Profiles
& $PythonExe (Join-Path $PSScriptRoot 'benchmark-multi-advisor.py') @options
exit $LASTEXITCODE
