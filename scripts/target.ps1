# QEMU targets for memgov: private, disposable guests started from the QNX image. The same binaries
# also run on the VirtualBox VM and on a physical x86-64 target (see README, "Bare metal and QEMU").
#
# The guest is started with the image's own launcher (image\qemu.ps1 in this repository, ..\qnx_amd_image\qemu.ps1, or
# -ImageRepo / $env:MEMGOV_IMAGE_REPO), and every run gets its own state directory
# .build\qemu\<name>\, so concurrent or failed runs never share writable state:
#   disk.img      a private writable copy of the image: the guest's /persist (homes, deployed programs)
#   serial.log    the guest console: boot messages and the SSH host key fingerprint
#   known_hosts   this guest's host key, accepted only if it matches the fingerprint on the console
#   ssh_config    an OpenSSH config with one Host alias (memgov-<name>) for this guest
#   target.json   what was started: PIDs, port, RAM, image path and digest
# Nothing outside that directory is written, and only processes recorded in target.json are stopped.
#
# As a command:
#   scripts\target.ps1 start  [-Name n] [-MemoryMiB 2048] [-Cpus 2] [-Port 0] [-IdentityFile key] [-ImageRepo dir]
#   scripts\target.ps1 stop   -Name n [-RemoveDisk]
#   scripts\target.ps1 status
# "start" prints the commands to reach the guest, for example:
#   $env:MEMGOV_SSH_CONFIG = '<dir>\ssh_config'; scripts\test-memgov.ps1 -HostAddress memgov-<name> -NoBuild
# Dot-sourced, it provides Start-QemuTarget, Wait-QemuTarget, Restart-QemuTarget, Stop-QemuTarget,
# Invoke-QemuTarget and Use-QemuTarget (sets MEMGOV_SSH_CONFIG and MEMGOV_TARGET for the other scripts).
param(
    [Parameter(Position = 0)][ValidateSet('start', 'stop', 'status', 'connect', 'shell', 'studio', '')][string]$Action = '',
    [string]$Name = '',
    [ValidateRange(256, 65536)][int]$MemoryMiB = 2048,
    [ValidateRange(1, 16)][int]$Cpus = 2,
    [ValidateRange(0, 65535)][int]$Port = 0,
    [string]$IdentityFile = '',
    [string]$ImageRepo = '',
    [switch]$RemoveDisk,
    [ValidateSet('image','manual','ssh')][string]$Backend = 'image',
    [string]$HostAddress, [string]$SshConfig, [string]$User = 'root',
    [string]$SessionFile, [string]$PythonExe,
    [switch]$Headless, [switch]$NoBuild, [switch]$NoApi, [switch]$NoBrowser, [switch]$Observe
)

$script:QemuRoot = Split-Path $PSScriptRoot -Parent
$script:QemuStateRoot = Join-Path $script:QemuRoot '.build\qemu'

function Find-ImageRepo([string]$repo) {
    # -ImageRepo, $env:MEMGOV_IMAGE_REPO, this repository's image\ (once built), then a sibling checkout ..\qnx_amd_image
    $candidates = @($repo, $env:MEMGOV_IMAGE_REPO, (Join-Path $script:QemuRoot 'image'), (Join-Path (Split-Path $script:QemuRoot -Parent) 'qnx_amd_image')) | Where-Object { $_ }
    foreach ($c in $candidates) {
        if ((Test-Path (Join-Path $c 'qemu.ps1')) -and (Test-Path (Join-Path $c 'artifacts\disk.img'))) { return (Resolve-Path $c).Path }
    }
    throw ("No QNX image found. Build it with image\build-image.ps1 -Build -Validate (needs the QNX SDP 8.0 and its " +
           "x86-64 BSP from QNX Software Center; see image\README.md), or pass -ImageRepo <dir> with qemu.ps1 and artifacts\disk.img.")
}

function Get-FreeLocalPort([int]$preferred) {
    for ($p = $preferred; $p -lt $preferred + 64; $p++) {
        $l = New-Object System.Net.Sockets.TcpListener([System.Net.IPAddress]::Loopback, $p)
        try { $l.Start(); $l.Stop(); return $p } catch { continue }
    }
    throw "No free TCP port near $preferred on 127.0.0.1"
}

function Get-ImageDigest([string]$image) {
    $meta = Join-Path (Split-Path $image -Parent) 'image.json'
    $recorded = ''
    if (Test-Path $meta) { $recorded = [string](Get-Content -Raw $meta | ConvertFrom-Json).sha256 }
    return @{ recorded = $recorded; path = $image; bytes = (Get-Item $image).Length }
}

