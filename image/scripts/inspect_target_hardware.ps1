param([string]$OutputPath = "target-hardware.json")
function Collect([scriptblock]$Command) {
    try { & $Command } catch { @{ unavailable = $_.Exception.Message } }
}
$ErrorActionPreference = "Stop"
[ordered]@{
    system = Get-CimInstance Win32_ComputerSystem | Select-Object Manufacturer,Model,TotalPhysicalMemory
    os = Get-CimInstance Win32_OperatingSystem | Select-Object Caption,Version,OSArchitecture
    cpu = Get-CimInstance Win32_Processor | Select-Object Name,NumberOfCores,NumberOfLogicalProcessors
    board = Get-CimInstance Win32_BaseBoard | Select-Object Manufacturer,Product,Version
    bios = Get-CimInstance Win32_BIOS | Select-Object Manufacturer,SMBIOSBIOSVersion,ReleaseDate
    firmware = Collect { (Get-ComputerInfo -Property BiosFirmwareType).BiosFirmwareType.ToString() }
    secureBoot = Collect { Confirm-SecureBootUEFI }
    bitlocker = Collect { Get-BitLockerVolume | Select-Object MountPoint,VolumeStatus,ProtectionStatus }
    devices = Get-CimInstance Win32_PnPEntity | Where-Object { $_.PNPDeviceID -match '^(PCI|ACPI|USB)\\' } | Select-Object Name,PNPClass,HardwareID,Status
    disks = Get-Disk | Select-Object Number,Manufacturer,Model,FriendlyName,SerialNumber,Size,BusType,IsBoot,IsSystem
    partitions = Get-Partition | Select-Object DiskNumber,PartitionNumber,DriveLetter,Offset,Size,Type
} | ConvertTo-Json -Depth 6 | Set-Content -Encoding UTF8 -LiteralPath $OutputPath
