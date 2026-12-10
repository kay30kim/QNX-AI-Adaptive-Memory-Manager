"""Validate the MBR, FAT chain, PE application, QNX6 superblock and packed partitions."""
import hashlib, json, struct
from pathlib import Path
from mmap import mmap, ACCESS_READ

root=Path(__file__).resolve().parents[1]
out=root/"artifacts"
base=root/"bsp/images/generic-uefi"
def require(ok, message):
    if not ok: raise ValueError(message)
def sha(path):
    with path.open("rb") as f: return hashlib.file_digest(f,"sha256").hexdigest()
def u16(b,i): return struct.unpack_from("<H",b,i)[0]
def u32(b,i): return struct.unpack_from("<I",b,i)[0]
with (out/"disk.img").open("rb") as f, mmap(f.fileno(),0,access=ACCESS_READ) as d:
    require(d[510:512]==b"\x55\xaa","MBR signature")
    entries=[]
    for i in range(4):
        p=446+16*i
        if d[p+4]: entries.append((d[p+4],512*u32(d,p+8),512*u32(d,p+12)))
    require([e[0] for e in entries]==[239,179],"Unexpected partition types")
    require(entries[0][1]>=512 and sum(entries[0][1:])<=entries[1][1] and sum(entries[1][1:])<=len(d),"Partition bounds")
    for (_,start,size),name in zip(entries,["part_uefi_boot.img","part_qnx_data.img"]):
        part=base/name
        require(part.stat().st_size==size,"Partition length")
        digest=hashlib.sha256()
        for off in range(0,size,1048576): digest.update(d[start+off:start+min(off+1048576,size)])
        require(digest.hexdigest()==sha(part),name+" content")
    q=entries[1][1]
    require(struct.pack("<I",0x68191122) in d[q:q+65536],"QNX6 superblock")
    b=entries[0][1]
    sector=u16(d,b+11); spc=d[b+13]; reserved=u16(d,b+14); fats=d[b+16]
    roots=u16(d,b+17); fatsecs=u16(d,b+22) or u32(d,b+36)
    require(sector==512 and spc>0 and d[b+510:b+512]==b"\x55\xaa","FAT BPB")
    fat=b+reserved*sector
    fixedroot=fat+fats*fatsecs*sector
    data=fixedroot+((roots*32+511)//512)*512
    clusters=(b+entries[0][2]-data)//(spc*sector)
    bits=32 if clusters>=65525 else 16 if clusters>=4085 else 12
    require(bits in (16,32),"Expected FAT16/32")
    def chain(c):
        seen=set()
        while 2<=c<clusters+2:
            require(c not in seen,"FAT loop")
            seen.add(c)
            p=data+(c-2)*spc*sector
            yield d[p:p+spc*sector]
            c=(u32(d,fat+4*c)&0xfffffff) if bits==32 else u16(d,fat+2*c)
        require(c>=(0xffffff8 if bits==32 else 0xfff8),"Invalid FAT chain terminator")
    directory=d[fixedroot:data] if roots else b"".join(chain(u32(d,b+44)))
    for name in [b"EFI        ",b"BOOT       ",b"BOOTX64 EFI"]:
        entry=next((directory[i:i+32] for i in range(0,len(directory),32) if directory[i:i+11]==name),None)
        require(entry is not None,"Missing "+repr(name))
        directory=b"".join(chain((u16(entry,20)<<16)|u16(entry,26)))
    image=directory[:u32(entry,28)]
    pe=u32(image,60)
    require(image[:2]==b"MZ" and image[pe:pe+4]==b"PE\0\0" and u16(image,pe+4)==0x8664 and u16(image,pe+24+68)==10,"EFI application header")
    require(image==(base/"x86_64-generic-uefi.efi").read_bytes(),"EFI payload mismatch")
    result=dict(bytes=len(d),partitions=entries,fat=bits,efi_bytes=len(image),sha256=sha(out/"disk.img"))
(out/"image.json").write_text(json.dumps(result,indent=2)+"\n")
print(json.dumps(result))
