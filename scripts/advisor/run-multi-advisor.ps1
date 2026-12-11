param([switch]$NoApi, [switch]$FaultDrill, [switch]$NoBuild, [switch]$NoBrowser,
      [string]$Model, [string]$PythonExe)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
if (!$NoBuild) { Build-AdvisorTools -Root $repo -Qnx }
if (!$NoApi -and !$FaultDrill) {
    Import-AdvisorKey
    if (!$env:OPENAI_API_KEY) { throw 'Set OPENAI_API_KEY or use -NoApi / -FaultDrill.' }
}
$options = @()
if ($NoApi) { $options += '--no-api' }
if ($FaultDrill) { $options += '--fault-drill' }
if ($NoBrowser) { $options += '--no-browser' }
if ($Model) { $options += @('--model',$Model) }
& $PythonExe (Join-Path $PSScriptRoot 'run-multi-advisor.py') @options
exit $LASTEXITCODE
