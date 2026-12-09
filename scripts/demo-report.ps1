# Renders sessions\demo-<stamp>\demo-report.md from demo-report.json (written by scripts\demo.ps1).
#   scripts\demo-report.ps1 -RunDir sessions\demo-<stamp>
param([Parameter(Mandatory = $true)][string]$RunDir)
$ErrorActionPreference = 'Stop'
$r = Get-Content -Raw -Encoding UTF8 (Join-Path $RunDir 'demo-report.json') | ConvertFrom-Json
$f = $r.facts
$md = @("# memgov demo: $($r.result.ToUpper())", '')
if ($r.failure) { $md += @("**Failure:** $($r.failure)", '') }
$md += @('| Step | Check | Result | Detail | Log |', '|---|---|---|---|---|')
foreach ($c in $r.checks) { $md += "| $($c.step) | $($c.name) | $($c.status) | $(($c.detail -replace '\|', '/')) | $(if ($c.log) { Split-Path $c.log -Leaf }) |" }
$md += @('', '## Facts', '', '```json', ($f | ConvertTo-Json -Depth 12), '```', '',
    'Timing figures (late frames, latencies) from a QEMU TCG guest are emulator timing, not hardware timing.')
$cock = Join-Path $RunDir 'cockpit-report.md'
if (Test-Path $cock) { $md += @('', '## Cockpit A/B (memgov-studio report)', '', (Get-Content -Raw -Encoding UTF8 $cock)) }
$md -join "`n" | Set-Content -Encoding UTF8 (Join-Path $RunDir 'demo-report.md')
