"""Repeat matched rules/solver/hybrid policies in fresh, isolated QNX guests."""
import argparse
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import queue
import subprocess
import sys
import threading
import time
import uuid

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'host'))
import advisor_contract as contract
import policy_benchmark as analysis
import qnx_shadow_compare as compare
from live_advisor import Controller, stream_sequence
from recording_io import atomic_replace

spec = importlib.util.spec_from_file_location('live_lab', ROOT/'scripts/advisor/run-live-advisor.py')
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)


def save(path, value):
    temporary = path.with_suffix(path.suffix+'.tmp')
    temporary.write_text(value if isinstance(value,str) else json.dumps(value,indent=2,allow_nan=False)+'\n', encoding='utf-8')
    atomic_replace(temporary,path)


def start_dashboard(out):
    try:
        with (out/'dashboard.log').open('w',encoding='utf-8') as log:
            subprocess.Popen([sys.executable,str(ROOT/'scripts/advisor/show-policy-benchmark.py'),'--run',str(out)],
                             stdin=subprocess.DEVNULL,stdout=log,stderr=subprocess.STDOUT,
                             env=compare.without_key(),
                             creationflags=subprocess.CREATE_NO_WINDOW if sys.platform=='win32' else 0)
        print('Visual dashboard opening in your browser. It only reads this experiment.',flush=True)
    except OSError:
        print('To open the visual dashboard, run scripts/advisor/show-policy-benchmark.ps1.',flush=True)


def inputs_hash():
    files = [ROOT/'.build/qnx'/n for n in ('memgov','memgovctl','memory_workload','memgov_policy_test')]
    files += [compare.DEFAULT_EVALUATOR, ROOT/'config/memgov-live.conf', ROOT.parent/'qnx-hello-vm/output/build/ifs.build']
    files += [ROOT/p for p in ('host/live_advisor.py','host/openai_shadow.py','host/advisor_contract.py',
                              'host/qnx_shadow_compare.py','host/policy_benchmark.py','host/recording_io.py','host/qemu_serial.py',
                              'scripts/advisor/benchmark-live-advisor.py','scripts/advisor/run-live-advisor.py')]
    return {str(p.relative_to(ROOT)) if p.is_relative_to(ROOT) else 'boot_template':hashlib.sha256(p.read_bytes()).hexdigest()
            for p in files}


def commands(cfg):
    # Values are bounded integers and a closed enum from argparse, not shell input.
    options = ' '.join(f'--{key.replace("_","-")} {cfg[key]}' for key in
                       ('pattern','seed','requests','keys','bytes','interval_ms','pool_blocks','cache_bytes'))
    return ['#!/bin/sh', lab.SERIAL_DRIVER, 'waitfor /dev/ser1 10',
            '/proc/boot/memgov -c /proc/boot/memgov-live.conf -s /dev/shmem/state > /dev/shmem/memgov.log 2>&1 &',
            'sleep 2', '/proc/boot/memgovctl stream 1000 --commands --serial-raw < /dev/ser1 > /dev/ser1 2>&1 &',
            'stream_pid=$!', 'sleep 1',
            f'/proc/boot/memory_workload --mode cache --memgov --live-cache {options} > /dev/shmem/workload.log 2>&1',
            'workload_exit=$?', 'echo BENCH_WORKLOAD_DONE=$workload_exit > /dev/ser1',
            # Keep the stream alive for lease release and independent rules readback.
            'sleep 5', 'kill -TERM $stream_pid', 'wait $stream_pid', 'sleep 1',
            'echo BENCH_LOG_BEGIN > /dev/ser1', 'cat /dev/shmem/workload.log > /dev/ser1',
            'echo BENCH_LOG_END > /dev/ser1', 'sleep 20']


