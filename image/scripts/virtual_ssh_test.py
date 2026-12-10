"""Boot artifacts/disk.img in QEMU (snapshot, never modified) and log in over SSH through a host port forward.

Usage: python scripts/virtual_ssh_test.py [nic] [host_port] [disk]
nic defaults to e1000e (vmxnet3 also works; QEMU's legacy e1000 does not obtain a DHCP lease).
Pick a free host port; 2222 is often taken. Writes logs/qemu-ssh-<nic>.txt.
disk is ahci (default: the image as a SATA disk, so /persist mounts from /dev/hd0t179) or usb
(QEMU's usb-storage boots the loader, but QNX's devb-umass does not see it, so /persist is missing).
Checks qnxuser and root key logins with the hackathon repo's ssh options, /persist, /data/home and awk.
"""
import subprocess, sys, time
from pathlib import Path

root = Path(__file__).resolve().parents[1]
nic = sys.argv[1] if len(sys.argv) > 1 else "e1000e"
port = sys.argv[2] if len(sys.argv) > 2 else "22422"
disk = sys.argv[3] if len(sys.argv) > 3 else "ahci"
log_path = root / f"logs/qemu-ssh-{nic}.txt"
q = Path("C:/Program Files/qemu")
cmd = [str(q / "qemu-system-x86_64.exe"), "-machine", "q35", "-accel", "tcg", "-cpu", "EPYC", "-smp", "2", "-m", "1536",
       "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={q / 'share/edk2-x86_64-code.fd'}",
       "-drive", f"if=pflash,format=raw,unit=1,snapshot=on,file={q / 'share/edk2-i386-vars.fd'}",
       "-display", "none", "-serial", "stdio", "-monitor", "none", "-no-reboot",
       "-device", "nec-usb-xhci,id=usb,msi=off,msix=off",
       "-drive", f"if=none,id=stick,file={root / 'artifacts/disk.img'},format=raw,snapshot=on",
       *(["-device", "ide-hd,drive=stick,bus=ide.0,bootindex=1"] if disk == "ahci" else
         ["-device", "usb-storage,drive=stick,bus=usb.0,bootindex=1"]),
       "-netdev", f"user,id=n,hostfwd=tcp:127.0.0.1:{port}-:22", "-device", f"{nic},netdev=n"]
opts = ["-i", str(Path.home() / ".ssh/id_ed25519"), "-o", "IdentitiesOnly=yes", "-o", "StrictHostKeyChecking=no",
        "-o", f"UserKnownHostsFile={root / 'logs/known_hosts_vm'}", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10", "-o", "MACs=hmac-sha2-512"]
ssh = ["ssh", "-p", port, *opts, "qnxuser@127.0.0.1"]
ssh_root = ["ssh", "-p", port, *opts, "root@127.0.0.1"]

def send(p, text):
    for b in (text + "\n").encode():
        p.stdin.write(bytes([b])); p.stdin.flush(); time.sleep(0.07)

ok = False
with log_path.open("wb") as log:
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=log, stderr=log)
    try:
        for _ in range(24):
            time.sleep(5)
            if p.poll() is not None: break
            p.stdin.write(b"\r"); p.stdin.flush()
            if b"Starting shell" in log_path.read_bytes(): break
        deadline = time.time() + 180
        while time.time() < deadline and p.poll() is None:
            r = subprocess.run(ssh + ["echo SSH_LOGIN_OK; id; hostname"], capture_output=True, text=True, timeout=60)
            print("ssh rc", r.returncode, (r.stdout + r.stderr).strip()[-300:], flush=True)
            if "SSH_LOGIN_OK" in r.stdout:
                r = subprocess.run(["scp", "-P", port, *opts, str(root / "artifacts/minimal"), "qnxuser@127.0.0.1:/tmp/minimal"],
                                   capture_output=True, text=True, timeout=60)
                print("scp rc", r.returncode, flush=True)
                r = subprocess.run(ssh + ["chmod +x /tmp/minimal && /tmp/minimal; echo RUN_RC=$?"], capture_output=True, text=True, timeout=60)
                print("remote run:", r.stdout.strip(), flush=True)
                ok = "RUN_RC=0" in r.stdout
                r = subprocess.run(ssh_root + ["echo ROOT_LOGIN_OK; id; echo HOME=$HOME; mkdir -p /data/home/root/memgov && echo DATA_OK; "
                                               "ls -ld /data/home/root /data/home/qnxuser; df /persist; "
                                               "echo | awk '{print \"AWK_OK\"}'; pidin -F '%a %N' | awk '$2 ~ /^sshd$/ {print \"PIDIN_OK\", $1}'"],
                                   capture_output=True, text=True, timeout=60)
                print("root:", r.stdout.strip(), r.stderr.strip()[-300:], flush=True)
                ok = ok and all(x in r.stdout for x in ("ROOT_LOGIN_OK", "HOME=/data/home/root", "AWK_OK", "PIDIN_OK"))
                if disk == "ahci":
                    ok = ok and "DATA_OK" in r.stdout and "/dev/hd0t179" in r.stdout
                break
            time.sleep(10)
        send(p, "pidin ar | grep -E 'sshd|mdnsd|dns-sd'"); time.sleep(2)
        send(p, "slog2info | grep -i -E 'sshd|mdns|dhcpcd' | tail -20"); time.sleep(4)
    finally:
        if p.poll() is None: p.terminate()
        p.wait()
print("RESULT", "SSH_OK" if ok else "SSH_FAILED")
raise SystemExit(0 if ok else 1)
