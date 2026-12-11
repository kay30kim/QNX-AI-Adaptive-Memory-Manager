param([string]$PythonExe, [switch]$Live)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$options = @()
if ($Live) { $options += '--live' }
& $PythonExe (Join-Path $PSScriptRoot 'test-cache-memgov.py') @options
exit $LASTEXITCODE

