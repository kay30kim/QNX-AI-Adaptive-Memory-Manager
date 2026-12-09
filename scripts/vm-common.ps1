# Shared helpers for the scripts that talk to the QNX target over SSH (dot-source this file).
# Remote commands use single quotes only: Windows PowerShell 5.1 mangles embedded double quotes
# when it passes arguments to native programs.
#
# The target is found in this order: -HostAddress; $env:MEMGOV_TARGET; "Host" in qnx.local.json.
# $env:MEMGOV_SSH_CONFIG, when set, is an OpenSSH config file passed to every ssh and scp (-F):
# scripts\qemu-target.ps1 writes one per QEMU guest with its port, pinned host key and identity, so
# nothing depends on the user's ~/.ssh/config. Without it, ssh uses the user's own configuration
# (for example a bare-metal target reached as root@qnx-amd.local).
$script:Ssh = @('-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', '-o', 'MACs=hmac-sha2-512', '-o', 'LogLevel=ERROR')
if ($env:MEMGOV_SSH_CONFIG) { $script:Ssh = @('-F', $env:MEMGOV_SSH_CONFIG) + $script:Ssh }

function Resolve-VmAddress([string]$Root, [string]$HostAddress) {
    if ($HostAddress) { return $HostAddress }
    if ($env:MEMGOV_TARGET) { return $env:MEMGOV_TARGET }
    $config = Join-Path $Root 'qnx.local.json'
    if (Test-Path $config) { $h = [string](Get-Content -Raw $config | ConvertFrom-Json).Host; if ($h) { return $h } }
    throw 'No target. Start a QEMU guest (scripts\qemu-target.ps1 start, or scripts\demo.ps1 for the whole demonstration) or pass -HostAddress <host>.'
}

# Runs a command on the VM and returns its output as one string (stderr merged). Never throws.
function Invoke-Vm([string]$HostAddress, [string]$User, [string]$Command) {
    $ErrorActionPreference = 'Continue'
    $out = & ssh @script:Ssh "$User@$HostAddress" $Command 2>&1 | ForEach-Object { "$_" }
    return ($out -join "`n")
}

function Copy-ToVm([string]$HostAddress, [string]$User, [string[]]$Files, [string]$Dest) {
    $ErrorActionPreference = 'Continue'
    $transfer = & scp @script:Ssh @Files "$User@${HostAddress}:$Dest" 2>&1
    if ($LASTEXITCODE -ne 0) { throw "scp to $User@${HostAddress}:$Dest failed: $transfer" }
}
