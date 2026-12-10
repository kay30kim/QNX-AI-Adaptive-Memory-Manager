"""Reproduce QNX budgets/reclaim in isolated, diskless QEMU guests (no SSH)."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import uuid
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'host'))
from power_activity import check_power, keep_awake, PowerConditionError


def run_case(out, name, scenario, mode, qemu):
    work = out / name
    work.mkdir()
    variant = scenario.get('variants', {}).get(mode, {})
    config = variant.get('config', scenario['config'])
    observe = mode == 'baseline' or variant.get('as') == 'baseline'
    lines = ['#!/bin/sh', 'echo MEMORY_CONTROL_BEGIN', '/proc/boot/memgov_policy_test',
             'echo POLICY_EXIT=$?',
             f'/proc/boot/memgov {"-n" if observe else ""} -c /proc/boot/{config} -s /dev/shmem/state > /dev/shmem/governor.log 2>&1 &',
             'mg=$!', 'sleep 2',
             '/proc/boot/memgovctl stream 1000 > /dev/shmem/stream.log 2>&1 &', 'st=$!']
    for i, workload in enumerate(scenario['workloads']):
        args = [a.format(seconds=scenario['seconds'], **variant.get('vars', {}))
                for a in workload['args']]
        args = ['/proc/boot/ota-fixture.bin' if a == 'ota-fixture.bin' else a for a in args]
        # Arguments are repository-owned scenario values, not interactive shell input.
        if any(re.search(r'[^a-zA-Z0-9_./=-]', a) for a in args):
            raise ValueError('Unsupported scenario shell argument')
        lines += [f'/proc/boot/{workload["name"]} {" ".join(args)} > /dev/shmem/work{i}.log 2>&1 &', f'p{i}=$!']
        if workload['name'] == 'cluster':
            lines += ['sleep 1']
    for i in range(len(scenario['workloads'])):
        lines += [f'wait $p{i}', f'echo WORK{i}_EXIT=$?', f'cat /dev/shmem/work{i}.log']
    lines += ['sleep 1', 'kill -TERM $st', 'wait $st', 'kill -TERM $mg', 'wait $mg',
              'cat /dev/shmem/governor.log', 'cat /dev/shmem/stream.log', 'echo MEMORY_CONTROL_DONE']
    (work / 'cases.sh').write_text('\n'.join(lines) + '\n', encoding='ascii', newline='\n')
    fixture = bytes(range(256)) * 32768 + bytes(range(37))
    (work / 'ota-fixture.bin').write_bytes(fixture)
    vm = ROOT.parent / 'qnx-hello-vm'
    local = json.loads((ROOT / 'qnx.local.json').read_text(encoding='utf-8-sig'))
    sdk_env = Path(local['SdkEnv'])
    base = (vm / 'output/build/ifs.build').read_text()
    if base.count('/proc/boot/hello\n') != 1:
        raise ValueError('Expected exactly one hello startup entry in IFS template')
    base = base.replace('/proc/boot/hello\n', '/proc/boot/sh /proc/boot/cases.sh\n', 1)
    files = {n: ROOT / '.build/qnx' / n for n in ('memgov', 'memgovctl', 'memgov_policy_test', 'cluster')}
    files.update({n: ROOT / '.build/qnx/tile-service' for n in ('map-tiles', 'media-thumbs')})
    files.update({'ota-adaptive': ROOT / '.build/qnx/ota-verify', config: ROOT / 'config' / config,
                  'cases.sh': work / 'cases.sh', 'ota-fixture.bin': work / 'ota-fixture.bin'})
    for guest, host in files.items():
        if not host.exists():
            raise FileNotFoundError(host)
        base += f'\n[uid=0 gid=0 perms=0755] /proc/boot/{guest}={host.as_posix()}\n'
    (work / 'test.build').write_text(base, encoding='ascii')
    target = sdk_env.parent / 'target/qnx'
    batch = (f'@echo off\ncall "{sdk_env}" >nul\nif errorlevel 1 exit /b 1\n'
             f'cd /d "{vm}"\nset "MKFS_PATH={target}/x86_64;{target}/x86_64/boot/sys;{target};."\n'
             f'set "PROCESSOR=x86_64"\nmkifs -o "{work}" "{work / "test.build"}" "{work / "test.bin"}"\nexit /b %errorlevel%\n')
    (work / 'build.cmd').write_text(batch, encoding='ascii')
    subprocess.run(['cmd', '/d', '/c', str(work / 'build.cmd')], check=True)
    ram = 512 if scenario['name'] == 'ram-contract' else 1024
    print(f'Running {name}: QNX on diskless QEMU, {ram} MiB...', flush=True)
    log_path = work / 'guest.log'
    with log_path.open('wb') as log:
        process = subprocess.Popen([str(qemu), '-cpu', 'max', '-m', str(ram), '-smp', '2',
                                    '-display', 'none', '-serial', 'stdio', '-monitor', 'none',
                                    '-nic', 'none', '-kernel', str(work / 'test.bin')],
                                   stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT)
        try:
            deadline = time.monotonic() + scenario['seconds'] * 3 + 45
            while time.monotonic() < deadline:
                text = log_path.read_text(errors='replace')
                if 'MEMORY_CONTROL_DONE' in text or process.poll() is not None:
                    break
                time.sleep(.5)
        finally:
            if process.poll() is None:
                process.terminate()
            process.wait(timeout=10)
    text = log_path.read_text(errors='replace')
    records = []
    for line in text.splitlines():
        try:
            records.append(json.loads(line))
        except ValueError:
            pass
    checks = {'completed': 'MEMORY_CONTROL_DONE' in text,
              'policy_test': 'MEMGOV_POLICY_TEST_PASS' in text and 'POLICY_EXIT=0' in text,
              'workload_exit': all(f'WORK{i}_EXIT=0' in text for i in range(len(scenario['workloads'])))}
    ota = [r for r in records if r.get('strategy') == 'adaptive']
    services = [r for r in records if 'expected_requests' in r]
    acks = [r for r in records if r.get('kind') == 'reclaim_ack' and not r.get('stale')]
    if scenario['name'] == 'ota-budget':
        checks['same_complete_fixture'] = len(ota) == 1 and ota[0]['bytes'] == len(fixture) and ota[0]['crc32'] == zlib.crc32(fixture)
        checks['budget_reported'] = len(ota) == 1 and (observe or ota[0]['limit_bytes'] == 2097152)
    else:
        checks['two_services'] = len(services) == 2
        checks['all_requests_served'] = len(services) == 2 and all(r['requests'] == r['expected_requests'] for r in services)
        checks['mean_service_under_500us'] = len(services) == 2 and all(r['service_mean_us'] <= 500 for r in services)
        checks['verified_reclaim'] = mode != 'adaptive' or any(r.get('credited', 0) > 0 for r in acks)
        checks['no_over_credit'] = all(r.get('credited', 0) <= min(r.get('acked', 0), r.get('observed', 0)) for r in acks)
    result = {'name': name, 'ram_mib': ram, 'checks': checks, 'ota': ota, 'services': services,
              'reclaim_events': acks, 'log': str(log_path)}
    (work / 'result.json').write_text(json.dumps(result, indent=2), encoding='utf-8')
    print(f'{name}: {checks}', flush=True)
    return result


def summarize(out, results):
    for result in results:
        text = Path(result['log']).read_text(errors='replace')
        records = []
        for line in text.splitlines():
            try:
                records.append(json.loads(line))
            except ValueError:
                pass
        samples = [r for r in records if r.get('type') == 'sample']
        checks = result['checks']
        checks['telemetry_present'] = bool(samples)
        result['peak_used_bytes'] = max((s['total'] - s['free'] for s in samples), default=None)
        checks['never_critical'] = bool(samples) and all(s['level'] != 'critical' for s in samples)
        checks['no_termination'] = not any(r.get('terminated_by_memgov') for r in records)
        if result['ota']:
            ota = result['ota'][0]
            plateau = [p['private'] for s in samples
                       if ota['resident_from_ns'] <= s['t_ns'] <= ota['resident_until_ns']
                       for p in s['procs'] if p['pid'] == ota['pid']]
            result['resident_private_bytes'] = max(plateau, default=None)
            checks['resident_sample'] = bool(plateau)
            if result['name'].endswith('-managed'):
                checks['private_within_budget'] = bool(plateau) and max(plateau) <= ota['limit_bytes']
                checks['cap_observed'] = any(p['cap'] == ota['limit_bytes'] for s in samples for p in s['procs'] if p['pid'] == ota['pid'])
        if result['services']:
            match = re.search(r'cluster: done frames=(\d+) missed=(\d+) alloc_fail=(\d+)', text)
            checks['no_frame_memory_failure'] = bool(match) and int(match[1]) > 0 and int(match[3]) == 0 and 'prealloc_ok=0' not in text
            checks['no_service_alloc_failure'] = all(s['alloc_fails'] == 0 for s in result['services'])
    by_name = {r['name']: r for r in results}
    baseline = by_name['ota-budget-baseline']
    managed = by_name['ota-budget-managed']
    private_factor = (baseline['resident_private_bytes'] / managed['resident_private_bytes']
                      if baseline.get('resident_private_bytes') and managed.get('resident_private_bytes') else None)
    paired = {'ota_private_reduction_at_least_3x': private_factor is not None and private_factor >= 3}
    static_services = {s['service']: s for s in by_name['ram-contract-static']['services']}
    adaptive_services = {s['service']: s for s in by_name['ram-contract-adaptive']['services']}
    paired['same_service_checksums'] = len(static_services) == len(adaptive_services) == 2 and static_services.keys() == adaptive_services.keys() and all(static_services[n]['checksum'] == adaptive_services[n]['checksum'] for n in static_services)
    report = {'scope': 'Local QEMU root-user reproduction; not the archived VirtualBox benchmark or AI validation.',
              'ota_private_reduction_factor': private_factor, 'paired_checks': paired, 'runs': results}
    report['passed'] = all(paired.values()) and all(all(r['checks'].values()) for r in results)
    (out / 'report.json').write_text(json.dumps(report, indent=2), encoding='utf-8')
    summary = [report['scope'], '', f'OTA resident private-memory reduction factor: {private_factor}',
               f'Paired checks: {paired}', '']
    for result in results:
        summary += [result['name'], f'  Peak guest used bytes: {result["peak_used_bytes"]}',
                    f'  Resident private bytes: {result.get("resident_private_bytes", "N/A")}',
                    f'  Failed checks: {[k for k, v in result["checks"].items() if not v]}']
        for service in result['services']:
            summary += [f'  {service["service"]}: requests={service["requests"]}/{service["expected_requests"]}, mean_us={service["service_mean_us"]}, released_bytes={service["released_bytes"]}']
        summary += [f'  Verified reclaim credited bytes (cumulative): {sum(e.get("credited", 0) for e in result["reclaim_events"])}', '']
    (out / 'summary.txt').write_text('\n'.join(summary), encoding='utf-8')
    print('\n'.join(summary))
    print(f'Report: {out / "report.json"}', flush=True)
    print(f'Local reproduction: {"PASS" if report["passed"] else "CHECK FAILED - inspect report.json"}')
    return 0 if report['passed'] else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path, default=Path(os.environ.get('ProgramFiles', 'C:/Program Files')) / 'qemu/qemu-system-x86_64.exe')
    parser.add_argument('--analyze', type=Path, help='Recheck an existing completed run without booting QEMU')
    args = parser.parse_args()
    if args.analyze:
        return summarize(args.analyze, [json.loads(p.read_text()) for p in sorted(args.analyze.glob('*/result.json'))])
    check_power(require_ac=True)
    scenarios = {s['name']: s for s in json.loads((ROOT / 'scenarios/battery.json').read_text())['scenarios']}
    out = ROOT / 'measurements/memory-control' / (time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    print(f'Results: {out}', flush=True)
    results = []
    with keep_awake():
        for scenario, modes in [('ota-budget', ['baseline', 'managed']), ('ram-contract', ['static', 'adaptive'])]:
            for mode in modes:
                results.append(run_case(out, f'{scenario}-{mode}', scenarios[scenario], mode, args.qemu))
    return summarize(out, results)


if __name__ == '__main__':
    try:raise SystemExit(main())
    except PowerConditionError as error:
        print(str(error),file=sys.stderr)
        raise SystemExit(2)
