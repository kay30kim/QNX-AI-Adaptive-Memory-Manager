# Builds memgov, memgovctl, the demo workloads and the QNX-side tests with the QNX SDP 8.0 toolchain
# (qcc, gcc_ntox86_64) into .build\qnx. Usage: scripts\build-qnx.ps1 [-Target memgov,cluster,...]
param([string[]]$Target = @())

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
$ConfigPath = Join-Path $Root 'qnx.local.json'
$SdkEnv = "$env:USERPROFILE\qnx800\qnxsdp-env.bat"
if (Test-Path $ConfigPath) {
    $saved = Get-Content -Raw $ConfigPath | ConvertFrom-Json
    if ($saved.SdkEnv) { $SdkEnv = $saved.SdkEnv }
}
if (-not (Test-Path -LiteralPath $SdkEnv)) { throw "QNX SDP environment script not found: $SdkEnv (set SdkEnv in qnx.local.json)" }

$Out = Join-Path $Root '.build\qnx'
New-Item -ItemType Directory -Force $Out | Out-Null
# Names and messages are truncated on purpose with snprintf(), so -Wformat-truncation is off.
$Common = '-Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-format-truncation -static'
$Programs = [ordered]@{
    'memgov'             = 'src\memgov\memgov.c'
    'memgovctl'          = 'src\memgov\memgovctl.c'
    'memgov-guard'       = 'src\memgov\memgov_guard.c'
    'memgov-agent'       = 'src\agent\memgov_agent.c'
    'memgov-supervisor'  = 'src\supervisor\memgov_supervisor.c'
    'memgov_rules_test'  = 'tests\memgov_rules_test.c'
    'memgov_agent_test'  = 'tests\memgov_agent_test.c'
    'memload'            = 'src\demo\memload.c'
    'ota-verify'         = 'src\demo\ota_verify.c'
    'cluster'            = 'src\demo\cluster.c'
    'nav-cache'          = 'src\demo\nav_cache.c'
    'tile-service'       = 'src\demo\tile_service.c'
    'mem-hog'            = 'src\demo\mem_hog.c'
    'memgov_policy_test' = 'tests\memgov_policy_test.c'
    'memory_workload'    = 'src\workloads\memory_workload.cpp'
}
# Extra libraries some programs link. The BSD socket API lives in libsocket on QNX and the SDP ships
# it only as a shared library (every target image has /lib/libsocket.so.4 for sshd), so those
# programs are linked dynamically; everything else stays static.
$Libs = @{ 'memgov-agent' = '-lsocket'; 'memgov-supervisor' = '-lm'; 'memgov_agent_test' = '-lm' }
$Dynamic = @('memgov-agent')
$selected = @($Target | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if ($selected) {
    $unknown = @($selected | Where-Object { -not $Programs.Contains($_) })
    if ($unknown) { throw "Unknown target(s): $($unknown -join ', '). Known: $($Programs.Keys -join ', ')" }
}

$lines = @('@echo off', "call `"$SdkEnv`" >nul", '@echo off', 'set FAILED=0')
foreach ($name in $Programs.Keys) {
    if ($selected -and $name -notin $selected) { continue }
    $source = Join-Path $Root $Programs[$name]
    if (-not (Test-Path -LiteralPath $source)) { continue }
    $exe = Join-Path $Out $name
    $compiler = 'qcc'
    $flags = $Common
    if ($name -in $Dynamic) { $flags = $Common.Replace(' -static', '') }
    if ($source.EndsWith('.cpp')) { $compiler = 'q++'; $flags = $Common.Replace('-std=gnu11', '-std=c++14') }
    $extraLibs = if ($Libs.ContainsKey($name)) { " " + $Libs[$name] } else { "" }
    $lines += "echo + $compiler $flags $($Programs[$name]) -o .build\qnx\$name$extraLibs"
    $lines += "$compiler $flags `"$source`" -o `"$exe`"$extraLibs || set FAILED=1"
}
$lines += 'exit /b %FAILED%'
$batch = Join-Path $Out 'build.cmd'
$lines | Set-Content -Encoding ASCII $batch
# The SDP's crtn.o triggers a harmless linker note about .note.GNU-stack; keep everything else.
# stderr is merged inside cmd so that Windows PowerShell does not turn compiler output into errors.
$ErrorActionPreference = 'Continue'
& cmd /c "`"$batch`" 2>&1" | Where-Object { $_ -notmatch 'missing \.note\.GNU-stack section implies executable stack' -and $_ -notmatch 'NOTE: This behaviour is deprecated' }
$code = $LASTEXITCODE
$ErrorActionPreference = 'Stop'
if ($code -ne 0) { throw 'QNX build failed' }
Write-Output "Built into $Out"
