param([switch]$NoApi, [switch]$NoBuild, [switch]$NoBrowser, [ValidateRange(1,10)][int]$Repeats=3,
      [ValidateRange(1500,10000)][int]$Requests=1750, [uint32]$Seed=42,
      [ValidateSet('steady','burst','ramp')][string]$Pattern='steady', [string]$Model, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe) { $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source }
if (!$NoBuild) {
    $benchmarkApiKey = $env:OPENAI_API_KEY
    Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
    try {
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-shadow-evaluator.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally { $env:OPENAI_API_KEY = $benchmarkApiKey }
}
if (!$NoApi) {
    if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','User') }
    if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','Machine') }
    if (!$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY or use -NoApi for rules/solver comparison.' }
}
$options = @('--repeats',$Repeats,'--requests',$Requests,'--seed',$Seed,'--pattern',$Pattern)
if ($NoApi) { $options += '--no-api' }
if ($NoBrowser) { $options += '--no-browser' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $PSScriptRoot 'benchmark-live-advisor.py') @options
exit $LASTEXITCODE
