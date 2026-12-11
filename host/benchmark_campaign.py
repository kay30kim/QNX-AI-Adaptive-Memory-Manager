"""One campaign lifecycle for single- and multi-application QNX benchmarks."""
import argparse
from datetime import datetime, timezone
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import time
import uuid

import benchmark_single
import benchmark_multi
import policy_benchmark
import multi_benchmark
from power_activity import check_power, keep_awake, PowerConditionError
from qnx_ifs import ROOT, without_key
from recording_io import publish


def components(apps):
    return (policy_benchmark, benchmark_single) if apps == 'single' else (multi_benchmark, benchmark_multi)


def plan(args):
    analysis, _ = components(args.apps)
    modes = analysis.MODES[:2] if args.no_api else analysis.MODES
    if args.apps == 'multi':
        return analysis.plan(args.profiles, args.repeats, args.seconds, args.soak_seconds, args.seed, modes)
    jobs = analysis.plan(args.repeats, args.seed, modes)
    for job in jobs:
        job.update(status='pending', config={'pattern':args.pattern, 'seed':job['seed'],
            'requests':args.requests, 'keys':128, 'bytes':65536, 'interval_ms':20,
            'pool_blocks':128, 'cache_bytes':8388608})
    return jobs


def main(args):
    jobs = plan(args)
    duration = sum(j['config'].get('duration_s', args.requests*.02*3) for j in jobs)
    power = check_power(require_ac=duration >= 600)
    with keep_awake(keep_display=True) as active:
        return campaign(args, jobs, {**power, 'windows_wake_request':active,
            'windows_display_request':active, 'display_hold_requested':True})


def start_dashboard(out):
    try:
        with (out/'dashboard.log').open('w', encoding='utf-8') as log:
            subprocess.Popen([sys.executable, str(ROOT/'scripts/advisor/show-policy-benchmark.py'), '--run', str(out)],
                stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, env=without_key(),
                creationflags=subprocess.CREATE_NO_WINDOW if sys.platform == 'win32' else 0)
    except OSError:
        print('Open this recording with scripts/advisor/show-policy-benchmark.ps1 -Run <directory>.', flush=True)


def harness_hashes(apps):
    paths = ['host/benchmark_campaign.py', f'host/benchmark_{apps}.py',
             'host/policy_benchmark.py', 'host/multi_benchmark.py', 'host/power_activity.py',
             'scripts/advisor/benchmark-advisor.ps1']
    return {p:hashlib.sha256((ROOT/p).read_bytes()).hexdigest() for p in paths}


