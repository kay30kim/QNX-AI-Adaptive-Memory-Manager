# Shared helpers for the scripts that talk to the QNX VM over SSH (dot-source this file).
# Remote commands use single quotes only: Windows PowerShell 5.1 mangles embedded double quotes
# when it passes arguments to native programs.
$script:Ssh = @('-o', 'BatchMode=yes', '-o', 'ConnectTimeout=5', '-o', 'MACs=hmac-sha2-512', '-o', 'LogLevel=ERROR')

function Resolve-VmAddress([string]$Root, [string]$HostAddress) {
    if ($HostAddress) { return $HostAddress }
    $config = Join-Path $Root 'qnx.local.json'
    if (Test-Path $config) { $h = [string](Get-Content -Raw $config | ConvertFrom-Json).Host; if ($h) { return $h } }
    $check = & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $Root 'menu.ps1') -Check 2>$null | Select-Object -First 1
    if ($check -match 'IP: (\d+\.\d+\.\d+\.\d+)') { return $matches[1] }
    throw 'Cannot find the VM address. Pass -HostAddress <ip>.'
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
