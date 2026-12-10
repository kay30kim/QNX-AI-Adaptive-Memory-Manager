param([switch]$NoApi, [switch]$NoBuild, [switch]$NoBrowser,
      [ValidateRange(1,10)][int]$Repeats=3, [ValidateRange(60,180)][int]$Seconds=60,
      [ValidateRange(0,3600)][int]$SoakSeconds=600,
      [ValidateSet('steady','burst','pressure')][string[]]$Profiles=@('steady','burst','pressure'),
      [uint32]$Seed=42, [string]$Model, [string]$PythonExe)
# Compatibility alias; all campaign setup and execution lives in benchmark-advisor.ps1.
& (Join-Path $PSScriptRoot 'benchmark-advisor.ps1') -Apps multi @PSBoundParameters
exit $LASTEXITCODE
