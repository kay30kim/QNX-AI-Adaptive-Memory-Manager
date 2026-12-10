param([switch]$NoApi, [switch]$FaultDrill, [switch]$NoBuild, [int]$Seconds=60,
      [int]$MaxApiRequests=1, [string]$Model, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe) { $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source }
if (!$NoBuild) {
    $liveApiKey = $env:OPENAI_API_KEY
    Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
    try {
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-shadow-evaluator.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally { $env:OPENAI_API_KEY = $liveApiKey }
}
if (!$NoApi -and !$FaultDrill) {
    if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','User') }
    if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','Machine') }
    if (!$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY or use -NoApi / -FaultDrill.' }
}
$options = @('--seconds', $Seconds, '--max-api-requests', $MaxApiRequests)
if ($NoApi) { $options += '--no-api' }
if ($FaultDrill) { $options += '--fault-drill' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $PSScriptRoot 'run-live-advisor.py') @options
exit $LASTEXITCODE
