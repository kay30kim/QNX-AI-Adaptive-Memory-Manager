<#
.SYNOPSIS
Writes artifacts\disk.img to the QNX USB stick and verifies every written byte.

.DESCRIPTION
Selects the only USB disk that is neither a boot nor a system disk and can hold the image
(or the one given with -DiskNumber), elevates itself through UAC and writes the image with
scripts\confirmed_flash.ps1, which re-checks the disk identity, locks its volumes, writes,
reads the image back and compares SHA-256. The transcript is saved as logs\flash-*.txt.

  .\flash.ps1               write the current image to the single USB stick
  .\flash.ps1 -Build        rebuild and validate the image first
  .\flash.ps1 -WhatIf       only show which disk would be erased
  .\flash.ps1 -DiskNumber 2 choose the disk when several USB disks are connected
#>
param([int]$DiskNumber = -1, [switch]$Build, [switch]$WhatIf)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$image = Join-Path $root 'artifacts\disk.img'

if ($Build) {
    & powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $root 'build-image.ps1') -Build -Validate
    if ($LASTEXITCODE) { throw 'Build or validation failed' }
}
if (!(Test-Path $image)) { throw "Missing $image. Run .\flash.ps1 -Build" }
$record = Get-Content (Join-Path $root 'artifacts\image.json') -Raw | ConvertFrom-Json
$hash = (Get-FileHash $image -Algorithm SHA256).Hash
if ($hash -ne $record.sha256.ToUpper()) { throw 'artifacts\disk.img does not match artifacts\image.json. Run .\flash.ps1 -Build' }
$size = (Get-Item $image).Length

$usb = @(Get-Disk | Where-Object { $_.BusType -eq 'USB' -and -not $_.IsBoot -and -not $_.IsSystem -and $_.Size -ge $size })
if ($DiskNumber -ge 0) { $usb = @($usb | Where-Object Number -eq $DiskNumber) }
if ($usb.Count -ne 1) {
    Get-Disk | Format-Table Number, FriendlyName, SerialNumber, BusType, Size, IsBoot, IsSystem -AutoSize | Out-Host
    if ($usb.Count) { throw 'More than one USB disk is connected. Pass -DiskNumber N.' }
    throw 'No USB disk that is not a boot/system disk and can hold the image was found.'
}
$disk = $usb[0]
$serial = $disk.SerialNumber.Trim()
if (!$serial) { throw "Disk $($disk.Number) reports no serial number; it cannot be identified safely." }
Write-Host ("Target: disk {0}, {1}, serial {2}, {3:N1} GB. Everything on it will be erased." -f $disk.Number, $disk.FriendlyName, $serial, ($disk.Size / 1GB))
Write-Host "Image:  $image  SHA-256 $hash"
if ($WhatIf) { return }

$flashArgs = @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', (Join-Path $root 'scripts\confirmed_flash.ps1'),
    '-DiskNumber', $disk.Number, '-Serial', $serial, '-Capacity', $disk.Size, '-ExpectedHash', $hash,
    '-Confirmation', "ERASE USB $($disk.Number) $serial")
$started = Get-Date
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if ($admin) {
    & powershell @flashArgs
    $code = $LASTEXITCODE
} else {
    Write-Host 'Requesting administrator rights (accept the UAC prompt)...'
    $line = ($flashArgs | ForEach-Object { if ("$_" -match '\s') { '"' + $_ + '"' } else { "$_" } }) -join ' '
    $code = (Start-Process powershell.exe -Verb RunAs -ArgumentList $line -Wait -PassThru).ExitCode
}
$log = Get-ChildItem (Join-Path $root 'logs\flash-*.txt') -ErrorAction SilentlyContinue |
    Where-Object LastWriteTime -ge $started | Sort-Object LastWriteTime | Select-Object -Last 1
$verified = $log -and (Select-String -Path $log.FullName -Pattern "Verified USB readback $($hash.ToLower())" -Quiet)
if ($log) { Write-Host "Log: $($log.FullName)" }
if ($code -ne 0 -or -not $verified) { throw 'The write failed or could not be verified. Do not boot this USB.' }
Write-Host "USB written and verified (readback SHA-256 $($hash.ToLower()))."
Write-Host 'Eject it safely, plug it into the laptop and boot it with F12 (Secure Boot disabled).'
