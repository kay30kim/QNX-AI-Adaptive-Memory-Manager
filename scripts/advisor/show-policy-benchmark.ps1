param([string]$Results, [switch]$NoBrowser, [ValidateRange(0,65535)][int]$Port=0, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
if (!$PythonExe -and (Test-Path (Join-Path $repo '.build/python-runtime.txt'))) {
    $PythonExe = (Get-Content (Join-Path $repo '.build/python-runtime.txt') -Raw).Trim()
}
if (!$PythonExe) { $PythonExe = (Get-Command python.exe -ErrorAction Stop).Source }
$options = @('--port',$Port)
if ($Results) { $options += @('--run',$Results) }
if ($NoBrowser) { $options += '--no-browser' }
$viewerApiKey = $env:OPENAI_API_KEY
Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
try {
    & $PythonExe (Join-Path $PSScriptRoot 'show-policy-benchmark.py') @options
    exit $LASTEXITCODE
} finally { $env:OPENAI_API_KEY = $viewerApiKey }
