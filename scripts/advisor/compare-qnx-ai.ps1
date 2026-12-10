param(
    [string]$StreamPath,
    [switch]$CaptureQnx,
    [double]$AtSeconds = 20,
    [switch]$NoApi,
    [string]$PythonExe,
    [string]$Model,
    [switch]$NoBuild
)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
if ([bool]$StreamPath -eq [bool]$CaptureQnx) { throw 'Choose -CaptureQnx OR -StreamPath <stream.ndjson/session directory>.' }
if (!$PythonExe) { $PythonExe = $env:QNX_PYTHON }
$runtimeFile = Join-Path $repo '.build/python-runtime.txt'
if (!$PythonExe -and (Test-Path $runtimeFile)) {
    $saved = (Get-Content $runtimeFile -Raw).Trim()
    if (Test-Path -LiteralPath $saved) { $PythonExe = $saved }
}
if (!$PythonExe) {
    $candidate = Get-Command python.exe,python3.exe -ErrorAction SilentlyContinue | Where-Object { $_.Source -notlike '*Microsoft\WindowsApps*' } | Select-Object -First 1
    if ($candidate) { $PythonExe = $candidate.Source }
}
if (!$PythonExe) { throw 'Python 3.10+ is required. Pass -PythonExe <python.exe> or set QNX_PYTHON.' }
if (!$NoBuild) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-shadow-evaluator.ps1')
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if ($CaptureQnx) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
}
if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','User') }
if (!$env:OPENAI_API_KEY) { $env:OPENAI_API_KEY = [Environment]::GetEnvironmentVariable('OPENAI_API_KEY','Machine') }
if (!$NoApi -and !$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY with scripts/advisor/set-openai-key.ps1, or use -NoApi.' }
$options = @('--at-seconds', $AtSeconds.ToString([Globalization.CultureInfo]::InvariantCulture))
if ($CaptureQnx) { $options += '--capture-qnx' } else { $options += @('--stream',$StreamPath) }
if ($NoApi) { $options += '--no-api' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $repo 'host/qnx_shadow_compare.py') @options
exit $LASTEXITCODE
