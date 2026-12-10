from pathlib import Path
import re, zipfile, hashlib
root = Path(__file__).resolve().parents[1]
sdp = Path.home() / "qnx800"
archive, = (sdp/"bsp").glob("*JBN836.zip")
p = "images/generic-uefi/x86_64-generic-uefi.build"
with zipfile.ZipFile(archive) as z:
    source = z.read(p).decode().replace("\r\n","\n")
s = source.replace("PCI_HW_MODULE=/lib/dll/pci/pci_hw-Intel_x86.so","PCI_HW_MODULE=/lib/dll/pci/pci_hw-AMD_x86.so")
s = re.sub(r"^.*(?:ksh /proc/boot/(?:blk-start|customize_startup).sh|Starting qconn daemon|^    qconn$|^/sbin/devb-(?:nvme|ahci|eide|sdmmc)=|^/lib/dll/pci/pci_hw-Intel).*\n","",s,flags=re.M)
s = re.sub(r"blk-start.sh=\{.*?^\}","",s,flags=re.M|re.S)
storage = """#!/bin/ksh
dev=
i=0
while [ -z "$dev" ] && [ $i -lt 12 ]; do
    for d in /dev/umass0t179 /dev/hd0t179; do
        if [ -e $d ]; then dev=$d; break; fi
    done
    if [ -z "$dev" ]; then sleep 1; fi
    i=$((i+1))
done
[ -n "$dev" ] || exit 1
mount -t qnx6 -o sync=optional $dev /persist || exit 1
if [ ! -f /persist/qnx-amd-volume ]; then umount /persist; exit 1; fi
umask 077
mkdir -p /persist/ssh /persist/reports /persist/home /persist/root
chown qnxuser:qnxuser /persist/home
slog2info > /persist/reports/boot-$(date +%Y%m%d-%H%M%S).log
"""
s = re.sub(r"(\.storage-server.sh = \{\n).*?^\}",lambda m:m[1]+storage+"}",s,flags=re.M|re.S)
ssh = """#!/bin/ksh
conf=/etc/qnx-sshd.conf
key=/persist/ssh/host_ed25519
if [ ! -f /persist/qnx-amd-volume ]; then
    echo "SSH: /persist unavailable, using a temporary host key for this boot"
    conf=/etc/qnx-sshd-volatile.conf
    key=/dev/shmem/ssh_host_ed25519
fi
[ -s $key ] || ssh-keygen -q -t ed25519 -N "" -f $key || exit 1
echo "SSH host key: $(ssh-keygen -l -f $key.pub)"
/usr/sbin/sshd -t -f $conf && /usr/sbin/sshd -f $conf
"""
s = re.sub(r"(\.ssh-server.sh=\{\n).*?^\}",lambda m:m[1]+ssh+"}",s,flags=re.M|re.S)
s=s.replace("/home/qnxuser:/bin/sh","/persist/home:/bin/sh")
# The hackathon repo (memgov) runs as root from /data/home/root/memgov; root's files stay apart from qnxuser's home.
assert s.count("root:x:0:0:Superuser:/root:/bin/sh")==1
s=s.replace("root:x:0:0:Superuser:/root:/bin/sh","root:x:0:0:Superuser:/data/home/root:/bin/sh")
# QEMU q35 exposes its disk through AHCI. The AMD laptop target has no AHCI controller, and the NVMe driver stays out.
assert s.count("    devb-umass cam pnp dos exe=all disk name=umass\n")==1
s=s.replace("    devb-umass cam pnp dos exe=all disk name=umass\n","    devb-umass cam pnp dos exe=all disk name=umass\n    display_msg \"Starting devb-ahci ...\"\n    devb-ahci\n")
s=s.replace("    dhcpcd -bqq","    ksh /proc/boot/runtime.sh\n    dhcpcd -bqq\n    mdnsd &")
# Fixed host name: sent to the DHCP server and announced as qnx-amd.local over mDNS.
s=s.replace('    display_msg "Starting networking ..."','    hostname qnx-amd\n    display_msg "Starting networking ..."')
assert s.count("hostname qnx-amd")==1 and s.count("mdnsd &")==1
dhcpcd_conf=[l for l in (sdp/"target/qnx/etc/dhcpcd.conf").read_text().splitlines() if l.strip() and not l.lstrip().startswith("#")]
assert not any(c in l for l in dhcpcd_conf for c in "{}")
s=s.replace("/etc/dhcpcd.conf=${QNX_TARGET}/etc/dhcpcd.conf\n","/etc/dhcpcd.conf={\n"+"\n".join(dhcpcd_conf+["hostname"])+"\n}\n")
assert "\nhostname\n}" in s
s=s.replace('    reopen /dev/ser1', '''    devc-con -n 1
    ksh -c "waitfor /dev/con1 2 && on -t /dev/con1 /bin/ksh" &
    reopen /dev/ser1''')
