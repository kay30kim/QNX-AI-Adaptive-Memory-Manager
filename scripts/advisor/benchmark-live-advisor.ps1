param([switch]$NoApi, [switch]$NoBuild, [switch]$NoBrowser, [ValidateRange(1,10)][int]$Repeats=3,
      [ValidateRange(1500,10000)][int]$Requests=1750, [uint32]$Seed=42,
      [ValidateSet('steady','burst','ramp')][string]$Pattern='steady', [string]$Model, [string]$PythonExe)
# Compatibility alias; all campaign setup and execution lives in benchmark-advisor.ps1.
& (Join-Path $PSScriptRoot 'benchmark-advisor.ps1') -Apps single @PSBoundParameters
exit $LASTEXITCODE
