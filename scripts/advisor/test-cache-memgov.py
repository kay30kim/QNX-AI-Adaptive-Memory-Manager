"""QNX integration checks for the C cache client and standalone runtime, without SSH."""
import json
import os
from pathlib import Path
import re
import subprocess
import time
import uuid
import argparse
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/"host"))
import qnx_ifs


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
              '/proc/boot/memory_workload --memgov --mode cache --metrics-csv', 'echo BAD_CSV_EXIT=$?',
              'setup_runtime() {',
              'slogger2', 'waitfor /dev/slog 5 || return 1',
              'pci-server --aspace-enable --config=/proc/boot/pci_server.cfg',
              'waitfor /dev/pci/server_id_1 5 || return 1',
              'devb-eide blk cache=16M,auto=none', 'waitfor /dev/hd0 5 || return 1',
              'mount -t qnx6 /dev/hd0 /testdata || return 1',
              '/proc/boot/pipe &', 'waitfor /dev/pipe 5 || return 1',
              '/proc/boot/random -s /testdata/random-seed', 'waitfor /dev/random 5 || return 1',
              '/proc/boot/io-sock || { slog2info; return 1; }', 'sleep 1',
              '/proc/boot/ifconfig lo0 127.0.0.1 up || return 1', '}',
              'setup_runtime && /proc/boot/memgov_session_test /testdata/session-tests --live', 'echo SESSION_EXIT=$?',
              '/proc/boot/memgov-run-test', 'echo STANDALONE_EXIT=$?',
              '/proc/boot/memgov-advisor-test', 'echo ADVISOR_EXIT=$?',
              '/proc/boot/memgov-solver-test', 'echo SOLVER_EXIT=$?', 'echo CACHE_TEST_DONE']
    (out / 'cases.sh').write_text('\n'.join(lines) + '\n', encoding='ascii', newline='\n')
    sdk = qnx_ifs.sdk_environment()
    # The runtime's knowledge base needs a real filesystem. Attach a fresh private
    # QNX6 image to this test guest; no physical disk or network is used.
    disk = out / 'test-data.img'
    (out / 'data.build').write_text('[num_sectors=131072]\n[blksize=4096]\n[uid=0 gid=0 dperms=0700]\n'
                                    '/test-volume={\nstandalone test data\n}\n', encoding='ascii')
    batch = (f'@echo off\ncall "{sdk}" >nul\n@echo off\nif errorlevel 1 exit /b 1\n'
             f'qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -static "{ROOT / "tests/cache_grant_request.c"}" -o "{out / "cache-grant-request"}"\n'
             'if errorlevel 1 exit /b 1\n'
             f'qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -static "{ROOT / "tests/memgov_run_test.c"}" -o "{out / "memgov-run-test"}"\n'
             'if errorlevel 1 exit /b 1\n'
             f'qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-format-truncation -static "{ROOT / "tests/memgov_advisor_test.c"}" -lm -o "{out / "memgov-advisor-test"}"\n'
             'if errorlevel 1 exit /b 1\n'
             f'qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -static "{ROOT / "tests/memgov_solver_test.c"}" -lm -o "{out / "memgov-solver-test"}"\n'
             'if errorlevel 1 exit /b 1\n'
             f'mkqnx6fsimg "{out / "data.build"}" "{disk}"\n'
             'exit /b %errorlevel%\n')
    (out/'compile.cmd').write_text(batch, encoding='ascii')
    subprocess.run(['cmd', '/d', '/c', str(out/'compile.cmd')], check=True, env=qnx_ifs.without_key())
    files = {n: ROOT/'.build/qnx'/n for n in ('memgov', 'memgovctl', 'memory_workload', 'memgov-identify',
                                            'memgov-run', 'memgov-session', 'memgov_session_test', 'memgov-guard', 'memgov-agent', 'memgov-supervisor')}
    files.update({'cache-grant-request':out/'cache-grant-request', 'cases.sh':out/'cases.sh',
                  'memgov-run-test':out/'memgov-run-test',
                  'memgov-advisor-test':out/'memgov-advisor-test', 'curl':out/'memgov-advisor-test',
                  'memgov-solver-test':out/'memgov-solver-test',
                  'pipe':sdk.parent/'target/qnx/x86_64/sbin/pipe',
                  'random':sdk.parent/'target/qnx/x86_64/usr/sbin/random',
                  'io-sock':sdk.parent/'target/qnx/x86_64/sbin/io-sock',
                  'ifconfig':sdk.parent/'target/qnx/x86_64/sbin/ifconfig',
                  'libexpat.so.2':sdk.parent/'target/qnx/x86_64/usr/lib/libexpat.so.2'})
    files.update({n: ROOT/'config'/n for n in ('memgov-cache-test.conf', 'memgov-standalone.conf', 'memgov-supervisor.conf')})
    files.update({n: ROOT/'host/memgov-studio/web'/n for n in ('index.html', 'benchmark.js')})
    qnx_ifs.build(out, 'test', files, entry='cases.sh', sdk=sdk)
    log_path = out / 'guest.log'
    qemu = Path(os.environ.get('ProgramFiles', 'C:/Program Files')) / 'qemu/qemu-system-x86_64.exe'
    with log_path.open('wb') as log:
        qemu_args = qnx_ifs.qemu_arguments(qemu, out/'test.bin', ram=256)
        qemu_args += ['-drive', f'file={disk.as_posix()},format=raw,if=ide,index=0', '-snapshot']
        process = subprocess.Popen(qemu_args,
                                   env=qnx_ifs.without_key(), stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + 300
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
    session = re.search(r'^SESSION_PASS checks=(\d+)\r?$', text, re.M)
    checks['session_io'] = bool(session) and 'SESSION_EXIT=0' in text
    standalone = re.search(r'^STANDALONE_PASS checks=(\d+)\r?$', text, re.M)
    checks['standalone_lifecycle'] = bool(standalone) and 'STANDALONE_EXIT=0' in text
    advisor = re.search(r'^ADVISOR_PASS checks=(\d+)\r?$', text, re.M)
    checks['advisor_validation'] = bool(advisor) and 'ADVISOR_EXIT=0' in text
    solver = re.search(r'^SOLVER_PASS checks=(\d+)\r?$', text, re.M)
    checks['solver_regression'] = bool(solver) and 'SOLVER_EXIT=0' in text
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
    report = {'checks': checks, 'passed': all(checks.values()), 'log': str(log_path),
              'session_checks': int(session[1]) if session else 0,
              'standalone_checks': int(standalone[1]) if standalone else 0,
              'advisor_checks': int(advisor[1]) if advisor else 0,
              'solver_checks': int(solver[1]) if solver else 0}
    (out / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    for key, passed in checks.items():
        print(f'{"PASS" if passed else "FAIL"}: {key}')
    print(f'C session checks passed: {report["session_checks"]}')
    print(f'Standalone lifecycle checks passed: {report["standalone_checks"]}')
    print(f'Advisor checks passed: {report["advisor_checks"]}')
    print(f'C solver checks passed: {report["solver_checks"]}')
    print(f'Report: {out / "report.json"}')
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