def campaign(args, jobs, power, out=None):
    analysis, backend = components(args.apps)
    if not args.no_api:
        analysis.require(os.environ.get('OPENAI_API_KEY', '').strip(), 'OPENAI_API_KEY is missing')
    if out is None:
        category = 'policy-benchmark' if args.apps == 'single' else 'multi-benchmark'
        out = ROOT/'measurements'/category/(time.strftime('%Y%m%d-%H%M%S')+'-'+uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    fingerprint = backend.inputs_hash() if args.apps == 'single' else None
    revision = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=ROOT, env=without_key(), capture_output=True, text=True).stdout.strip()
    dirty = bool(subprocess.run(['git', 'status', '--porcelain'], cwd=ROOT, env=without_key(), capture_output=True, text=True).stdout)
    experiment = {'schema':1, 'step':15, 'apps':args.apps, 'status':'running', 'jobs':jobs,
        'modes':analysis.MODES[:2] if args.no_api else analysis.MODES, 'model':args.model,
        'repeats':args.repeats, 'thresholds':multi_benchmark.THRESHOLDS,
        'started_at_utc':datetime.now(timezone.utc).isoformat(), 'power_at_start':power,
        'ram_mib':512, 'cpus':2, 'sample_interval_ms':1000, 'dashboard_enabled':not args.no_browser,
        'git_revision':revision, 'working_tree_dirty':dirty, 'harness_sha256':harness_hashes(args.apps),
        'max_api_requests':sum(j['mode'] == 'hybrid' for j in jobs)}
    if args.apps == 'single':
        experiment['inputs_sha256'] = fingerprint
    else:
        experiment.update(profiles=args.profiles, seconds=args.seconds, soak_seconds=args.soak_seconds)

    def save():
        report = analysis.aggregate(experiment)
        publish(out/'experiment.json', experiment)
        publish(out/'report.json', report)
        publish(out/'report.html', analysis.render(report, experiment))
        return report

    save()
    print(f'Campaign: {out}\nMaximum API requests: {experiment["max_api_requests"]}', flush=True)
    if not args.no_browser:
        start_dashboard(out)
    try:
        for index, job in enumerate(jobs, 1):
            experiment['active_job'], job['status'] = job['id'], 'running'
            save()
            print(f'[{index}/{len(jobs)}] {job["id"]}', flush=True)
            try:
                analysis.require(harness_hashes(args.apps) == experiment['harness_sha256'], 'Benchmark harness changed during campaign')
                backend.run_job(out, job, args, fingerprint)
                analysis.require(harness_hashes(args.apps) == experiment['harness_sha256'], 'Benchmark harness changed during run')
                if fingerprint is None:
                    fingerprint = job['inputs_sha256']
            except KeyboardInterrupt:
                job.update(status='interrupted', failure='User interrupted campaign')
                experiment.update(status='interrupted', stop_reason='User interrupted campaign; unfinished work is excluded.')
                break
            except (ValueError, OSError, subprocess.SubprocessError) as error:
                failure = str(error)
                key = os.environ.get('OPENAI_API_KEY', '').strip()
                if key:
                    failure = failure.replace(key, '[REDACTED]')
                job.update(status='failed', failure=failure[:500])
            finally:
                folder = out/job['id']
                folder.mkdir(exist_ok=True)
                publish(folder/('result.json' if args.apps == 'single' else 'benchmark-result.json'), job)
                save()
            print(f'  {job["status"]}: {job.get("failure", "work and memory coverage verified")}', flush=True)
            api_failed = (job.get('api', {}).get('requests', 0) > 0 and not job.get('stats', {}).get('api_validated'))
            if job['mode'] == 'hybrid' and (api_failed or (args.apps == 'single' and not job.get('api_successful_responses'))):
                print('API request did not validate; no further paid calls in this campaign.', flush=True)
                break
    except KeyboardInterrupt:
        experiment.update(status='interrupted', stop_reason='User interrupted campaign; unfinished work is excluded.')
        for job in jobs:
            if job['status'] == 'running':
                job.update(status='interrupted', failure='User interrupted campaign')
                folder = out/job['id']
                folder.mkdir(exist_ok=True)
                publish(folder/('result.json' if args.apps == 'single' else 'benchmark-result.json'), job)
    finally:
        experiment.pop('active_job', None)
        if experiment['status'] != 'interrupted':
            experiment['status'] = 'complete' if all(j['status'] == 'complete' for j in jobs) else 'incomplete'
        experiment['finished_at_utc'] = datetime.now(timezone.utc).isoformat()
        report = save()
        included = report.get('complete_pairs', report.get('included_pairs', 0))
        print(f'Valid groups: {included}/{report["expected_pairs"]}; {report["verdict"]}\nOpen: {out/"report.html"}', flush=True)
    return 0 if experiment['status'] == 'complete' and included == report['expected_pairs'] else 1


def cli():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--apps', choices=('single', 'multi'), default='multi')
    parser.add_argument('--no-api', action='store_true')
    parser.add_argument('--no-browser', action='store_true')
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--seed', type=int, default=42)
    parser.add_argument('--requests', type=int, default=1750)
    parser.add_argument('--pattern', choices=('steady', 'burst', 'ramp'), default='steady')
    parser.add_argument('--profiles', nargs='+', choices=multi_benchmark.PROFILES, default=list(multi_benchmark.PROFILES))
    parser.add_argument('--seconds', type=int, default=60)
    parser.add_argument('--soak-seconds', type=int, default=600)
    parser.add_argument('--model', default=os.environ.get('OPENAI_MODEL', 'gpt-6.1-terra'))
    parser.add_argument('--qemu', type=Path, default=Path(os.environ.get('ProgramFiles', 'C:/Program Files'))/'qemu/qemu-system-x86_64.exe')
    args = parser.parse_args()
    if not 1 <= args.repeats <= 10 or not 0 <= args.seed <= 2**32-20 or not 1500 <= args.requests <= 10000:
        parser.error('repeats: 1..10; seed: 0..4294967276; requests: 1500..10000')
    if not 60 <= args.seconds <= 180 or not (args.soak_seconds == 0 or 60 <= args.soak_seconds <= 3600):
        parser.error('seconds: 60..180; soak-seconds: 0 or 60..3600')
    try:
        return main(args)
    except PowerConditionError as error:
        print(str(error), file=sys.stderr)
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        print(f'Campaign failed: {type(error).__name__}; inspect the printed output directory.', file=sys.stderr)
    return 2


if __name__ == '__main__':
    raise SystemExit(cli())
