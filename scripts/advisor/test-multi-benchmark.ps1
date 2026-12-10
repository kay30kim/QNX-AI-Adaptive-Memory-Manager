param([string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
& $PythonExe (Join-Path $repo 'tests/test_multi_benchmark.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $PythonExe (Join-Path $repo 'tests/test_multi_advisor.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $PythonExe (Join-Path $repo 'tests/test_power_activity.py')
exit $LASTEXITCODE
