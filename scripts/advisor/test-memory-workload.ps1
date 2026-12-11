param([string]$PythonExe, [string]$HostAddress)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
$options = @()
if ($HostAddress) { $options = @('--host', $HostAddress) }
& $PythonExe (Join-Path $PSScriptRoot 'test-memory-workload.py') @options
exit $LASTEXITCODE
