"""Interactive QNX console with an isolated disk overlay and pinned local SSH.

Only memgov-guard is started automatically. Applications are launched by the
user in QNX. Session metadata is shared with the Windows menu/Studio launcher.
"""
import argparse
import ctypes
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))
from recording_io import publish

BASE = ROOT / '.build/manual-qnx'
SESSION = BASE / 'session.json'
QEMU = Path(os.environ.get('ProgramFiles', 'C:/Program Files')) / 'qemu/qemu-system-x86_64.exe'


def require(condition, message):
    if not condition:
        raise ValueError(message)


def process_identity(pid):
    """PID reuse-safe Windows identity; never inspect credentials or command text."""
    if os.name != 'nt':
        raise OSError('This launcher currently supports Windows hosts')
    from ctypes import wintypes
    kernel = ctypes.WinDLL('kernel32', use_last_error=True)
    kernel.OpenProcess.argtypes = (wintypes.DWORD, wintypes.BOOL, wintypes.DWORD)
    kernel.OpenProcess.restype = wintypes.HANDLE
    kernel.CloseHandle.argtypes = (wintypes.HANDLE,)
    kernel.GetExitCodeProcess.argtypes = (wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD))
    kernel.GetProcessTimes.argtypes = (wintypes.HANDLE,) + (ctypes.POINTER(wintypes.FILETIME),) * 4
    kernel.QueryFullProcessImageNameW.argtypes = (wintypes.HANDLE, wintypes.DWORD, wintypes.LPWSTR, ctypes.POINTER(wintypes.DWORD))
    handle = kernel.OpenProcess(0x1000, False, pid)
    if not handle:
        error = ctypes.get_last_error()
        if error in (87, 1168):  # Invalid/nonexistent PID, not an inaccessible live process.
            return None
        raise ctypes.WinError(error)
    try:
        def exited():
            code = wintypes.DWORD()
            return kernel.GetExitCodeProcess(handle, ctypes.byref(code)) and code.value != 259
        if exited():
            return None
        values = [wintypes.FILETIME() for _ in range(4)]
        if not kernel.GetProcessTimes(handle, *(ctypes.byref(v) for v in values)):
            raise ctypes.WinError(ctypes.get_last_error())
        size = wintypes.DWORD(32768)
        buffer = ctypes.create_unicode_buffer(size.value)
        if not kernel.QueryFullProcessImageNameW(handle, 0, buffer, ctypes.byref(size)):
            if exited():
                return None
            raise ctypes.WinError(ctypes.get_last_error())
        return {'created': (values[0].dwHighDateTime << 32) | values[0].dwLowDateTime,
                'executable': str(Path(buffer.value).resolve())}
    finally:
        kernel.CloseHandle(handle)


def same_process(session, current):
    expected = session.get('process_identity')
    return bool(expected and current and expected['created'] == current['created']
                and os.path.normcase(expected['executable']) == os.path.normcase(current['executable']))


def stop_session(path):
    session = json.loads(path.read_text(encoding='utf-8-sig'))
    require(session.get('owner') == 'manual_qnx.py', 'Session is not owned by this launcher')
    pid = session.get('qemu_pid')
    current = process_identity(pid) if pid else None
    if current:
        require(same_process(session, current), 'PID was reused; refusing to stop another process')
        # taskkill targets only the verified process, never a name or unrelated tree.
        subprocess.run(['taskkill', '/PID', str(pid), '/F'], check=True)
    session['status'] = 'stopped'
    session['stopped_at_utc'] = utc_now()
    publish(path, session)


def utc_now():
    return time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())


def available_port(port):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        # Fail before touching a currently running VM/forwarded port.
        if hasattr(socket, 'SO_EXCLUSIVEADDRUSE'):
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        listener.bind(('127.0.0.1', port))


def public_key(path):
    fields = path.read_text(encoding='utf-8').strip().split()
    require(len(fields) >= 2 and fields[0] in ('ssh-ed25519', 'ssh-rsa', 'ecdsa-sha2-nistp256'),
            'Unsupported or invalid SSH public key')
    return ' '.join(fields[:2])


