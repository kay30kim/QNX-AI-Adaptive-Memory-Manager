param([switch]$NoApi, [switch]$FaultDrill, [switch]$NoBuild, [int]$Seconds=60,
      [int]$MaxApiRequests=1, [string]$Model, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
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
    Import-AdvisorKey
    if (!$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY or use -NoApi / -FaultDrill.' }
}
$options = @('--seconds', $Seconds, '--max-api-requests', $MaxApiRequests)
if ($NoApi) { $options += '--no-api' }
if ($FaultDrill) { $options += '--fault-drill' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $PSScriptRoot 'run-live-advisor.py') @options
exit $LASTEXITCODE
