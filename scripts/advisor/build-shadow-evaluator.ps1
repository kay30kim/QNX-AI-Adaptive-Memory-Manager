param([ValidateSet('microlp','highs')][string]$Engine = 'microlp', [switch]$Test)
$ErrorActionPreference = 'Stop'
$repo = Split-Path (Split-Path $PSScriptRoot -Parent) -Parent
. (Join-Path $repo 'scripts/common.ps1')
Build-Studio -Root $repo -Binary memgov-shadow -Engine $Engine -Test:$Test
