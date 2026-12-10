"""Single-application job adapter for the shared benchmark campaign."""
import json
import hashlib
import os
from pathlib import Path
import queue
import subprocess
import threading
import time
import advisor_contract as contract
import policy_benchmark as analysis
import qnx_shadow_compare as compare
import advisor_guest as lab
from live_advisor import Controller, stream_sequence
from recording_io import publish as save
ROOT = Path(__file__).resolve().parents[1]

def inputs_hash():
    files = [ROOT/'.build/qnx'/n for n in ('memgov','memgovctl','memory_workload','memgov_policy_test')]
    files += [compare.DEFAULT_EVALUATOR, ROOT/'config/memgov-live.conf', ROOT.parent/'qnx-hello-vm/output/build/ifs.build']
    files += [ROOT/p for p in ('host/live_advisor.py','host/openai_shadow.py','host/advisor_contract.py',
                              'host/qnx_shadow_compare.py','host/policy_benchmark.py','host/recording_io.py','host/qemu_serial.py',
                              'host/benchmark_single.py','host/benchmark_campaign.py','host/advisor_guest.py','host/qnx_ifs.py')]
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

