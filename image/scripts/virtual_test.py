import subprocess,time
from pathlib import Path
root=Path(__file__).resolve().parents[1]
q=Path("C:/Program Files/qemu")
cmd=[str(q/"qemu-system-x86_64.exe"),"-machine","q35","-accel","tcg","-cpu","EPYC","-smp","2","-m","1536","-drive",f"if=pflash,format=raw,unit=0,readonly=on,file={q / 'share/edk2-x86_64-code.fd'}","-drive",f"if=pflash,format=raw,unit=1,snapshot=on,file={q / 'share/edk2-i386-vars.fd'}","-display","none","-serial","stdio","-monitor","none","-no-reboot","-device","nec-usb-xhci,id=usb,msi=off,msix=off","-drive",f"if=none,id=stick,file={root/'artifacts/disk.img'},format=raw,snapshot=on","-device","usb-storage,drive=stick,bus=usb.0,bootindex=1","-netdev","user,id=n","-device","e1000,netdev=n"]
with (root/"logs/qemu-serial.txt").open("wb") as log:
    p=subprocess.Popen(cmd,stdin=subprocess.PIPE,stdout=log,stderr=log)
    try:
        for i in range(12):
            time.sleep(5)
            if p.poll() is not None: break
            p.stdin.write(b"\r");p.stdin.flush()
            if b"Starting shell" in (root/"logs/qemu-serial.txt").read_bytes(): break
        if p.poll() is None:
            time.sleep(2)
            for command in ["uname -a","usb","mount","ifconfig -a","pidin ar | grep sshd","slog2info | grep -E 'umass|dhcpcd|ehci|uhci' | tail -30","smoke_test","validate_target.sh 10.0.2.2","echo VALIDATION_STATUS=$?","grep -E 'FAILED|unavailable' /dev/shmem/validation*.txt /persist/reports/validation*.txt"]:
                for byte in (command+"\n").encode():
                    p.stdin.write(bytes([byte]))
                    p.stdin.flush()
                    time.sleep(0.07)
                time.sleep(2)
            time.sleep(5)
    finally:
        if p.poll() is None: p.terminate()
        p.wait()





log=(root/"logs/qemu-serial.txt").read_bytes()
if b"Welcome to QNX" not in log or b"FIFO: ok" not in log:
    raise SystemExit("QNX boot or application smoke test incomplete")
if b"VALIDATION_STATUS=0" not in log:
    raise SystemExit("Guest booted; full target validation did not pass. See logs/qemu-serial.txt")
