"""Audit DT_NEEDED of packed ELF files using QNX dumpifs and readelf."""
import re,struct,subprocess,tempfile
from pathlib import Path
root=Path(__file__).resolve().parents[1]
binpath=Path.home()/"qnx800/host/win64/x86_64/usr/bin"
efi=root/"bsp/images/generic-uefi/x86_64-generic-uefi.efi"
items={}
for line in (root/"logs/ifs.txt").read_text().splitlines():
    m=re.match(r"\s*(\w+|----)\s+([\da-f]+)\s+----\s+([^ ]+)(?: -> (.*))?$",line)
    if m: items[m[3]]=m[4]
files=[p for p,link in items.items() if link is None and p.startswith(("bin/","sbin/","lib/","usr/","proc/boot/"))]
names={Path(p).name for p in items}
missing=[]
checked=0
with tempfile.TemporaryDirectory() as temp:
    flat=Path(temp)/"unpacked.bin"
    subprocess.run([str(binpath/"dumpifs.exe"),"-u",str(flat),str(efi)],stdout=subprocess.DEVNULL,check=True)
    data=flat.read_bytes()
    listing=(root/"logs/ifs.txt").read_text().splitlines()
    base=int(listing[1].split()[0],16)
    packed={}
    for line in listing:
        cols=line.split()
        if len(cols)==4 and re.fullmatch("[0-9a-f]+",cols[0]) and cols[2]=="----":
            start=int(cols[0],16)-base
            packed[cols[3]]=data[start:start+int(cols[1],16)]
    startup=packed["proc/boot/startup-script"]
    for expected in (b"pci_hw-AMD_x86.so",b"io-usb-otg",b"devb-umass",b"io-sock",b"-d\0ure\0-d\0urndis\0",b"hostname\0qnx-amd\0",b"devb-ahci",b"dhcpcd",b"mdnsd"):
        if expected not in startup: raise ValueError("Missing boot command "+repr(expected))
    for unwanted in (b"devb-nvme",b"blk-start.sh",b"pci_hw-Intel_x86.so"):
        if unwanted in startup: raise ValueError("Unexpected storage/PCI startup "+repr(unwanted))
    for path in ("usr/sbin/qconn","usr/sbin/sshd","usr/libexec/sftp-server","lib/dll/devu-hcd-xhci.so","lib/dll/devs-ure.so","lib/dll/devs-urndis.so","usr/sbin/mdnsd","usr/bin/dns-sd","usr/bin/awk","sbin/devb-ahci","sbin/dhcpcd-hooks/10-mdnsd","etc/qnx-sshd-volatile.conf","proc/boot/procnto-smp-instr","lib/dll/pci/pci_hw-AMD_x86.so.3.0"):
        if path not in packed: raise ValueError("Missing "+path)
    for path,source in (("usr/bin/validate_target.sh","scripts/validate_target.sh"),("etc/qnx-sshd.conf","config/sshd_config"),("etc/qnx-authorized-key","config/operator.pub")):
        if packed[path].splitlines()!= (root/source).read_bytes().splitlines(): raise ValueError("Packed content mismatch: "+path)
    if not all(x in packed["proc/boot/.storage-server.sh"] for x in (b"/dev/umass0t179",b"/dev/hd0t179",b"-o sync=optional")): raise ValueError("Unexpected USB mount script")
    for line in listing:
        fields=line.split()
        if len(fields)!=4 or fields[0]=="----" or fields[3] not in files: continue
        start=int(fields[0],16)-base
        if data[start:start+4]!=b"\x7fELF": continue
        body=data[start:start+int(fields[1],16)]
        u=lambda fmt, off: struct.unpack_from("<"+fmt,body,off)
        phoff,=u("Q",32)
        ents,count=u("HH",54)
        segments=[u("IIQQQQQQ",phoff+i*ents) for i in range(count)]
        dynamic=next((ph for ph in segments if ph[0]==2),None)
        checked+=1
        if dynamic is None: continue
        values=[]
        for pos in range(dynamic[2],dynamic[2]+dynamic[5],16):
            tag,value=u("QQ",pos)
            if tag==0: break
            values.append((tag,value))
        needed=[v for t,v in values if t==1]
        if not needed: continue
        table=next(v for t,v in values if t==5)
        seg=next(ph for ph in segments if ph[0]==1 and ph[3]<=table<ph[3]+ph[5])
        for v in needed:
            i=seg[2]+table-seg[3]+v
            lib=body[i:body.index(b"\0",i)].decode()
            if lib not in names: missing.append((fields[3],lib))
    if checked<100: raise ValueError("Incomplete ELF audit")
print("Packed ELF files inspected:",checked)
for owner,lib in missing: print(owner,"requires",lib)
if missing: raise SystemExit(1)