function Write-QemuSshConfig($t) {
    $fwd = { param($p) ($p -replace '\\', '/') }
    $lines = @("# written by scripts\target.ps1 for the QEMU guest $($t.name); used with ssh -F",
        "Host $($t.alias)",
        '  HostName 127.0.0.1',
        "  Port $($t.port)",
        "  HostKeyAlias $($t.alias)",
        "  UserKnownHostsFile `"$(& $fwd $t.known_hosts)`"",
        '  StrictHostKeyChecking yes',
        '  BatchMode yes',
        '  ConnectTimeout 5',
        '  ServerAliveInterval 5',
        '  ServerAliveCountMax 3',
        '  LogLevel ERROR')
    if ($t.identity_file) { $lines += @("  IdentityFile `"$(& $fwd $t.identity_file)`"", '  IdentitiesOnly yes') }
    $lines | Set-Content -Encoding ASCII $t.ssh_config
}

function Save-QemuTarget($t) { $t | ConvertTo-Json -Depth 5 | Set-Content -Encoding UTF8 (Join-Path $t.dir 'target.json') }

function Get-QemuTarget([string]$name) {
    $f = Join-Path (Join-Path $script:QemuStateRoot $name) 'target.json'
    if (-not (Test-Path $f)) { throw "No QEMU target named $name (no $f)" }
    return (Get-Content -Raw $f | ConvertFrom-Json)
}

# The QEMU process this run started, or $null. Matched by PID, name and start time, so a reused PID
# never makes another program look like our guest.
function Get-OwnQemuProcess($t) {
    if (-not $t.qemu_pid) { return $null }
    $p = Get-Process -Id $t.qemu_pid -ErrorAction SilentlyContinue
    if (-not $p -or $p.ProcessName -ne 'qemu-system-x86_64') { return $null }
    if ($t.qemu_started -and $p.StartTime.ToString('o') -ne $t.qemu_started) { return $null }
    return $p
}

function Start-QemuTarget {
    param([string]$Name = '', [int]$MemoryMiB = 2048, [int]$Cpus = 2, [int]$Port = 0, [string]$IdentityFile = '', [string]$ImageRepo = '',
          [switch]$ReuseDisk)
    $repo = Find-ImageRepo $ImageRepo
    if (-not $Name) { $Name = (Get-Date -Format 'yyyyMMdd-HHmmss') + '-' + ([guid]::NewGuid().ToString('N').Substring(0, 6)) }
    $dir = Join-Path $script:QemuStateRoot $Name
    New-Item -ItemType Directory -Force $dir | Out-Null
    $disk = Join-Path $dir 'disk.img'
    if ($ReuseDisk -and -not (Test-Path $disk)) { throw "No disk to reuse in $dir" }
    if (-not $Port) { $Port = Get-FreeLocalPort 22433 }
    if ($IdentityFile -and -not (Test-Path $IdentityFile)) { throw "IdentityFile not found: $IdentityFile" }
    $serial = Join-Path $dir 'serial.log'
    if (Test-Path $serial) { Move-Item -Force $serial (Join-Path $dir ("serial-" + (Get-Date -Format 'HHmmss') + '.log')) }
    $launcher = Join-Path $repo 'qemu.ps1'
    $qargs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$launcher`"", '-MemoryMiB', $MemoryMiB, '-Cpus', $Cpus, '-Port', $Port,
               '-Disk', "`"$disk`"", '-SerialLog', "`"$serial`"")
    if (-not $ReuseDisk) { $qargs += '-Fresh' }
    $lp = Start-Process -FilePath powershell -ArgumentList $qargs -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput (Join-Path $dir 'launcher.log') -RedirectStandardError (Join-Path $dir 'launcher.err')
    $qp = $null
    $deadline = (Get-Date).AddSeconds(60)      # a fresh disk is copied first (about 465 MiB)
    while (-not $qp -and (Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 300
        $child = Get-CimInstance Win32_Process -Filter "ParentProcessId=$($lp.Id) AND Name='qemu-system-x86_64.exe'" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($child) { $qp = Get-Process -Id $child.ProcessId -ErrorAction SilentlyContinue }
        if ($lp.HasExited -and -not $qp) { break }
    }
    if (-not $qp) {
        $err = (Get-Content (Join-Path $dir 'launcher.err') -ErrorAction SilentlyContinue | Select-Object -Last 5) -join ' | '
        throw "QEMU did not start (launcher log: $dir\launcher.err): $err"
    }
    $qemuExe = $qp.Path
    $version = ''
    try { $version = (& $qemuExe --version | Select-Object -First 1) } catch { }
    $t = [ordered]@{
        name = $Name; dir = $dir; alias = "memgov-$Name"; port = $Port; memory_mib = $MemoryMiB; cpus = $Cpus; accel = 'tcg'
        disk = $disk; serial_log = $serial; ssh_config = (Join-Path $dir 'ssh_config'); known_hosts = (Join-Path $dir 'known_hosts')
        identity_file = $IdentityFile; image_repo = $repo; image = (Get-ImageDigest (Join-Path $repo 'artifacts\disk.img'))
        launcher = $launcher; launcher_pid = $lp.Id; qemu_pid = $qp.Id; qemu_started = $qp.StartTime.ToString('o'); qemu_exe = $qemuExe; qemu_version = $version
        started_utc = (Get-Date).ToUniversalTime().ToString('o')
    }
    $t = [pscustomobject]$t
    Write-QemuSshConfig $t
    Save-QemuTarget $t
    return $t
}

# Runs one command in the guest over the run's own ssh config. Returns @{ code; out }.
function Invoke-QemuTarget($t, [string]$User, [string]$Command, [int]$TimeoutSec = 60) {
    $ErrorActionPreference = 'Continue'
    $out = & ssh -F $t.ssh_config -o "ConnectTimeout=5" "$User@$($t.alias)" $Command 2>&1 | ForEach-Object { "$_" }
    return @{ code = $LASTEXITCODE; out = ($out -join "`n") }
}

# Waits for the guest: QEMU alive, the console's host key, then an authenticated SSH login.
# Returns @{ console_s; ssh_s; fingerprint; uname }; throws with the log path on failure.
function Wait-QemuTarget($t, [int]$TimeoutSec = 420) {
    $t0 = Get-Date
    $fp = ''
    $consoleS = $null
    while (-not $fp) {
        if (-not (Get-OwnQemuProcess $t)) { throw "QEMU exited before the guest booted (console: $($t.serial_log))" }
        if (((Get-Date) - $t0).TotalSeconds -gt $TimeoutSec) { throw "The guest did not print its SSH host key within $TimeoutSec s (console: $($t.serial_log))" }
        $line = Select-String -Path $t.serial_log -Pattern 'SSH host key: \d+ (SHA256:\S+)' -ErrorAction SilentlyContinue | Select-Object -Last 1
        if ($line) { $fp = $line.Matches[0].Groups[1].Value; $consoleS = [math]::Round(((Get-Date) - $t0).TotalSeconds, 1) } else { Start-Sleep -Seconds 1 }
    }
    # Fetch the key the SSH port presents and accept it only if it is the one on the console. ssh itself
    # records the key into a scratch file (no authentication is attempted); ssh-keyscan is not used because
    # the Windows build (OpenSSH 9.5p2) offers a key exchange it cannot complete against the guest's sshd.
    $ErrorActionPreference = 'Continue'
    $tmp = Join-Path $t.dir 'known_hosts.new'
    $accepted = $false
    while (-not $accepted) {
        if (((Get-Date) - $t0).TotalSeconds -gt $TimeoutSec) { throw "No SSH host key matching the console ($fp) on port $($t.port) within $TimeoutSec s (console: $($t.serial_log))" }
        Remove-Item -Force $tmp -ErrorAction SilentlyContinue
        & ssh -F none -o "UserKnownHostsFile=`"$($tmp -replace '\\', '/')`"" -o StrictHostKeyChecking=accept-new -o "HostKeyAlias=$($t.alias)" `
            -o HostKeyAlgorithms=ssh-ed25519 -o PreferredAuthentications=none -o BatchMode=yes -o ConnectTimeout=5 -o LogLevel=QUIET `
            -p $t.port root@127.0.0.1 exit 2>&1 | Out-Null
        $got = if (Test-Path $tmp) { & ssh-keygen -l -E sha256 -f $tmp 2>$null | Select-Object -First 1 } else { '' }
        if ($got -match '(SHA256:\S+)' -and $matches[1] -eq $fp) {
            # ssh_config sets HostKeyAlias, so the key is filed under the alias, not under 127.0.0.1:port
            Move-Item -Force $tmp $t.known_hosts
            $accepted = $true
            break
        } elseif ($got) { Remove-Item -Force $tmp; throw "SSH host key on port $($t.port) ($got) does not match the guest console ($fp): refusing it" }
        Start-Sleep -Seconds 2
    }
    $uname = ''
    while (-not $uname) {
        if (((Get-Date) - $t0).TotalSeconds -gt $TimeoutSec) { throw "No authenticated SSH login as root within $TimeoutSec s (ssh config: $($t.ssh_config))" }
        $r = Invoke-QemuTarget $t 'root' 'uname -a'
        if ($r.code -eq 0 -and $r.out -match 'QNX') { $uname = ($r.out -split "`n" | Where-Object { $_ -match 'QNX' } | Select-Object -First 1) }
        elseif ($r.out -match 'Permission denied') { throw "SSH refused the key for root@$($t.alias): the image authorizes the public key of whoever built it; pass -IdentityFile with the matching private key" }
        else { Start-Sleep -Seconds 2 }
    }
    return @{ console_s = $consoleS; ssh_s = [math]::Round(((Get-Date) - $t0).TotalSeconds, 1); fingerprint = $fp; uname = $uname.Trim() }
}

# Stops the guest this run started. -Graceful first flushes and halts QNX (sync; shutdown -b) so the
# disk is consistent for a later start with -ReuseDisk.
function Stop-QemuTarget($t, [switch]$Graceful, [switch]$RemoveDisk) {
    $p = Get-OwnQemuProcess $t
    if ($p -and $Graceful) {
        Invoke-QemuTarget $t 'root' 'sync; shutdown -b' | Out-Null
        Start-Sleep -Seconds 6
    }
    if ($p) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue; $p.WaitForExit(10000) | Out-Null }
    $l = Get-Process -Id $t.launcher_pid -ErrorAction SilentlyContinue
    if ($l -and $l.ProcessName -eq 'powershell') { Stop-Process -Id $l.Id -Force -ErrorAction SilentlyContinue }
    if ($RemoveDisk -and (Test-Path $t.disk)) { Remove-Item -Force $t.disk }
}

