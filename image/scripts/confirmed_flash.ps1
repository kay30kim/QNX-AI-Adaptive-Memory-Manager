param([Parameter(Mandatory)][int]$DiskNumber,[Parameter(Mandatory)][string]$Serial,[Parameter(Mandatory)][UInt64]$Capacity,[Parameter(Mandatory)][string]$ExpectedHash,[Parameter(Mandatory)][string]$Confirmation)
$ErrorActionPreference='Stop'
Set-Location (Join-Path $PSScriptRoot '..')
$d=Get-Disk -Number $DiskNumber
if ($d.SerialNumber.Trim() -cne $Serial -or $d.Size -ne $Capacity -or $d.BusType -ne 'USB' -or $d.IsSystem -or $d.IsBoot) { throw 'Previously confirmed USB identity changed' }
if ((Get-FileHash artifacts/disk.img).Hash -ne $ExpectedHash) {throw 'Image changed since confirmation'}
# Pass the exact device confirmation supplied by the operator.
Start-Transcript -Path ("logs/flash-"+(Get-Date -Format yyyyMMdd-HHmmss)+".txt")
try { & ./scripts/flash_usb.ps1 -DiskNumber $DiskNumber -Confirmation $Confirmation } finally { Stop-Transcript }


