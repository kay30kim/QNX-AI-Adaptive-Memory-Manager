"""QNX integration checks for the C++ cache budget/reclaim client, without SSH."""
import json
import os
from pathlib import Path
import re
import subprocess
import time
import uuid
import argparse

ROOT = Path(__file__).resolve().parents[2]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--live', action='store_true', help='Stream real QNX serial progress to the dashboard')
    args = parser.parse_args()
    out = ROOT / 'measurements/cache-memgov' / (time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    print(f'Results: {out}', flush=True)
    options = '--mode cache --bytes 262144 --pool-blocks 64 --cache-bytes 16777216 --keys 64 --requests 200 --interval-ms 20'
    if args.live:
        options += ' --live-cache'
    cases = ['baseline', 'absent', 'budget', 'reclaim', 'disconnect']
    lines = ['#!/bin/sh']
    for case in cases:
        lines += [f'echo BEGIN_{case}']
        managed = case in ('budget', 'reclaim', 'disconnect')
        if managed:
            lines += ['/proc/boot/memgov -c /proc/boot/memgov-cache-test.conf -s /dev/shmem/cache.state > /dev/shmem/governor.log 2>&1 &',
                      'mg=$!', 'sleep 1', '/proc/boot/memgovctl stream 1000 > /dev/shmem/stream.log 2>&1 &', 'st=$!']
        redirect = '' if args.live else '> /dev/shmem/work.log 2>&1'
        lines += [f'/proc/boot/memory_workload {options} {"" if case == "baseline" else "--memgov"} {redirect} &', 'p=$!']
        if case == 'budget':
            lines += ['sleep 1', '/proc/boot/memgovctl set-proc $p cap=6291456 > /dev/shmem/action.log 2>&1', 'action=$?']
        elif case == 'reclaim':
            lines += ['sleep 2', '/proc/boot/cache-grant-request > /dev/shmem/action.log 2>&1', 'action=$?']
        elif case == 'disconnect':
            lines += ['sleep 1', 'kill -TERM $mg', 'wait $mg']
        lines += ['wait $p', 'echo WORK_EXIT=$?']
        if case in ('budget', 'reclaim'):
            lines += ['cat /dev/shmem/action.log', f'echo {"CAP" if case == "budget" else "GRANT"}_EXIT=$action']
        if not args.live:
            lines += ['cat /dev/shmem/work.log']
        if managed:
            lines += ['kill -TERM $st', 'wait $st']
            if case != 'disconnect':
                lines += ['kill -TERM $mg', 'wait $mg']
            lines += ['cat /dev/shmem/stream.log', 'cat /dev/shmem/governor.log']
        lines += [f'echo END_{case}']
    lines += ['/proc/boot/memory_workload --memgov --mode pool', 'echo BAD_MODE_EXIT=$?',
              '/proc/boot/memory_workload --memgov --mode cache --metrics-csv', 'echo BAD_CSV_EXIT=$?', 'echo CACHE_TEST_DONE']
    (out / 'cases.sh').write_text('\n'.join(lines) + '\n', encoding='ascii', newline='\n')
    vm = ROOT.parent / 'qnx-hello-vm'
    sdk = Path(json.loads((ROOT / 'qnx.local.json').read_text(encoding='utf-8-sig'))['SdkEnv'])
    base = (vm / 'output/build/ifs.build').read_text()
    if base.count('/proc/boot/hello\n') != 1:
        raise RuntimeError('Expected one hello startup entry')
    base = base.replace('/proc/boot/hello\n', '/proc/boot/sh /proc/boot/cases.sh\n', 1)
    files = {n: ROOT / '.build/qnx' / n for n in ('memgov', 'memgovctl', 'memory_workload')}
    files.update({'cache-grant-request': out / 'cache-grant-request', 'cases.sh': out / 'cases.sh',
                  'memgov-cache-test.conf': ROOT / 'config/memgov-cache-test.conf'})
    for name, path in files.items():
        base += f'\n[uid=0 gid=0 perms=0755] /proc/boot/{name}={path.as_posix()}\n'
    (out / 'test.build').write_text(base, encoding='ascii')
    target = sdk.parent / 'target/qnx'
    batch = (f'@echo off\ncall "{sdk}" >nul\n@echo off\nif errorlevel 1 exit /b 1\n'
             f'qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -static "{ROOT / "tests/cache_grant_request.c"}" -o "{out / "cache-grant-request"}"\n'
             f'if errorlevel 1 exit /b 1\ncd /d "{vm}"\nset "MKFS_PATH={target}/x86_64;{target}/x86_64/boot/sys;{target};."\n'
             f'set "PROCESSOR=x86_64"\nmkifs -o "{out}" "{out / "test.build"}" "{out / "test.bin"}"\nexit /b %errorlevel%\n')
    (out / 'build.cmd').write_text(batch, encoding='ascii')
    subprocess.run(['cmd', '/d', '/c', str(out / 'build.cmd')], check=True)
    log_path = out / 'guest.log'
    qemu = Path(os.environ.get('ProgramFiles', 'C:/Program Files')) / 'qemu/qemu-system-x86_64.exe'
    with log_path.open('wb') as log:
        process = subprocess.Popen([str(qemu), '-cpu', 'max', '-m', '256', '-smp', '2', '-display', 'none',
                                    '-serial', 'stdio', '-monitor', 'none', '-nic', 'none', '-kernel', str(out / 'test.bin')],
                                   stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 150
            printed = 0
            while time.monotonic() < deadline:
                text = log_path.read_text(errors='replace')
                if args.live:
                    # Emit complete serial lines only; keep a partial line for the next poll.
                    end = text.rfind('\n') + 1
                    if end > printed:
                        print(text[printed:end], end='', flush=True)
                        printed = end
                if 'CACHE_TEST_DONE' in text or process.poll() is not None:
                    break
                time.sleep(.5)
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=10)
    text = log_path.read_text(errors='replace')
    checks = {'guest_completed': 'CACHE_TEST_DONE' in text,
              'reject_wrong_mode': 'BAD_MODE_EXIT=2' in text, 'reject_misleading_csv': 'BAD_CSV_EXIT=2' in text}
    if args.live:
        checks['live_samples'] = len(re.findall(r'^@@CACHE state=running ', text, re.M)) >= 50
        checks['live_completions'] = len(re.findall(r'^@@CACHE state=complete ', text, re.M)) == 5
    fingerprints = []
    for case in cases:
        match = re.search(f'BEGIN_{case}\r?\n(.*?)END_{case}', text, re.S)
        body = match[1] if match else ''
        checks[f'{case}_complete'] = 'WORK_EXIT=0' in body and 'status=complete' in body and 'post_cleanup_owned_bytes=0' in body
        fingerprint = re.search(r'sequence_hash=(\w+) completed=(\d+) allocations=\d+ result_checksum=(\d+)', body)
        if fingerprint:
            fingerprints.append(fingerprint.groups())
        if case in ('absent', 'disconnect'):
            checks[f'{case}_fallback'] = 'event=fallback connected=0' in body and 'cache_effective_capacity_bytes=0' in body
        if case == 'budget':
            caps = [int(v) for v in re.findall(r'event=policy connected=1 limit_bytes=6291456 capacity_bytes=(\d+)', body)]
            checks['budget_shrinks'] = 'CAP_EXIT=0' in body and bool(caps) and max(caps) < 6291456
        if case == 'reclaim':
            events = []
            for line in body.splitlines():
                try:
                    event = json.loads(line)
                    if event.get('kind') == 'reclaim_ack' and not event.get('stale'):
                        events.append(event)
                except ValueError:
                    pass
            checks['reclaim_verified'] = 'GRANT_EXIT=0' in body and 'event=reclaim' in body and any(e.get('credited', 0) > 0 for e in events)
            checks['no_over_credit'] = bool(events) and all(e.get('credited', 0) <= min(e.get('acked', 0), e.get('observed', 0)) for e in events)
            checks['no_immediate_refill'] = 'cache_effective_capacity_bytes=0' in body
    checks['same_results'] = len(fingerprints) == len(cases) and len(set(fingerprints)) == 1 and fingerprints[0][1] == '200'
    report = {'checks': checks, 'passed': all(checks.values()), 'log': str(log_path)}
    (out / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    for key, passed in checks.items():
        print(f'{"PASS" if passed else "FAIL"}: {key}')
    print(f'Report: {out / "report.json"}')
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
