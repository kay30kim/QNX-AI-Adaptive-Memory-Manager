param([string]$PythonExe, [switch]$Qnx)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
& $PythonExe (Join-Path $repo 'tests/test_live_advisor.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $PythonExe (Join-Path $repo 'tests/test_qemu_serial.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($Qnx) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'run-live-advisor.ps1') -FaultDrill -PythonExe $PythonExe -Seconds 45
    exit $LASTEXITCODE
}