def ensure_key(path):
    if not path.exists():
        require(not Path(str(path) + '.pub').exists(), 'Public key exists without its private key')
        path.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', str(path)], check=True)
    require(Path(str(path) + '.pub').is_file(), 'SSH identity requires its matching .pub file')
    return path.resolve()


def select_identity(explicit=None):
    if explicit:
        path = Path(explicit).expanduser().resolve()
        require(path.is_file() and Path(str(path) + '.pub').is_file(), 'Identity and matching .pub file are required')
        return path
    for name in ('id_ed25519', 'id_ecdsa', 'id_rsa'):
        path = Path.home() / '.ssh' / name
        if path.is_file() and Path(str(path) + '.pub').is_file():
            return path.resolve()
    return ensure_key(BASE / 'client_ed25519')


def ssh_arguments(session, command=None):
    args = ['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=2', '-o', 'IdentitiesOnly=yes',
            '-o', 'StrictHostKeyChecking=yes', '-o', 'UserKnownHostsFile=' + session['known_hosts'],
            '-o', 'LogLevel=ERROR', '-i', session['identity'], '-p', str(session['port']),
            session['user'] + '@' + session['host']]
    return args + ([command] if command else [])


def transform_startup(text):
    shell = 'on  -d -t /dev/ser1 ksh -l'
    sshd = ' /system/bin/sshd -f /system/etc/ssh/sshd_config'
    require(text.count(shell) == 1 and text.count(sshd) == 1, 'Unsupported startup.sh template')
    text = text.replace(shell, '# The manual console starts after service preparation.')
    text = text.replace(sshd, '# Dedicated pinned-key sshd is started by manual-setup.sh.')
    return text + '\n/proc/boot/sh /proc/boot/manual-setup.sh\n'


def setup_script():
    return '''#!/bin/sh
set -e
umask 022
mkdir -p /data/home/root/memgov /data/home/qnxuser/memgov-demo
for n in memgov memgovctl memgov-guard memgov_policy_test memgov-cockpit.conf memgov-battery.conf memgov-static.conf memgov-elastic.conf memgov-manual.conf; do
    cp /proc/boot/$n /data/home/root/memgov/$n
done
cd /data/home/qnxuser/memgov-demo
for n in cluster mem-hog memload ota-verify tile-service ota-fixture.bin; do
    cp /proc/boot/$n ./$n
done
cp /proc/boot/cockpit-nav-cache ./nav-cache
for n in ota-whole ota-stream ota-adaptive; do ln -f ota-verify $n; done
for n in media-indexer ota-update; do ln -f mem-hog $n; done
for n in map-tiles media-thumbs; do ln -f tile-service $n; done
for n in camera-pipeline voice-assistant hmi-app telemetry-logger browser map-updater plugin-host ipc-broker; do ln -f memload $n; done
chmod 755 /data/home/root/memgov /data/home/qnxuser/memgov-demo
chown -R qnxuser /data/home/qnxuser/memgov-demo
printf '\\nexport PATH=/proc/boot:/system/bin:/bin:/usr/bin\\n' >> /data/home/root/.profile
cd /data/home/root
umask 077
set +e
/system/bin/sshd -f /proc/boot/manual-sshd.conf -E /dev/shmem/manual-sshd.log
if [ $? -ne 0 ]; then
    echo "Manual SSH failed; inspect /dev/shmem/manual-sshd.log"
fi
/proc/boot/memgov-guard -- /proc/boot/memgov -c /proc/boot/memgov-manual.conf -s /dev/shmem/manual-state > /dev/shmem/memgov-guard.log 2>&1 &
waitfor /dev/memgov 10
echo ""
echo "QNX manual lab ready. No applications have been started."
echo "Commands: run-safety &   run-nav &   run-media &   run-pressure"
echo "Observe: memgovctl top    (Ctrl+C returns to the shell)"
echo "Details: cat /proc/boot/manual-help.txt"
echo "QEMU exit: Ctrl+A, then X. Disk changes are discarded."
echo ""
on -d -t /dev/ser1 ksh -l
'''