def run_job(out, job, args, fingerprints):
    folder = out/job['id']
    folder.mkdir()
    cfg = job['config']
    job['inputs_sha256'] = inputs_hash()
    analysis.require(job['inputs_sha256'] == fingerprints, 'Experiment binaries/config changed')
    lab.build_guest(folder, 0, commands=commands(cfg))
    key = os.environ.get('OPENAI_API_KEY','').strip() if job['mode']=='hybrid' else ''
    analysis.require(job['mode'] != 'hybrid' or key, 'OPENAI_API_KEY is missing')
    incoming, overflow = queue.Queue(4096), threading.Event()
    link = lab.SerialGuest(args.qemu,folder,compare.without_key())
    proc = link.proc
    def read():
        with (folder/'guest.log').open('wb') as log:
            while True:
                line = link.readline(1024*1024+1)
                if not line:
                    break
                log.write(line); log.flush()
                if len(line)>1024*1024:
                    overflow.set(); break
                try:
                    incoming.put_nowait(line.decode('utf-8',errors='replace').strip())
                except queue.Full:
                    overflow.set(); break
    reader = threading.Thread(target=read,daemon=True)
    reader.start()
    def send(line):
        link.send(line)
    c = None
    records, log, checks = [], [], {}
    started, workload_exit, capture, finished, last_seq = time.monotonic(), None, False, False, None
    telemetry_ok = True
    try:
        c = Controller(send,folder/'control',key=key,model=args.model,max_requests=1)
        if job['mode']=='rules':
            c.enabled = False
            c.phase, c.reason = 'rules', 'Benchmark: configured rules, no host policy changes'
        # Upper bound includes burst pacing; a missing completion is a failed run.
        timeout = cfg['requests']*cfg['interval_ms']/1000*3+50
        with (folder/'stream.ndjson').open('w',encoding='utf-8') as stream:
            while time.monotonic()-started < timeout and proc.poll() is None:
                analysis.require(not overflow.is_set(), 'Telemetry queue/line overflow')
                try:
                    line = incoming.get(timeout=.025)
                except queue.Empty:
                    line = ''
                if line.startswith('BENCH_WORKLOAD_DONE='):
                    analysis.require(workload_exit is None, 'Duplicate workload completion')
                    workload_exit = int(line.split('=',1)[1])
                    c.close()
                elif line=='BENCH_LOG_BEGIN':
                    analysis.require(workload_exit is not None and not capture, 'Unordered workload log')
                    capture = True
                elif line=='BENCH_LOG_END':
                    finished = capture
                    break
                elif capture:
                    log.append(line)
                elif line.startswith('{'):
                    try:
                        v = contract.parse_json(line)
                    except ValueError:
                        telemetry_ok = False
                        continue
                    if isinstance(v,dict):
                        seq = stream_sequence(v)
                        if seq is not None:
                            telemetry_ok &= last_seq is None or seq==last_seq+1
                            last_seq = seq
                        telemetry_ok &= v.get('type')!='overflow'
                        records.append(v)
                        stream.write(json.dumps(v)+'\n'); stream.flush()
                        # Stream termination after completion is deliberate; it
                        # must not be recorded as a performance rollback.
                        if v.get('type') != 'end' or workload_exit is None:
                            c.ingest(v)
                if workload_exit is None:
                    c.tick()
    finally:
        if c is not None:
            c.close()
        link.close()
        reader.join(timeout=2)
        save(folder/'workload.log','\n'.join(log)+'\n')
        if c is not None:
            # Wait only for this run's already-issued API request to finish so
            # cost accounting cannot silently lose a late/failed response.
            if c.advisor.thread is not None:
                c.advisor.thread.join(timeout=15)
            api_reports = [contract.load(p) for p in sorted((folder/'control').glob('api-*/report.json'))]
            job['api'] = analysis.usage_summary(api_reports,c.requests)
            job['stats'] = c.stats.copy()
            events = [contract.parse_json(line) for line in (folder/'control/events.ndjson').read_text(encoding='utf-8').splitlines()]
            job['stats']['ai_trials_completed'] = sum(e.get('event')=='trial_completed' for e in events)
            job['api_successful_responses'] = sum(r.get('status')=='candidate_valid_not_applied' for r in api_reports)
            if c.sample:
                checks['rules_restored'] = (not c.sample.get('control',{}).get('lease') and
                    c.sample['tiers']=={'normal':900,'background':750} and
                    all(p['cap_reason']!='remote' for p in c.sample['procs']))
            c.reason = 'Benchmark workload finished; see parent report.html'
            c.view()
    checks.update(complete_log=finished, workload_exit_zero=workload_exit==0, uninterrupted_telemetry=telemetry_ok)
    checks['policy_active'] = (c.stats['solver_confirmed']>0 if job['mode']!='rules' else c.stats['solver_confirmed']==0)
    checks['no_control_recovery'] = c.stats['rollbacks']==0
    if job['mode']=='hybrid':
        checks['api_responded_and_validated'] = job['api_successful_responses']>0 and c.stats['api_validated']>0
        checks['api_usage_available'] = job['api']['usage_unknown_requests']==0
    job['checks'] = checks
    analysis.require(all(checks.values()), 'Failed checks: '+','.join(k for k,v in checks.items() if not v))
    metrics = analysis.workload_summary('\n'.join(log),cfg)
    metrics.update(analysis.memory_metrics(records,metrics['elapsed_seconds']))
    job['metrics'] = metrics
    job['status'] = 'complete'
    save(folder/'result.json',job)


