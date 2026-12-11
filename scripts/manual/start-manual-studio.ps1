param([switch]$NoBuild, [switch]$NoApi, [switch]$Observe, [switch]$NoBrowser,
      [switch]$Shell, [string]$SessionFile, [string]$PythonExe, [string]$Model,
      [ValidateRange(1024,65535)][int]$HttpPort=8765,
      [ValidateRange(1,86400)][int]$DurationSeconds)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
if (!$Shell -and !$NoBuild) {
    Build-Studio -Root $repo -Binary memgov-studio
}
if (!$Shell -and !$NoApi -and !$env:OPENAI_API_KEY) {
    $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY', 'User')
}
$options = @('--http-port', $HttpPort)
if ($SessionFile) { $options += @('--session', $SessionFile) }
if ($Model) { $options += @('--model', $Model) }
if ($NoApi) { $options += '--no-api' }
if ($Observe) { $options += '--observe' }
if ($NoBrowser) { $options += '--no-browser' }
if ($Shell) { $options += '--shell' }
if ($DurationSeconds) { $options += @('--duration', $DurationSeconds) }
& $PythonExe (Join-Path $PSScriptRoot 'manual_studio.py') @options
exit $LASTEXITCODE