def build_image(out, identity, host_key):
    vm = ROOT.parent / 'qnx-hello-vm'
    config = json.loads((ROOT / 'qnx.local.json').read_text(encoding='utf-8-sig'))
    sdk = Path(config['SdkEnv'])
    require(sdk.is_file(), 'QNX SDP environment script is missing')
    base = (vm / 'output/build/ifs.build').read_text(encoding='utf-8')
    require(base.count('/proc/boot/hello\n') == 1, 'Unsupported IFS template')
    require(base.count('startup.sh=output/build/startup.sh') == 1, 'Unsupported startup mapping')
    # These are copied generated files. Neither the sibling image nor disk is edited.
    startup = transform_startup((vm / 'output/build/startup.sh').read_text(encoding='utf-8'))
    (out / 'startup.sh').write_text(startup, encoding='ascii', newline='\n')
    (out / 'manual-setup.sh').write_text(setup_script(), encoding='ascii', newline='\n')
    (out / 'authorized_keys').write_text(public_key(Path(str(identity) + '.pub')) + '\n', encoding='ascii')
    sshd = '''Port 22
HostKey /proc/boot/manual-host-key
AuthorizedKeysFile /proc/boot/manual-authorized-keys
PubkeyAuthentication yes
PasswordAuthentication no
KbdInteractiveAuthentication no
PermitRootLogin prohibit-password
UsePAM no
StrictModes yes
SetEnv PATH=/proc/boot:/system/bin:/bin:/usr/bin
PidFile /dev/shmem/manual-sshd.pid
Subsystem sftp /system/bin/sftp-server
SshdSessionPath /system/bin/sshd-session
SshdAuthPath /system/bin/sshd-auth
'''
    (out / 'sshd.conf').write_text(sshd, encoding='ascii', newline='\n')
    binary_names = ('memgov', 'memgov-guard', 'memgovctl', 'memgov_policy_test', 'memory_workload', 'memload',
                    'cluster', 'mem-hog', 'tile-service', 'ota-verify')
    files = {name: (ROOT / '.build/qnx' / name, '0755') for name in binary_names}
    files['cockpit-nav-cache'] = (ROOT / '.build/qnx/nav-cache', '0755')
    files['pressure-load'] = (ROOT / '.build/qnx/memload', '0755')
    # Map distinct executable names, as the multi-app benchmark does. A symlink
    # would let procfs resolve the target name and bypass the configured class.
    for name in ('safety-ui', 'nav-cache', 'media-cache'):
        files[name] = (ROOT / '.build/qnx/memory_workload', '0755')
    for name in ('cockpit', 'battery', 'static', 'elastic'):
        files[f'memgov-{name}.conf'] = (ROOT / 'config' / f'memgov-{name}.conf', '0444')
    fixture = out / 'ota-fixture.bin'
    fixture.write_bytes(bytes(range(256)) * 32768 + bytes(range(37)))
    files[fixture.name] = (fixture, '0444')
    help_file = out / 'manual-help.txt'
    help_file.write_text('''QNX manual lab
==============
The governor starts automatically; applications start only when requested.
run-safety > /tmp/manual-safety.log 2>&1 &
run-nav > /tmp/manual-nav.log 2>&1 &
run-media > /tmp/manual-media.log 2>&1 &
run-pressure
memgovctl top
memgovctl status
memgovctl stream 0 > /tmp/manual-telemetry.ndjson
Stop these apps and pressure, waiting for exit: reset-manual-apps

The three run-* cache clients report request/cache health to memgov. Their
classes are critical, normal and background. Ctrl+C stops a foreground app.
Logs and disk writes disappear when this snapshot VM exits.

Baseline/rules/solver comparisons are selected in Windows Studio. The QNX
helpers start applications only; they do not call OpenAI or select a planner.
Legacy Studio scenarios have their own workloads in
/data/home/qnxuser/memgov-demo and configs in /data/home/root/memgov.
Their nav-cache is a different executable from the adaptive run-nav client.
Do not mix a Studio battery run with manually started cache clients.
''', encoding='ascii')
    files[help_file.name] = (help_file, '0444')
    files.update({'manual-setup.sh': (out / 'manual-setup.sh', '0755'),
                  'manual-sshd.conf': (out / 'sshd.conf', '0600'),
                  'manual-authorized-keys': (out / 'authorized_keys', '0444'),
                  'manual-host-key': (host_key, '0600'),
                  'memgov-manual.conf': (ROOT / 'config/memgov-multi.conf', '0444')})
    for short, name, blocks in (('safety', 'safety-ui', 32), ('nav', 'nav-cache', 128), ('media', 'media-cache', 192)):
        script = (f'#!/bin/sh\nexec /proc/boot/{name} --mode cache --memgov --live-cache '
                  f'--bytes 65536 --pool-blocks {blocks} --cache-bytes {blocks * 65536} '
                  f'--keys {blocks} --requests 30000 --interval-ms 20 "$@"\n')
        helper = out / ('run-' + short)
        helper.write_text(script, encoding='ascii', newline='\n')
        files[helper.name] = (helper, '0755')
    helper = out / 'run-pressure'
    helper.write_text('#!/bin/sh\nexec /proc/boot/pressure-load --pattern step --base-mib 0 --peak-mib 600 --start-s 5 --hold-s 20 --seconds 30 --chunk-mib 1 --cooperative 0 "$@"\n', encoding='ascii', newline='\n')
    files['run-pressure'] = (helper, '0755')
    helper = out / 'reset-manual-apps'
    helper.write_text('''#!/bin/sh
for name in safety-ui nav-cache media-cache pressure-load; do
    slay -s TERM "$name" >/dev/null 2>&1
done
i=0
while pidin -F %N | grep -qE '^(safety-ui|nav-cache|media-cache|pressure-load)$'; do
    if [ "$i" -ge 15 ]; then echo "Applications did not stop; inspect pidin." >&2; exit 1; fi
    sleep 1
    i=$((i+1))
done
echo "Manual applications stopped. Start fresh commands for the next comparison."
''', encoding='ascii', newline='\n')
    files[helper.name] = (helper, '0755')
    base = base.replace('/proc/boot/hello\n', '# Applications are started manually.\n', 1)
    base = base.replace('startup.sh=output/build/startup.sh', 'startup.sh=' + (out / 'startup.sh').as_posix())
    base = base.replace('[image=20m]', '[image=96m]')
    for name, (path, permissions) in files.items():
        require(path.is_file(), 'Missing manual guest input: ' + name)
        base += f'\n[uid=0 gid=0 perms={permissions}] /proc/boot/{name}={path.as_posix()}\n'
    (out / 'manual.build').write_text(base, encoding='ascii', newline='\n')
    target = sdk.parent / 'target/qnx'
    batch = (f'@echo off\ncall "{sdk}" >nul\n@echo off\nif errorlevel 1 exit /b 1\n'
             f'cd /d "{vm}"\nset "MKFS_PATH={target}/x86_64;{target}/x86_64/boot/sys;{target};."\n'
             f'set "PROCESSOR=x86_64"\nmkifs -o "{out}" "{out / "manual.build"}" "{out / "manual.bin"}"\nexit /b %errorlevel%\n')
    (out / 'build.cmd').write_text(batch, encoding='ascii')
    subprocess.run(['cmd', '/d', '/c', str(out / 'build.cmd')], check=True,
                   env={k:v for k,v in os.environ.items() if k != 'OPENAI_API_KEY'})
    return vm / 'output/disk-qemu.vmdk'


