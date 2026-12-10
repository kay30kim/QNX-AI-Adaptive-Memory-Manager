param([string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe) { $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source }
& $PythonExe (Join-Path $repo 'tests/test_multi_benchmark.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $PythonExe (Join-Path $repo 'tests/test_multi_advisor.py')
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
& $PythonExe (Join-Path $repo 'tests/test_power_activity.py')
exit $LASTEXITCODE
