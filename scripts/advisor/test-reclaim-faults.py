"""Build current sources and verify reclaim faults in a private, network-free QNX guest."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'host'))
import qnx_ifs

CASES = ('delay', 'silent', 'partial', 'late', 'lie', 'refuse')


def judge(text):
    checks = {'guest_completed': 'RECLAIM_TEST_DONE' in text,
              'boundary': bool(re.search(r'RECLAIM_BOUNDARY_PASS checks=15', text)) and 'BOUNDARY_EXIT=0' in text,
              'policy': 'POLICY_EXIT=0' in text}
    metrics = {}
    for case in CASES:
        match = re.search(rf'BEGIN_{case}\r?\n(.*?)END_{case}', text, re.S)
        body = match[1] if match else ''
        events = []
        for line in body.splitlines():
            try:
                value = json.loads(line)
                if isinstance(value, dict):
                    events.append(value)
            except ValueError:
                pass
        acks = [e for e in events if e.get('kind') == 'reclaim_ack' and not e.get('stale')]
        stale = [e for e in events if e.get('kind') == 'reclaim_ack' and e.get('stale')]
        timeout = [e for e in events if e.get('kind') == 'reclaim_timeout']
        requests = [e for e in events if e.get('kind') == 'reclaim_request']
        outcomes = [e for e in events if e.get('kind') in ('grant', 'grant_denied')]
        checks[f'{case}_completed'] = f'FAULT_PASS mode={case}' in body and 'CASE_EXIT=0' in body
        checks[f'{case}_requested'] = len(requests) == 1 and requests[0].get('delivered') is True
        checks[f'{case}_bounded'] = len(outcomes) == 1 and outcomes[0].get('wait_ms', 9999) < 2500
        checks[f'{case}_responsive'] = bool(re.search(r'PROBE elapsed_ms=\d+', body))
        checks[f'{case}_no_overcredit'] = all(0 <= e.get('credited', -1) <= min(e.get('acked', 0), e.get('observed', 0)) for e in acks)
        if case in ('silent', 'late'):
            checks[f'{case}_timeout'] = len(timeout) == 1 and not acks and all(e.get('credited') == 0 for e in outcomes)
        else:
            checks[f'{case}_ack'] = len(acks) == 1 and not timeout and acks[0].get('measurement_valid') is True
        if case != 'silent':
            checks[f'{case}_duplicate_or_late'] = len(stale) == (2 if case == 'late' else 1)
        if case in ('delay', 'partial'):
            ceiling = (4 if case == 'partial' else 16) * 1048576
            checks[f'{case}_credit'] = len(acks) == 1 and 0 < acks[0].get('credited', 0) <= ceiling
        if case in ('lie', 'refuse'):
            checks[f'{case}_zero_credit'] = len(acks) == 1 and acks[0].get('credited') == 0
        metrics[case] = {'acks': acks, 'outcomes': outcomes, 'timeouts': len(timeout), 'stale_acks': len(stale)}
    return {'passed': all(checks.values()), 'checks': checks, 'metrics': metrics}


def main():
    out = ROOT / 'measurements/reclaim-faults' / (time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    print(f'Results: {out}', flush=True)
    sdk = qnx_ifs.sdk_environment()
    sources = {'memgov': 'src/memgov/memgov.c', 'memgovctl': 'src/memgov/memgovctl.c',
               'reclaim-fault': 'tests/reclaim_fault.c',
               'reclaim-boundary': 'tests/memgov_reclaim_boundary_test.c',
               'policy-test': 'tests/memgov_policy_test.c'}
    batch = [f'@echo off', f'call "{sdk}" >nul', '@echo off', 'if errorlevel 1 exit /b 1']
    for name, source in sources.items():
        batch += [f'qcc -Vgcc_ntox86_64 -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-format-truncation -static "{ROOT / source}" -o "{out / name}"',
                  'if errorlevel 1 exit /b 1']
    (out / 'compile.cmd').write_text('\n'.join(batch) + '\n', encoding='ascii')
    subprocess.run(['cmd', '/d', '/c', str(out / 'compile.cmd')], check=True, env=qnx_ifs.without_key())
    (out / 'fault.conf').write_text('rule=reclaim-fault:normal\ntier.normal=900\ngrant.reserve_pct=50\ngrant.max_pct=75\n', encoding='ascii')
    lines = ['#!/bin/sh', '/proc/boot/reclaim-boundary', 'echo BOUNDARY_EXIT=$?',
             '/proc/boot/policy-test', 'echo POLICY_EXIT=$?']
    for case in CASES:
        lines += [f'echo BEGIN_{case}',
                  '/proc/boot/memgov -c /proc/boot/fault.conf -s /dev/shmem/fault.state > /dev/shmem/gov.log 2>&1 &',
                  'mg=$!', 'sleep 1',
                  '/proc/boot/memgovctl stream 1000 > /dev/shmem/events.log 2>&1 &', 'stream=$!',
                  f'/proc/boot/reclaim-fault {case}', 'echo CASE_EXIT=$?', 'sleep 1',
                  'kill -TERM $stream', 'wait $stream', 'kill -TERM $mg', 'wait $mg',
                  'cat /dev/shmem/events.log', 'cat /dev/shmem/gov.log', f'echo END_{case}']
    lines += ['echo RECLAIM_TEST_DONE']
    (out / 'cases.sh').write_text('\n'.join(lines) + '\n', encoding='ascii')
    files = {name: out / name for name in sources}
    files.update({name: out / name for name in ('cases.sh', 'fault.conf')})
    qnx_ifs.build(out, 'test', files, entry='cases.sh', sdk=sdk)
    # Capture modified/untracked source evidence as well as hashes, without touching git state.
    paths = set(sources.values()) | {str(p.relative_to(ROOT)).replace('\\', '/') for p in (ROOT / 'src').rglob('*.h')}
    paths.add('scripts/advisor/test-reclaim-faults.py')
    hashes = {}
    for relative in sorted(paths):
        content = (ROOT / relative).read_bytes()
        destination = out / 'source' / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(content)
        hashes[relative] = hashlib.sha256(content).hexdigest()
    (out / 'provenance.json').write_text(json.dumps({'sources': hashes, 'sdk': str(sdk), 'ram_mib': 256,
        'note': 'QEMU functional tests; latency bounds are test guards, not real-time guarantees.'}, indent=2), encoding='utf-8')
    qemu = Path(os.environ.get('ProgramFiles', 'C:/Program Files')) / 'qemu/qemu-system-x86_64.exe'
    log_path = out / 'guest.log'
    with log_path.open('wb') as log:
        process = subprocess.Popen(qnx_ifs.qemu_arguments(qemu, out / 'test.bin', ram=256),
            stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, env=qnx_ifs.without_key())
        try:
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline:
                if 'RECLAIM_TEST_DONE' in log_path.read_text(errors='replace') or process.poll() is not None:
                    break
                time.sleep(.5)
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=10)
    report = judge(log_path.read_text(errors='replace'))
    (out / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    for name, ok in report['checks'].items():
        print(f'{"PASS" if ok else "FAIL"}: {name}')
    print(f'Report: {out / "report.json"}', flush=True)
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    raise SystemExit(main())
