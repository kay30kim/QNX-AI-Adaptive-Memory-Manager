param([switch]$Inspect,[switch]$Configure,[switch]$Build,[switch]$Validate,[switch]$Flash,[switch]$All,[int]$DiskNumber=-1)
$ErrorActionPreference='Stop'
Push-Location $PSScriptRoot
try {
    $stamp=Get-Date -Format yyyyMMdd-HHmmss
    New-Item -ItemType Directory -Force logs,artifacts,bsp | Out-Null
    Start-Transcript -Path "logs/setup-$stamp.txt" | Out-Null
    function Checked([scriptblock]$Command) {
        & $Command
        if ($LASTEXITCODE -ne 0) { throw "Exit $LASTEXITCODE from $Command" }
    }
    if (!$PSBoundParameters.Count) { $Inspect=$true }
    if ($Inspect -or $All) {
        & ./scripts/inspect_target_hardware.ps1 -OutputPath "logs/host-$stamp.json"
        Get-Disk | Format-Table Number,FriendlyName,BusType,Size,IsBoot,IsSystem
        Checked { cmd /d /c 'call "%USERPROFILE%\qnx800\qnxsdp-env.bat" >nul && qcc -Vgcc_ntox86_64 tests/minimal.c -o artifacts/minimal && ntox86_64-readelf -h artifacts/minimal' }
    }
    if ($Configure -or $All -or $Build) {
        $archive=Join-Path $env:USERPROFILE 'qnx800/bsp/BSP_x86_64_be-800_SVN1032634_JBN836.zip'
        if (!(Test-Path $archive)) { throw "Install com.qnx.qnx800.bsp.hw.x86_64/0.5.0.00836T202610301504L into qnx800 with QNX Software Center" }
        if ((Get-FileHash $archive).Hash -ne 'EEDA94056565F2ADE76CB67D2F1EFEA96F32A68E0F3555D20B2A5E37A3B1C12F') { throw 'Unexpected BSP archive digest' }
        if (!(Test-Path bsp/Makefile)) { Checked { & (Join-Path $env:SystemRoot 'System32\tar.exe') -xf $archive -C bsp } }
        Checked { python scripts/configure.py }
    }
    if ($Build -or $All) {
        Checked { cmd /d /c 'call "%USERPROFILE%\qnx800\qnxsdp-env.bat" >nul && qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra tests/smoke_test.c -o artifacts/smoke_test && make -C bsp install' }
        Checked { cmd /d /c scripts\image.cmd }
    }
    if ($Validate -or $All -or $Flash) { Checked { python scripts/audit_elf.py }; Checked { python scripts/validate_image.py } }
    if ($Flash) {
        if ($DiskNumber -lt 0) { throw 'Identify the removable disk and specify -DiskNumber.' }
        & ./scripts/flash_usb.ps1 -DiskNumber $DiskNumber
    }
} finally { Stop-Transcript -ErrorAction SilentlyContinue | Out-Null; Pop-Location }
