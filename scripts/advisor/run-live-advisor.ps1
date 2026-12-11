param([switch]$NoApi, [switch]$FaultDrill, [switch]$NoBuild, [int]$Seconds=60,
      [int]$MaxApiRequests=1, [string]$Model, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
if (!$NoBuild) { Build-AdvisorTools -Root $repo -Qnx }
if (!$NoApi -and !$FaultDrill) {
    Import-AdvisorKey
    if (!$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY or use -NoApi / -FaultDrill.' }
}
$options = @('--seconds', $Seconds, '--max-api-requests', $MaxApiRequests)
if ($NoApi) { $options += '--no-api' }
if ($FaultDrill) { $options += '--fault-drill' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $PSScriptRoot 'run-live-advisor.py') @options
exit $LASTEXITCODE
