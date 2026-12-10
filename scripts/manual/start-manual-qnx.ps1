param([switch]$BuildOnly, [switch]$NoBuild, [switch]$Headless, [switch]$Stop,
      [ValidateRange(1024,65535)][int]$Port=2222,
      [ValidateRange(512,8192)][int]$RamMiB=1024,
      [string]$Identity, [string]$SessionFile, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe -or !(Test-Path -LiteralPath $PythonExe)) {
    $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source
}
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
