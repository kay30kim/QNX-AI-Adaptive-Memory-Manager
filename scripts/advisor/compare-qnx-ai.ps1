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
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
if (!$NoBuild) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-shadow-evaluator.ps1')
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    if ($CaptureQnx) {
        & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $repo 'scripts\build-qnx.ps1')
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    }
}
Import-AdvisorKey
if (!$NoApi -and !$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY with scripts/advisor/set-openai-key.ps1, or use -NoApi.' }
$options = @('--at-seconds', $AtSeconds.ToString([Globalization.CultureInfo]::InvariantCulture))
if ($CaptureQnx) { $options += '--capture-qnx' } else { $options += @('--stream',$StreamPath) }
if ($NoApi) { $options += '--no-api' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $repo 'host/qnx_shadow_compare.py') @options
exit $LASTEXITCODE