def qemu_arguments(out, disk, port, ram, headless):
    require(',' not in str(disk), 'Disk path cannot contain a comma')
    args = [str(QEMU), '-cpu', 'max', '-m', str(ram), '-smp', '2', '-kernel', str(out / 'manual.bin'),
            '-drive', f'file={disk},if=ide', '-snapshot',
            '-netdev', f'user,id=manual,hostfwd=tcp:127.0.0.1:{port}-:22',
            '-device', 'virtio-net-pci,netdev=manual']
    return args + (['-display', 'none', '-monitor', 'none', '-serial', 'file:' + str(out / 'boot.log')]
                   if headless else ['-nographic'])


def main(args):
    path = args.session_file.resolve()
    path.parent.mkdir(parents=True, exist_ok=True)
    if args.stop:
        stop_session(path)
        return 0
    if path.exists():
        previous = json.loads(path.read_text(encoding='utf-8-sig'))
        pid = previous.get('qemu_pid')
        require(not (pid and same_process(previous, process_identity(pid))),
                'This manual session is already running; use its console or choose a separate session file')
    if not args.build_only:
        available_port(args.port)
    require(QEMU.is_file(), 'QEMU is missing: ' + str(QEMU))
    session_id = time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6]
    out = BASE / session_id
    out.mkdir(parents=True)
    identity = select_identity(args.identity)
    host_key = ensure_key(BASE / 'host_ed25519')
    disk = build_image(out, identity, host_key)
    require(disk.is_file(), 'Original snapshot backing disk is missing')
    known = out / 'known_hosts'
    known.write_text(f'[127.0.0.1]:{args.port} {public_key(Path(str(host_key) + ".pub"))}\n', encoding='ascii')
    session = {'schema':1, 'owner':'manual_qnx.py', 'session_id':session_id, 'status':'prepared',
               'host':'127.0.0.1', 'port':args.port, 'user':'root', 'identity':str(identity),
               'known_hosts':str(known), 'ctlpath':'/proc/boot/memgovctl',
               'workdir':'/data/home/root/memgov', 'demo_dir':'/data/home/qnxuser/memgov-demo',
               'qemu_pid':None, 'QemuPid':None,
               'guest_ram_mib':args.ram_mib, 'run_dir':str(out), 'boot_log':str(out / 'boot.log'),
               'created_at_utc':utc_now(), 'disk_snapshot':True, 'headless':args.headless}
    publish(path, session)
    print('Manual QNX session: ' + str(path), flush=True)
    if args.build_only:
        return 0
    # Check again after building; an occupied port is never taken over.
    available_port(args.port)
    with (out / 'qemu.log').open('wb') as error_log:
        proc = subprocess.Popen(qemu_arguments(out, disk, args.port, args.ram_mib, args.headless),
                                stderr=error_log, stdin=subprocess.DEVNULL if args.headless else None,
                                stdout=subprocess.DEVNULL if args.headless else None,
                                creationflags=subprocess.CREATE_NO_WINDOW if args.headless else 0,
                                env={k:v for k,v in os.environ.items() if k != 'OPENAI_API_KEY'})
        try:
            session.update(qemu_pid=proc.pid, QemuPid=proc.pid, process_identity=process_identity(proc.pid), status='starting')
            publish(path, session)
            deadline = time.monotonic() + 90
            while proc.poll() is None and time.monotonic() < deadline:
                try:
                    probe = subprocess.run(ssh_arguments(session, 'test -c /dev/memgov'),
                                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                                           timeout=5, creationflags=subprocess.CREATE_NO_WINDOW)
                except subprocess.TimeoutExpired:
                    continue
                if probe.returncode == 0:
                    session.update(status='ready', ready_at_utc=utc_now())
                    publish(path, session)
                    print(f'QNX ready; SSH root@127.0.0.1 port {args.port}. Apps are started manually.', flush=True)
                    break
                time.sleep(1)
            else:
                raise RuntimeError('QNX SSH readiness failed; inspect boot.log/qemu.log and the manual console')
            proc.wait()
        except KeyboardInterrupt:
            pass
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=10)
            session.update(status='stopped', exit_code=proc.returncode, stopped_at_utc=utc_now())
            publish(path, session)
    return 0 if proc.returncode in (0, -15) else 1


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-only', action='store_true')
    parser.add_argument('--headless', action='store_true')
    parser.add_argument('--stop', action='store_true')
    parser.add_argument('--port', type=int, default=2222)
    parser.add_argument('--ram-mib', type=int, default=1024)
    parser.add_argument('--identity', type=Path)
    parser.add_argument('--session-file', type=Path, default=SESSION)
    options = parser.parse_args()
    require(1024 <= options.port <= 65535 and 512 <= options.ram_mib <= 8192, 'Invalid port/RAM')
    try:
        raise SystemExit(main(options))
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError) as error:
        print(f'Manual QNX: {error}', file=sys.stderr)
        raise SystemExit(1)
