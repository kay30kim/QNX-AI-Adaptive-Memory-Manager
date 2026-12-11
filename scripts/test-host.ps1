# PC unit tests: no QNX guest or real API calls. -Rust also tests PC Studio.
param([string]$PythonExe, [switch]$Rust)
$ErrorActionPreference = 'Stop'
$repo = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
& $PythonExe -m unittest discover -s (Join-Path $repo 'tests') -p 'test_*.py'
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
if ($Rust) { Build-Studio -Root $repo -Test }
