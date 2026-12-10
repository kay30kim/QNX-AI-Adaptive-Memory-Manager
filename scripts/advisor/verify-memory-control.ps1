param([string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
& $PythonExe (Join-Path $repo 'host/power_activity.py') --require-ac
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $PythonExe (Join-Path $PSScriptRoot 'verify-memory-control.py')
exit $LASTEXITCODE