# Restarts the guest on the same virtual disk: QNX halted cleanly, QEMU stopped, a new QEMU
# process started on the same disk.img and port, then the same readiness checks.
function Restart-QemuTarget($t, [int]$TimeoutSec = 420) {
    Stop-QemuTarget $t -Graceful
    $n = Start-QemuTarget -Name $t.name -MemoryMiB $t.memory_mib -Cpus $t.cpus -Port $t.port -IdentityFile $t.identity_file -ImageRepo $t.image_repo -ReuseDisk
    return $n
}

# Makes the other scripts (deploy, test-memgov, run-battery, memgov-studio) talk to this guest.
function Use-QemuTarget($t) {
    $env:MEMGOV_SSH_CONFIG = $t.ssh_config
    $env:MEMGOV_TARGET = $t.alias
}

if ($MyInvocation.InvocationName -ne '.') {
    $ErrorActionPreference = 'Stop'
    if ($HostAddress) { $Backend = 'ssh' }
    if ($Backend -eq 'manual') {
        $options = @{}
        if ($SessionFile) { $options.SessionFile = $SessionFile }
        if ($PythonExe) { $options.PythonExe = $PythonExe }
        switch ($Action) {
            { $_ -in 'start','stop' } {
                $options.NoBuild = $NoBuild; $options.Headless = $Headless; $options.Stop = ($Action -eq 'stop')
                $options.RamMiB = $MemoryMiB
                if ($Port) { $options.Port = $Port }
                if ($IdentityFile) { $options.Identity = $IdentityFile }
                & (Join-Path $PSScriptRoot 'manual/start-manual-qnx.ps1') @options
            }
            { $_ -in 'shell','studio' } {
                $options.Shell = ($Action -eq 'shell'); $options.NoBuild = $NoBuild
                $options.Observe = $Observe; $options.NoBrowser = $NoBrowser; $options.NoApi = $NoApi
                & (Join-Path $PSScriptRoot 'manual/start-manual-studio.ps1') @options
            }
            default { throw 'Manual sessions support start, stop, shell and studio.' }
        }
        if ($LASTEXITCODE -ne 0) { throw "Manual target command failed with exit code $LASTEXITCODE." }
        return
    }
    if ($Backend -eq 'ssh' -or $Action -in 'connect','shell','studio') {
        if ($Action -notin 'connect','shell','studio','status') { throw 'An existing QNX target supports connect, status, shell and studio; boot it separately.' }
        if ($Backend -eq 'image') {
            if (!$Name) { throw 'Select an image target with -Name, or use -HostAddress for an existing QNX machine.' }
            Use-QemuTarget (Get-QemuTarget $Name)
        } elseif ($SshConfig) { $env:MEMGOV_SSH_CONFIG = (Resolve-Path -LiteralPath $SshConfig).Path }
        else { Remove-Item Env:MEMGOV_SSH_CONFIG -ErrorAction SilentlyContinue }
        . (Join-Path $PSScriptRoot 'vm-common.ps1')
        $address = Resolve-VmAddress -Root $script:QemuRoot -HostAddress $HostAddress
        if ($address.StartsWith('-') -or $address -notmatch '^[A-Za-z0-9_.:\[\]-]+$' -or $User -notmatch '^[A-Za-z0-9_-]+$') { throw 'Invalid SSH host or user.' }
        $connection = @($script:Ssh) + @('-o','StrictHostKeyChecking=yes')
        if ($Port) { $connection += @('-p', "$Port") }
        if ($IdentityFile) { $connection += @('-i', (Resolve-Path -LiteralPath $IdentityFile).Path) }
        if ($Action -eq 'studio') {
            $studio = Join-Path $script:QemuRoot 'host/memgov-studio/target/release/memgov-studio.exe'
            if (!(Test-Path -LiteralPath $studio)) { throw 'Build Studio first; see the Studio build instructions in README.md.' }
            $studioOptions = @('live','--host',$address,'--user',$User)
            if ($Port) { $studioOptions += @('--port', "$Port") }
            if ($IdentityFile) { $studioOptions += @('--identity', (Resolve-Path -LiteralPath $IdentityFile).Path) }
            if ($Observe) { $studioOptions += '--no-optimizer' }
            if (!$NoBrowser) { $studioOptions += '--open' }
            & $studio @studioOptions
        } elseif ($Action -eq 'shell') { & ssh @connection "$User@$address" }
        else {
            & ssh @connection "$User@$address" 'uname -a'
            if ($LASTEXITCODE -eq 0) {
                $env:MEMGOV_TARGET = $address
                Write-Host "Selected QNX target: $address (MEMGOV_TARGET)."
            }
        }
        if ($LASTEXITCODE -ne 0) { throw "Target command failed with exit code $LASTEXITCODE." }
        return
    }
    switch ($Action) {
        'start' {
            $t = Start-QemuTarget -Name $Name -MemoryMiB $MemoryMiB -Cpus $Cpus -Port $Port -IdentityFile $IdentityFile -ImageRepo $ImageRepo
            Write-Host "QEMU $($t.qemu_version) started: $($t.memory_mib) MiB, $($t.cpus) CPUs, SSH on 127.0.0.1:$($t.port), state in $($t.dir)"
            $w = Wait-QemuTarget $t
            Write-Host "console showed host key $($w.fingerprint) after $($w.console_s) s; root SSH after $($w.ssh_s) s: $($w.uname)"
            Write-Host "`nUse it from this repository:"
            Write-Host "  `$env:MEMGOV_SSH_CONFIG = '$($t.ssh_config)'"
            Write-Host "  ssh -F `$env:MEMGOV_SSH_CONFIG root@$($t.alias)"
            Write-Host "  scripts\deploy.ps1 -HostAddress $($t.alias)"
            Write-Host "Stop it: scripts\target.ps1 stop -Name $($t.name) [-RemoveDisk]"
        }
        'stop' {
            if (-not $Name) { throw 'stop needs -Name' }
            $t = Get-QemuTarget $Name
            Stop-QemuTarget $t -Graceful -RemoveDisk:$RemoveDisk
            Write-Host "stopped $Name$(if ($RemoveDisk) { ' and removed its disk' })"
        }
        'status' {
            if (-not (Test-Path $script:QemuStateRoot)) { Write-Host 'no QEMU targets'; return }
            Get-ChildItem $script:QemuStateRoot -Directory | ForEach-Object {
                $f = Join-Path $_.FullName 'target.json'
                if (Test-Path $f) {
                    $t = Get-Content -Raw $f | ConvertFrom-Json
                    $state = if (Get-OwnQemuProcess $t) { 'running' } else { 'stopped' }
                    Write-Host ("{0,-28} {1,-8} port {2,-6} {3} MiB  disk {4}" -f $t.name, $state, $t.port, $t.memory_mib, $(if (Test-Path $t.disk) { 'kept' } else { 'removed' }))
                }
            }
        }
        default { Write-Host 'usage: scripts\target.ps1 start|stop|status|connect|shell|studio [-Backend image|manual|ssh] [-HostAddress host] [-Name n] [-MemoryMiB 2048] [-Cpus 2] [-Port 0] [-IdentityFile key] [-ImageRepo dir] [-RemoveDisk]' }
    }
}