s=s.replace("chown qnxuser:qnxuser /persist/home","chown qnxuser:qnxuser /persist/home /persist/reports")
s=s.replace("\n/sbin/dhcpcd-run-hooks=", "\n[perms=0555] /sbin/dhcpcd-run-hooks=")
# USB Ethernet fallback: Realtek RTL8152/8153/8156 adapters (ure) and phone USB tethering (urndis; NCM/ECM uses cdce).
s,n=re.subn(r"^(    io-sock .*-m usb .*-d smsc)[ \t]*$",r"\1 -d ure -d urndis",s,flags=re.M)
assert n==1
s=s.replace("/lib/dll/devs-smsc.so=devs-smsc.so\n","/lib/dll/devs-smsc.so=devs-smsc.so\n/lib/dll/devs-ure.so=devs-ure.so\n/lib/dll/devs-urndis.so=devs-urndis.so\n")
assert "devs-ure.so=devs-ure.so" in s
s += """
/sbin/devc-con=devc-con
/usr/lib/libunwind-nto.so=libunwind-nto.so
/usr/lib/libunwind-x86_64.so=libunwind-x86_64.so
/usr/lib/libunwind.so=libunwind.so
/usr/lib/liblzma.so=liblzma.so
[type=dir] /persist
[type=link] /data/home/root=/persist/root
[type=link] /data/home/qnxuser=/persist/home
/usr/bin/awk=awk
/sbin/devb-ahci=devb-ahci
[type=dir] /runtime
[type=link] /var/run=/runtime/run
[type=link] /var/db=/runtime/db
[perms=0555] runtime.sh={
#!/bin/ksh
devf-ram -i 9,0 -s0,16m
waitfor /dev/fs9p0 || exit 1
flashctl -p /dev/fs9p0 -e -f -n /runtime -m || exit 1
mkdir -p /runtime/run/mdnsd /runtime/db
}

/usr/sbin/mdnsd=mdnsd
/usr/bin/dns-sd=dns-sd
/usr/lib/libdns_sd.so.1=libdns_sd.so.1
[perms=0444] /sbin/dhcpcd-hooks/10-mdnsd={
# Runs before 20-resolv.conf. On a new IPv4 lease: show the address on the local
# console, restart mdnsd and publish qnx-amd.local plus the SSH service. This mdnsd
# build does not advertise the host name by itself, so dns-sd -P registers it.
case "$reason" in
BOUND|REBOOT|STATIC)
    echo "qnx-amd: $interface $new_ip_address  (ssh qnx-amd)" 2>/dev/null >/dev/con1
    /bin/slay -f -Q dns-sd >/dev/null 2>&1
    /bin/slay -f -Q mdnsd >/dev/null 2>&1
    /usr/sbin/mdnsd </dev/null >/dev/null 2>&1 &
    (sleep 2; exec /usr/bin/dns-sd -P qnx-amd _ssh._tcp local 22 qnx-amd.local "$new_ip_address") </dev/null >/dev/null 2>&1 & ;;
esac
}

[perms=0444 uid=0 gid=0] /etc/qnx-authorized-key=../../../config/operator.pub
[perms=0444 uid=0 gid=0] /etc/qnx-sshd.conf=../../../config/sshd_config
[perms=0555] /usr/bin/smoke_test=../../../artifacts/smoke_test
[perms=0555] /usr/bin/validate_target.sh=../../../scripts/validate_target.sh
"""
key=(Path.home()/".ssh/id_ed25519.pub").read_text().split()
assert key[0]=="ssh-ed25519" and len(key)>=2
(root/"config/operator.pub").write_text(" ".join(key[:2])+"\n")
# Same SSH policy with a RAM host key, used only when /persist does not mount.
sshd_conf=(root/"config/sshd_config").read_text()
assert "HostKey /persist/ssh/host_ed25519\n" in sshd_conf and not any(c in sshd_conf for c in "{}")
s+="[perms=0444 uid=0 gid=0] /etc/qnx-sshd-volatile.conf={\n"+sshd_conf.replace("HostKey /persist/ssh/host_ed25519","HostKey /dev/shmem/ssh_host_ed25519")+"}\n"
(root/"bsp"/p).write_bytes(s.encode())
for name, body in {
"part_uefi_boot.build":"[num_sectors=131072 sec_per_clus=1]\nEFI/BOOT/BOOTX64.EFI=x86_64-generic-uefi.efi\n",
"part_qnx_data.build":"[num_sectors=819200]\n[blksize=4096]\n/qnx-amd-volume={\nQNX AMD bring-up USB\n}\n",
"disk.cfg":"""[heads=64]
[sectors_per_track=32]
[sector_size=512]
[start_at_cylinder=1]
[cylinders=465]
[partition=1 type=239] "part_uefi_boot.img"
[partition=2 type=179] "part_qnx_data.img"
""",
}.items(): (root/"config"/name).write_bytes(body.encode())






