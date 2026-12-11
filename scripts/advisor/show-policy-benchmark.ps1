param([Alias('Run')][string]$Results, [switch]$NoBrowser, [ValidateRange(0,65535)][int]$Port=0, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
$options = @('--port',$Port)
if ($Results) { $options += @('--run',$Results) }
if ($NoBrowser) { $options += '--no-browser' }
$viewerApiKey = $env:OPENAI_API_KEY
Remove-Item Env:OPENAI_API_KEY -ErrorAction SilentlyContinue
try {
    & $PythonExe (Join-Path $PSScriptRoot 'show-policy-benchmark.py') @options
    exit $LASTEXITCODE
} finally { $env:OPENAI_API_KEY = $viewerApiKey }
