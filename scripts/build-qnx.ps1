# Builds memgov, memgovctl, the demo workloads and the QNX-side tests with the QNX SDP 8.0 toolchain
# (qcc) into .build\qnx (x86_64) or .build\qnx-aarch64le (64-bit Arm).
#   scripts\build-qnx.ps1 [-Target memgov,cluster,...] [-Arch x86_64|aarch64le] [-SdkEnv <path to qnxsdp-env.bat>]
#   scripts\build-qnx.ps1 -Standalone [-Arch ...] builds a ready-to-copy C runtime bundle.
# The same sources build for both: the only architecture-specific code is the CPUID probe of
# memgov-identify (src/common/mg_platform.h), which other architectures compile out.
# The SDP environment comes from, in order: -SdkEnv; $env:QNX_SDP_ENV; "SdkEnv" in qnx.local.json;
# a shell where qnxsdp-env.bat already ran (QNX_HOST set and qcc on PATH); the SDP installer's
# default location, %USERPROFILE%\qnx800\qnxsdp-env.bat.
param([string[]]$Target = @(), [string]$SdkEnv = '', [ValidateSet('x86_64', 'aarch64le')][string]$Arch = 'x86_64', [switch]$Standalone)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
$ConfigPath = Join-Path $Root 'qnx.local.json'
if (-not $SdkEnv) { $SdkEnv = $env:QNX_SDP_ENV }
if (-not $SdkEnv -and (Test-Path $ConfigPath)) {
    $saved = Get-Content -Raw $ConfigPath | ConvertFrom-Json
    if ($saved.SdkEnv) { $SdkEnv = $saved.SdkEnv }
}
$sdkReady = (-not $SdkEnv) -and $env:QNX_HOST -and $env:QNX_TARGET -and (Get-Command qcc -ErrorAction SilentlyContinue)
if (-not $SdkEnv -and -not $sdkReady) { $SdkEnv = Join-Path $env:USERPROFILE 'qnx800\qnxsdp-env.bat' }
if (-not $sdkReady -and -not (Test-Path -LiteralPath $SdkEnv)) {
    throw "QNX SDP 8.0 environment not found ($SdkEnv). Install the SDP with QNX Software Center, then pass -SdkEnv <qnxsdp-env.bat>, set QNX_SDP_ENV, or run qnxsdp-env.bat first."
}

$OutRel = if ($Arch -eq 'x86_64') { '.build\qnx' } else { ".build\qnx-$Arch" }
$Out = Join-Path $Root $OutRel
New-Item -ItemType Directory -Force $Out | Out-Null
# Names and messages are truncated on purpose with snprintf(), so -Wformat-truncation is off.
$Common = "-Vgcc_nto$Arch" + ' -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-format-truncation -static'
$Programs = [ordered]@{
    'memgov'             = 'src\memgov\memgov.c'
    'memgovctl'          = 'src\memgov\memgovctl.c'
    'memgov-identify'    = 'src\memgov\memgov_identify.c'
    'memgov-guard'       = 'src\memgov\memgov_guard.c'
    'memgov-agent'       = 'src\agent\memgov_agent.c'
    'memgov-supervisor'  = 'src\supervisor\memgov_supervisor.c'
    'memgov-run'         = 'src\runtime\memgov_run.c'
    'memgov-session'     = 'src\tools\memgov_session_main.c'
    'memgov_session_test' = 'tests\memgov_session_test.c'
    'memgov_rules_test'  = 'tests\memgov_rules_test.c'
    'memgov_agent_test'  = 'tests\memgov_agent_test.c'
    'memload'            = 'src\demo\memload.c'
    'ota-verify'         = 'src\demo\ota_verify.c'
    'cluster'            = 'src\demo\cluster.c'
    'nav-cache'          = 'src\demo\nav_cache.c'
    'tile-service'       = 'src\demo\tile_service.c'
    'mem-hog'            = 'src\demo\mem_hog.c'
    'memgov_policy_test' = 'tests\memgov_policy_test.c'
    'memgov_integration_test' = 'tests\memgov_integration_test.c'
    'memory_workload'    = 'src\workloads\memory_workload.c'
}
# Extra libraries some programs link. The BSD socket API lives in libsocket on QNX and the SDP ships
# it only as a shared library (every target image has /lib/libsocket.so.4 for sshd), so those
# programs are linked dynamically; everything else stays static.
$Libs = @{ 'memgov-agent' = '-lsocket'; 'memgov-session' = '-lsocket'; 'memgov_session_test' = '-lsocket'; 'memgov-supervisor' = '-lm'; 'memgov_agent_test' = '-lm'; 'memgov-identify' = '-lpci' }
# libpci (the QNX PCI server's client library) is also shared-only; memgov itself stays static and
# runs memgov-identify once at start.
$Dynamic = @('memgov-agent', 'memgov-identify', 'memgov-session', 'memgov_session_test')
$selected = @($Target | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })
if ($Standalone) {
    if ($selected) { throw '-Standalone builds the complete runtime; do not combine it with -Target.' }
    $selected = @('memgov-run', 'memgov-session', 'memgov', 'memgovctl', 'memgov-identify', 'memgov-guard', 'memgov-agent', 'memgov-supervisor', 'memory_workload')
}
if ($selected) {
    $unknown = @($selected | Where-Object { -not $Programs.Contains($_) })
    if ($unknown) { throw "Unknown target(s): $($unknown -join ', '). Known: $($Programs.Keys -join ', ')" }
}

$lines = @('@echo off')
if (-not $sdkReady) { $lines += @("call `"$SdkEnv`" >nul", '@echo off') }
$lines += 'set FAILED=0'
foreach ($name in $Programs.Keys) {
    if ($selected -and $name -notin $selected) { continue }
    $source = Join-Path $Root $Programs[$name]
    if (-not (Test-Path -LiteralPath $source)) { continue }
    $exe = Join-Path $Out $name
    $compiler = 'qcc'
    $flags = $Common
    if ($name -in $Dynamic) { $flags = $Common.Replace(' -static', '') }
    $extraLibs = if ($Libs.ContainsKey($name)) { " " + $Libs[$name] } else { "" }
    $lines += "echo + $compiler $flags $($Programs[$name]) -o $OutRel\$name$extraLibs"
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
if ($Standalone) {
    $bundle = Join-Path $Root ".build\standalone-$Arch"
    New-Item -ItemType Directory -Force $bundle | Out-Null
    foreach ($name in $selected) { Copy-Item -LiteralPath (Join-Path $Out $name) -Destination $bundle -Force }
    foreach ($name in @('memgov-standalone.conf', 'memgov-supervisor.conf')) {
        Copy-Item -LiteralPath (Join-Path $Root "config\$name") -Destination $bundle -Force
    }
    $web = New-Item -ItemType Directory -Force (Join-Path $bundle 'web')
    foreach ($name in @('index.html', 'benchmark.js')) {
        Copy-Item -LiteralPath (Join-Path $Root "host/memgov-studio/web/$name") -Destination $web.FullName -Force
    }
    Write-Output "Standalone bundle: $bundle (on QNX: chmod +x memgov* memory_workload; ./memgov-run)"
}