def main(args):
    modes = analysis.MODES[:2] if args.no_api else analysis.MODES
    if not args.no_api:
        analysis.require(os.environ.get('OPENAI_API_KEY','').strip(), 'OPENAI_API_KEY is missing')
    out = ROOT/'measurements/policy-benchmark'/(time.strftime('%Y%m%d-%H%M%S')+'-'+uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    fingerprints = inputs_hash()
    revision = subprocess.run(['git','rev-parse','HEAD'],cwd=ROOT,env=compare.without_key(),capture_output=True,text=True).stdout.strip()
    dirty = bool(subprocess.run(['git','status','--porcelain'],cwd=ROOT,env=compare.without_key(),capture_output=True,text=True).stdout)
    experiment = {'schema':1,'step':15,'status':'running','repeats':args.repeats,'modes':modes,'model':args.model,
                  'dashboard_enabled':not args.no_browser,
                  'git_revision':revision,'working_tree_dirty':dirty,'inputs_sha256':fingerprints,
                  'ram_mib':512,'cpus':2,'max_api_requests':0 if args.no_api else args.repeats,
                  'thresholds':{'memory_reduction_percent':5,'p99_regression_percent':5,'throughput_regression_percent':5},
                  'jobs':analysis.plan(args.repeats,args.seed,modes)}
    for job in experiment['jobs']:
        job['status'] = 'pending'
        job['config'] = {'pattern':args.pattern,'seed':job['seed'],'requests':args.requests,'keys':128,
                         'bytes':65536,'interval_ms':20,'pool_blocks':128,'cache_bytes':8388608}
    def publish():
        report = analysis.aggregate(experiment)
        save(out/'experiment.json',experiment)
        save(out/'report.json',report)
        save(out/'report.html',analysis.render(report,experiment))
        return report
    publish()
    print(f'Report: {out / "report.html"}\nMaximum API calls: {experiment["max_api_requests"]}',flush=True)
    if not args.no_browser:
        start_dashboard(out)
    try:
        for index, job in enumerate(experiment['jobs'],1):
            experiment['active_job'], job['status'] = job['id'], 'running'
            publish()
            print(f'[{index}/{len(experiment["jobs"])}] {job["id"]}, seed={job["seed"]}',flush=True)
            try:
                run_job(out,job,args,fingerprints)
            except (ValueError,OSError,subprocess.SubprocessError) as error:
                job['status'], job['failure'] = 'failed', str(error)[:500]
                # Do not send more paid calls after API/auth/network failure.
                if job['mode']=='hybrid' and not job.get('api_successful_responses'):
                    print('Hybrid API did not complete successfully; stopping this experiment.',flush=True)
                    break
            finally:
                save(out/job['id']/'result.json',job)
                publish()
            print(f'  {job["status"]}: {job.get("failure", "completed requests and memory samples verified")}',flush=True)
    except KeyboardInterrupt:
        if experiment.get('active_job'):
            job['status'], job['failure'] = 'interrupted', 'User interrupted experiment'
        experiment['status'] = 'interrupted'
    finally:
        experiment.pop('active_job',None)
        if experiment['status']!='interrupted':
            experiment['status'] = 'complete' if all(j['status']=='complete' for j in experiment['jobs']) else 'incomplete'
        report = publish()
        print(f'Pairs: {report["complete_pairs"]}/{args.repeats}; verdict: {report["verdict"]}\nOpen: {out / "report.html"}',flush=True)
    return 0 if experiment['status']=='complete' and report['complete_pairs']==args.repeats else 1


if __name__=='__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--no-api',action='store_true',help='Compare rules and solver only; never labels an API-free run as AI')
    parser.add_argument('--no-browser',action='store_true',help='Do not start the read-only visual dashboard')
    parser.add_argument('--repeats',type=int,default=3)
    parser.add_argument('--seed',type=int,default=42)
    parser.add_argument('--requests',type=int,default=1750)
    parser.add_argument('--pattern',choices=('steady','burst','ramp'),default='steady')
    parser.add_argument('--model',default=os.environ.get('OPENAI_MODEL','gpt-6.1-terra'))
    parser.add_argument('--qemu',type=Path,default=Path(os.environ.get('ProgramFiles','C:/Program Files'))/'qemu/qemu-system-x86_64.exe')
    args = parser.parse_args()
    if not 1<=args.repeats<=10 or not 0<=args.seed<=2**32-args.repeats or not 1500<=args.requests<=10000:
        parser.error('repeats: 1..10, seed: uint32 with room for repeats, requests: 1500..10000')
    try:
        raise SystemExit(main(args))
    except (ValueError,OSError,subprocess.SubprocessError) as error:
        print(f'Benchmark failed: {error}',file=sys.stderr)
        raise SystemExit(2)
