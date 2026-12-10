param([string]$PythonExe, [string]$Model, [string]$Observation, [string]$SolverPlan)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
$PythonExe = Resolve-ProjectPython -Root $repo -PythonExe $PythonExe
Import-AdvisorKey
$options = @()
if ($Model) { $options += @('--model', $Model) }
if ($Observation) { $options += @('--observation', $Observation) }
if ($SolverPlan) { $options += @('--solver-plan', $SolverPlan) }
& $PythonExe (Join-Path $repo 'host/openai_shadow.py') @options
exit $LASTEXITCODE
