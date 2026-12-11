# Builds the portable host programs and tests with MinGW-w64 gcc into .build\host and runs the tests.
#   scripts\build-host.ps1 [-NoTest]
# memgov-supervisor.exe     the supervisory controller (same source as the QNX build)
# memgov-learn-report.exe   metrics of a learned-rules experiment run
# memgov-identify.exe       classifies recorded target evidence (--classify <file>); the live probe runs on QNX
# *_test.exe                the portable unit tests (rule language, protocol helpers, investigator, target identification)
param([switch]$NoTest)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
$Out = Join-Path $Root '.build\host'
New-Item -ItemType Directory -Force $Out | Out-Null
if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) { throw 'gcc (MinGW-w64) is not on PATH' }
$flags = @('-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-Wno-format-truncation', '-static')
$programs = [ordered]@{
    'memgov-supervisor'   = @('src\supervisor\memgov_supervisor.c', '-lpthread', '-lm')
    'memgov-learn-report' = @('src\tools\memgov_learn_report.c')
    'memgov-session'      = @('src\tools\memgov_session_main.c', '-lws2_32')
    'memgov_session_test' = @('tests\memgov_session_test.c', '-lws2_32')
    'memgov_rules_test'   = @('tests\memgov_rules_test.c')
    'memgov_agent_test'   = @('tests\memgov_agent_test.c', '-lm')
    'memgov-identify'     = @('src\memgov\memgov_identify.c')
    'memgov_platform_test' = @('tests\memgov_platform_test.c')
}
$failed = $false
foreach ($name in $programs.Keys) {
    $src = $programs[$name][0]
    if (-not (Test-Path (Join-Path $Root $src))) { continue }
    $libs = @($programs[$name] | Select-Object -Skip 1)
    $args = $flags + @((Join-Path $Root $src), '-o', (Join-Path $Out "$name.exe")) + $libs
    Write-Host "+ gcc $src -> .build\host\$name.exe"
    $ErrorActionPreference = 'Continue'
    & gcc @args 2>&1 | ForEach-Object { "$_" }
    $code = $LASTEXITCODE
    $ErrorActionPreference = 'Stop'
    if ($code -ne 0) { $failed = $true }
}
if ($failed) { throw 'host build failed' }
$web = New-Item -ItemType Directory -Force (Join-Path $Out 'web')
foreach ($name in @('index.html', 'benchmark.js')) {
    Copy-Item -LiteralPath (Join-Path $Root "host/memgov-studio/web/$name") -Destination $web.FullName -Force
}
if (-not $NoTest) {
    $fixtures = Join-Path $Root 'tests\fixtures\platform'
    foreach ($t in @('memgov_rules_test', 'memgov_agent_test', 'memgov_platform_test')) {
        $exe = Join-Path $Out "$t.exe"
        if (-not (Test-Path $exe)) { continue }
        $result = & $exe $fixtures 2>&1 | Select-Object -Last 1
        Write-Host "$t : $result"
        if ($LASTEXITCODE -ne 0) { throw "$t failed" }
    }
    & (Join-Path $Out 'memgov_session_test.exe') (Join-Path $Out 'session-tests')
    if ($LASTEXITCODE -ne 0) { throw 'memgov_session_test failed' }
}
Write-Output "Built into $Out"
