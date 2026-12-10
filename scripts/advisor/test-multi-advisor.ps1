param([switch]$Qnx, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
& $PythonExe (Join-Path $repo 'tests/test_multi_advisor.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($Qnx) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'run-multi-advisor.ps1') -FaultDrill -NoBrowser -PythonExe $PythonExe
    exit $LASTEXITCODE
}
