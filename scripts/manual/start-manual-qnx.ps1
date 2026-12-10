param([switch]$BuildOnly, [switch]$NoBuild, [switch]$Headless, [switch]$Stop,
      [ValidateRange(1024,65535)][int]$Port=2222,
      [ValidateRange(512,8192)][int]$RamMiB=1024,
      [string]$Identity, [string]$SessionFile, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
if (!$Stop -and !$NoBuild) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
$options = @('--port', $Port, '--ram-mib', $RamMiB)
if ($BuildOnly) { $options += '--build-only' }
if ($Headless) { $options += '--headless' }
if ($Stop) { $options += '--stop' }
if ($Identity) { $options += @('--identity', $Identity) }
if ($SessionFile) { $options += @('--session-file', $SessionFile) }
& $PythonExe (Join-Path $PSScriptRoot 'manual_qnx.py') @options
exit $LASTEXITCODE
