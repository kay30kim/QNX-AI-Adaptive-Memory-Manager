# Builds and installs QNX programs. PC Studio is built by its own launchers.
#   scripts\deploy.ps1 [-HostAddress <ip>] [-NoBuild] [-Arch x86_64|aarch64le] [-Standalone]
# -Standalone installs only the C runtime bundle; otherwise installs the demo/test payload below.
# root:    /data/home/root/memgov   memgov, memgovctl, memgov-guard, memgov-agent, memgov-supervisor, the tests, configs
#          /data/home/root/memgov/kb   the target's knowledge base (created empty, never overwritten here)
# qnxuser: ~/memgov-demo            the workloads, installed under their use-case names:
#   cluster, nav-cache                          (their own programs)
#   media-indexer, ota-update                   (copies of mem-hog)
#   camera-pipeline, voice-assistant, hmi-app, telemetry-logger, browser, map-updater, plugin-host, ipc-broker
#                                               (copies of memload; the pattern comes from the arguments)
param([string]$HostAddress = '', [switch]$NoBuild, [ValidateSet('x86_64', 'aarch64le')][string]$Arch = 'x86_64', [switch]$Standalone)

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'vm-common.ps1')
$HostAddress = Resolve-VmAddress $Root $HostAddress

if (-not $NoBuild) {
    Write-Host '== Build (qcc for QNX 8.0)' -ForegroundColor Cyan
    $buildArgs = @('-Arch', $Arch)
    if ($Standalone) { $buildArgs += '-Standalone' }
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-qnx.ps1') @buildArgs | Select-Object -Last 1
    if ($LASTEXITCODE -ne 0) { throw 'QNX build failed' }
}

Write-Host "== Deploy to $HostAddress" -ForegroundColor Cyan
if ($Standalone) {
    $bundle = Join-Path $Root ".build/standalone-$Arch"
    $programs = @('memgov-run', 'memgov-session', 'memgov', 'memgovctl', 'memgov-identify', 'memgov-guard', 'memgov-agent', 'memgov-supervisor', 'memory_workload')
    $configs = @('memgov-standalone.conf', 'memgov-supervisor.conf')
    $assets = @('web/index.html', 'web/benchmark.js')
    foreach ($name in ($programs + $configs + $assets)) {
        if (-not (Test-Path -LiteralPath (Join-Path $bundle $name) -PathType Leaf)) {
            throw "Missing bundle file: $bundle/$name. Run build-qnx.ps1 -Standalone -Arch $Arch."
        }
    }
    $dir = '/data/home/root/memgov'
    $prepare = 'set -e; if test -e /dev/memgov || test -e /dev/name/local/memgov-run; then ' +
        'echo Stop the existing memgov runtime before deploying.; exit 1; fi; ' +
        "mkdir -p $dir/web; chmod 700 $dir"
    $result = Invoke-Vm $HostAddress 'root' $prepare
    if ($LASTEXITCODE -ne 0) { throw "Cannot prepare standalone deployment: $result" }
    Copy-ToVm $HostAddress 'root' @($programs | ForEach-Object { Join-Path $bundle $_ }) "$dir/"
    Copy-ToVm $HostAddress 'root' @($assets | ForEach-Object { Join-Path $bundle $_ }) "$dir/web/"
    foreach ($name in $configs) {
        Copy-ToVm $HostAddress 'root' @((Join-Path $bundle $name)) "$dir/$name.dist"
    }
    # Keep the target's settings and runtime data; ship new defaults separately.
    $install = "set -e; cd $dir; chmod 755 " + ($programs -join ' ') + '; for f in ' + ($configs -join ' ') +
        '; do if ! test -e $f; then cp $f.dist $f; fi; done'
    $result = Invoke-Vm $HostAddress 'root' $install
    if ($LASTEXITCODE -ne 0) { throw "Installing standalone runtime failed: $result" }
    Write-Host "Installed C runtime. On QNX as root: cd $dir; ./memgov-run"
    return
}
$qnx = Join-Path $Root $(if ($Arch -eq 'x86_64') { '.build\qnx' } else { ".build\qnx-$Arch" })
Invoke-Vm $HostAddress 'root' 'mkdir -p /data/home/root/memgov/kb; chmod 700 /data/home/root/memgov/kb' | Out-Null
$rootPrograms = @('memgov', 'memgovctl', 'memgov-identify', 'memgov-guard', 'memgov_policy_test', 'memgov-agent', 'memgov-supervisor', 'memgov_rules_test', 'memgov_agent_test') |
    Where-Object { Test-Path (Join-Path $qnx $_) }
$rootFiles = @($rootPrograms | ForEach-Object { Join-Path $qnx $_ }) +
    @('memgov-cockpit.conf', 'memgov-battery.conf', 'memgov-static.conf', 'memgov-elastic.conf', 'memgov-learned.conf', 'memgov-supervisor.conf') |
    ForEach-Object { if ($_ -like '*.conf') { Join-Path $Root "config\$_" } else { $_ } } | Where-Object { Test-Path $_ }
Copy-ToVm $HostAddress 'root' $rootFiles '/data/home/root/memgov/'
Invoke-Vm $HostAddress 'root' ("cd /data/home/root/memgov; chmod 755 " + ($rootPrograms -join ' ')) | Out-Null
Invoke-Vm $HostAddress 'qnxuser' 'mkdir -p memgov-demo' | Out-Null
# Deterministic 8 MiB + 37 byte fixture, with a partial final chunk.
$imagePath = Join-Path $qnx 'ota-fixture.bin'
$block = New-Object byte[] 65536
for ($i = 0; $i -lt $block.Length; $i++) { $block[$i] = $i -band 255 }
$file = [IO.File]::Create($imagePath)
try {
    for ($i = 0; $i -lt 128; $i++) { $file.Write($block, 0, $block.Length) }
    $file.Write($block, 0, 37)
} finally { $file.Dispose() }
Copy-ToVm $HostAddress 'qnxuser' @((Join-Path $qnx 'cluster'), (Join-Path $qnx 'nav-cache'), (Join-Path $qnx 'mem-hog'), (Join-Path $qnx 'memload'), (Join-Path $qnx 'ota-verify'),
    (Join-Path $qnx 'tile-service'), $imagePath, (Join-Path $Root 'scripts\target\burst-scenario.sh')) 'memgov-demo/'
$install = 'set -e; cd memgov-demo; chmod 755 cluster nav-cache memload mem-hog ota-verify tile-service; chmod 644 ota-fixture.bin; ' +
    'link_as() { if ! test $1 -ef $2; then ln -f $1 $2; fi; }; ' +
    'for n in ota-whole ota-stream ota-adaptive; do link_as ota-verify $n; done; for n in media-indexer ota-update; do link_as mem-hog $n; done; for n in map-tiles media-thumbs; do link_as tile-service $n; done; ' +
    'for n in camera-pipeline voice-assistant hmi-app telemetry-logger browser map-updater plugin-host ipc-broker; do link_as memload $n; done; ls'
$listing = Invoke-Vm $HostAddress 'qnxuser' $install
if ($LASTEXITCODE -ne 0) { throw "Installing workloads failed: $listing" }
Write-Host ("installed workloads: " + (($listing -split "`n") -join ' '))
