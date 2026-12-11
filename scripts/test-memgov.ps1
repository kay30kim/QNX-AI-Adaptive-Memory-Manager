# Build/copy the C integration test and its fixtures, then run it on QNX as root.
# Existing QNX OS + root SSH + qnxuser account required; no OS image rebuild.
param([string]$HostAddress = '', [switch]$NoBuild, [ValidateSet('x86_64', 'aarch64le')][string]$Arch = 'x86_64')

$ErrorActionPreference = 'Stop'
$Root = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'vm-common.ps1')
$HostAddress = Resolve-VmAddress $Root $HostAddress
$programs = @('memgov', 'memgovctl', 'memgov-identify', 'memgov-guard', 'memgov_policy_test',
              'memgov_integration_test', 'mem-hog', 'ota-verify', 'tile-service')
if (-not $NoBuild) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-qnx.ps1') -Arch $Arch -Target ($programs -join ',')
    if ($LASTEXITCODE -ne 0) { throw 'QNX test build failed' }
}
$qnx = Join-Path $Root $(if ($Arch -eq 'x86_64') { '.build/qnx' } else { ".build/qnx-$Arch" })
$files = @($programs | ForEach-Object { Join-Path $qnx $_ }) +
    @('memgov-cockpit.conf', 'memgov-battery.conf', 'memgov-test-limits.conf', 'memgov-test-grants.conf' |
      ForEach-Object { Join-Path $Root "config/$_" })
foreach ($file in $files) { if (-not (Test-Path -LiteralPath $file -PathType Leaf)) { throw "Missing test file: $file" } }
$dir = '/data/home/root/memgov'
$prepare = 'set -e; if test -e /dev/name/local/memgov-integration-test; then echo Integration test already running.; exit 1; fi; ' +
    'for p in $(pidin -F %N); do case $p in memgov|memgov-guard|memgov-run) ' +
    'echo Stop the existing memgov runtime or test first.; exit 1;; esac; done; ' + "mkdir -p $dir; chmod 700 $dir"
$result = Invoke-Vm $HostAddress 'root' $prepare
if ($LASTEXITCODE -ne 0) { throw "Cannot prepare test deployment: $result" }
Copy-ToVm $HostAddress 'root' $files "$dir/"
$result = Invoke-Vm $HostAddress 'root' ("cd $dir && chmod 755 " + ($programs -join ' '))
if ($LASTEXITCODE -ne 0) { throw "Cannot install test programs: $result" }
# Stream PASS/FAIL output and propagate the C test's exit status to CI and demo.ps1.
$ErrorActionPreference = 'Continue'
& ssh @script:Ssh "root@$HostAddress" "cd $dir && exec ./memgov_integration_test"
exit $LASTEXITCODE
