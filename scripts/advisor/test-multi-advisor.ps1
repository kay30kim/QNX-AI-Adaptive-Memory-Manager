param([switch]$Qnx, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe) { $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source }
& $PythonExe (Join-Path $repo 'tests/test_multi_advisor.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($Qnx) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'run-multi-advisor.ps1') -FaultDrill -NoBrowser -PythonExe $PythonExe
    exit $LASTEXITCODE
}
