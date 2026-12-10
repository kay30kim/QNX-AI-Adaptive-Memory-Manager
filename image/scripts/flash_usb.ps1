param([Parameter(Mandatory)][int]$DiskNumber,[string]$Confirmation)
$ErrorActionPreference = 'Stop'
function Candidate {
    $disk = Get-Disk -Number $DiskNumber
    $parts = @(Get-Partition -DiskNumber $DiskNumber -ErrorAction SilentlyContinue)
    $device = Get-CimInstance Win32_DiskDrive -Filter "Index=$DiskNumber"
    if ($disk.BusType -ne 'USB' -or $disk.IsBoot -or $disk.IsSystem -or $disk.IsReadOnly -or
        $disk.IsOffline -or $disk.IsClustered -or $disk.LogicalSectorSize -ne 512 -or
        !$disk.SerialNumber.Trim() -or !$disk.UniqueId -or !$device -or
        $device.Capabilities -notcontains 7 -or ($parts | Where-Object { $_.IsBoot -or $_.IsSystem })) {
        throw 'Destination must be an online, writable, uniquely identified removable USB disk with 512-byte sectors.'
    }
    $disk
}
$d = Candidate
$d | Format-List Number,Manufacturer,Model,FriendlyName,SerialNumber,UniqueId,Size,BusType,IsBoot,IsSystem
Get-Partition -DiskNumber $DiskNumber -ErrorAction SilentlyContinue | Format-Table DiskNumber,PartitionNumber,DriveLetter,Size,Type
$image = (Resolve-Path "$PSScriptRoot/../artifacts/disk.img").Path
$record = Get-Content "$PSScriptRoot/../artifacts/image.json" -Raw | ConvertFrom-Json
if ((Get-FileHash $image).Hash -ne $record.sha256 -or $d.Size -lt (Get-Item $image).Length) { throw 'Image checksum or capacity check failed.' }
$phrase = "ERASE USB $DiskNumber $($d.SerialNumber.Trim())"
if (!$Confirmation) { $Confirmation=Read-Host "All existing partitions on this USB will be overwritten. Type $phrase" }
if ($Confirmation -cne $phrase) { throw 'Cancelled' }
$again = Candidate
if ($again.UniqueId -ne $d.UniqueId -or $again.Size -ne $d.Size -or $again.SerialNumber -ne $d.SerialNumber) { throw 'Destination changed' }
# The PnP device interface path stays bound to the selected device across disk-number reuse.
$path = $again.Path
if (!$path.StartsWith('\\?\')) { throw 'Storage provider did not return a device interface path' }
$volumes = @(foreach ($part in @(Get-Partition -DiskNumber $DiskNumber -ErrorAction Stop)) {
    $paths = @($part.AccessPaths | Where-Object { $_ -and $_.StartsWith('\\?\Volume{') })
    if (!$paths.Count -and $part.DriveLetter) { throw 'Mounted partition has no identifiable volume path' }
    foreach ($v in $paths) { $v.TrimEnd('\') }
})
@'
"""Windows DASD writer. Called only after flash_usb.ps1 checks and confirms identity."""
import ctypes as c
from ctypes import wintypes as w
import hashlib, sys
from contextlib import ExitStack
from pathlib import Path

def main():
    image, checksum, path, number, *volumes = sys.argv[1:]
    k = c.WinDLL("kernel32", use_last_error=True)
    create = k.CreateFileW
    create.argtypes = [w.LPCWSTR,w.DWORD,w.DWORD,w.LPVOID,w.DWORD,w.DWORD,w.HANDLE]
    create.restype = w.HANDLE
    def check(ok):
        if not ok: raise c.WinError(c.get_last_error())
    def handle(name):
        h = create(name, 0xc0000000, 3, None, 3, 0x80000000, None)
        check(h != c.c_void_p(-1).value)
        stack.callback(k.CloseHandle,w.HANDLE(h))
        return w.HANDLE(h)
    def ioctl(h, code, out=None):
        n=w.DWORD()
        check(k.DeviceIoControl(h,code,None,0,out,c.sizeof(out) if out is not None else 0,c.byref(n),None))
    with ExitStack() as stack, Path(image).open("rb") as src:
        if hashlib.file_digest(src,"sha256").hexdigest().lower()!=checksum.lower(): raise ValueError("Image changed")
        src.seek(0)
        disk=handle(path)
        for volume in volumes:
            vol=handle(volume)
            ioctl(vol,0x90018)
            ioctl(vol,0x90020)
        # Query the bus and removable-media bit on the same open handle used for writing.
        query=(w.DWORD*3)(0,0,0)
        descriptor=c.create_string_buffer(4096)
        returned=w.DWORD()
        check(k.DeviceIoControl(disk,0x2d1400,c.byref(query),c.sizeof(query),descriptor,len(descriptor),c.byref(returned),None))
        if returned.value<32 or descriptor.raw[10]!=1 or int.from_bytes(descriptor.raw[28:32],"little")!=7:
            raise ValueError("Open device is not removable USB storage")
        ident=(w.DWORD*3)()
        ioctl(disk,0x2d1080,ident)
        if ident[0]!=7 or ident[1]!=int(number): raise ValueError("Disk identity mismatch")
        n=w.DWORD()
        size=0
        while block:=src.read(1024*1024):
            check(k.WriteFile(disk,block,len(block),c.byref(n),None))
            if n.value!=len(block): raise IOError("Short write")
            size+=n.value
        check(k.FlushFileBuffers(disk))
        check(k.SetFilePointerEx(disk,c.c_longlong(0),None,0))
        digest=hashlib.sha256()
        buf=c.create_string_buffer(1024*1024)
        while size:
            want=min(size,len(buf))
            check(k.ReadFile(disk,buf,want,c.byref(n),None))
            if n.value!=want: raise IOError("Short read")
            digest.update(buf.raw[:want])
            size-=want
        if digest.hexdigest().lower()!=checksum.lower(): raise IOError("USB readback checksum mismatch")
        print("Verified USB readback",digest.hexdigest())
if __name__=="__main__": main()

'@ | python - $image $record.sha256 $path $DiskNumber @volumes
if ($LASTEXITCODE) { throw 'USB write or readback failed. Do not boot this medium.' }


