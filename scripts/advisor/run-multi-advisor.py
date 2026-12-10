"""Three independent QNX applications, one solver/OpenAI policy and live view."""
import argparse
import copy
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
import webbrowser

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT/'host'))
import advisor_contract as contract
import policy_benchmark as analysis
import qnx_shadow_compare as compare
from live_advisor import command_for, stream_sequence
from recording_io import error_details
from multi_advisor import APPS, MultiController, members, publish

spec = importlib.util.spec_from_file_location('live_lab', ROOT/'scripts/advisor/run-live-advisor.py')
lab = importlib.util.module_from_spec(spec)
spec.loader.exec_module(lab)


def configs():
    return {name: {'pattern':'steady', 'seed':42+i, 'requests':3000, 'keys':blocks,
                   'bytes':65536, 'interval_ms':20, 'pool_blocks':blocks, 'cache_bytes':blocks*65536,
                   'health_window':100}
            for i, (name, blocks) in enumerate(zip(APPS, (32, 128, 192)))}


def commands(cfg, pressure=None, compact_logs=False):
    lines = ['#!/bin/sh', lab.SERIAL_DRIVER, 'waitfor /dev/ser1 10',
             '/proc/boot/memgov -i 1000 -c /proc/boot/memgov-multi.conf -s /dev/shmem/state > /dev/shmem/memgov.log 2>&1 &',
             'sleep 2', '/proc/boot/memgovctl stream 1000 --commands --serial-raw < /dev/ser1 > /dev/ser1 2>&1 &',
             'stream_pid=$!', 'sleep 1']
    if pressure:
        flags = ' '.join(f'--{k.replace("_", "-")} {v}' for k,v in pressure.items())
        lines += [f'/proc/boot/pressure-load {flags} > /dev/shmem/pressure.log 2>&1 &', 'pressure_pid=$!']
    for index, (name, options) in enumerate(cfg.items()):
        flags = ' '.join(f'--{k.replace("_", "-")} {v}' for k, v in options.items())
        # A fixed, closed set of names and options; no shell input from the API.
        lines += [f'/proc/boot/{name} --mode cache --memgov --live-cache {flags} > /dev/shmem/{name}.log 2>&1 &',
                  f'app_{index}=$!']
    for index, name in enumerate(cfg):
        lines += [f'wait $app_{index}', f'echo MULTI_DONE:{name}:$? > /dev/ser1']
    if pressure:
        lines += ['wait $pressure_pid', 'echo PRESSURE_DONE:$? > /dev/ser1']
    lines += ['sleep 4', 'kill -TERM $stream_pid', 'wait $stream_pid', 'sleep 1']
    for name in cfg:
        export = "grep -v '^@@CACHE state=running '" if compact_logs else 'cat'
        lines += [f'echo MULTI_LOG_BEGIN:{name} > /dev/ser1', f'{export} /dev/shmem/{name}.log > /dev/ser1',
                  f'echo MULTI_LOG_END:{name} > /dev/ser1']
    if pressure:
        lines += ['echo PRESSURE_LOG_BEGIN > /dev/ser1', 'cat /dev/shmem/pressure.log > /dev/ser1',
                  'echo PRESSURE_LOG_END > /dev/ser1']
    return lines + ['echo MULTI_FINISHED > /dev/ser1', 'sleep 20']


def restored(sample):
    return bool(sample) and not sample['control']['lease'] and sample['tiers'] == {'normal':900, 'background':750} and all(
        p['cap_reason'] != 'remote' for p in sample['procs'])


class Drill:
    """Explicit actuator/fault injection, never counted as an OpenAI candidate."""
    def __init__(self):
        self.stage, self.checks = 0, {}
        self.at = 0
        self.ack = False

    def tick(self, c, record):
        now = c.clock()
        ps = members(c.sample)
        if self.stage == 0 and c.enabled and c.stats['solver_confirmed'] and c.healthy():
            confirmed = [e['host_monotonic_s'] for e in c.events if e['event']=='policy_confirmed']
            if not confirmed or now-confirmed[-1] < 5.5:
                return
            c.next_solver = now+120
            self.before = copy.deepcopy(c.sample)
            self.plan = {'tier_normal':925, 'tier_background':800, 'caps':[
                {'pid':ps[n]['pid'], 'cap':max(4*1048576, ps[n]['private']+524288)} for n in ('nav-cache','media-cache')]}
            invalid = copy.deepcopy(c.sample)
            next(p for p in invalid['procs'] if p['name']=='media-cache')['start_ns'] += 1
            c.wire(command_for(self.plan, invalid, 128*1048576, 9001))
            self.at, self.stage = now, 1
            c.log('test_invalid_second_app', synthetic=True)
        elif self.stage == 1:
            if record.get('type')=='reply' and record.get('request_id')==9001:
                self.ack = True
                self.checks['invalid_second_app_rejected'] = bool(record.get('result')) and not record.get('applied')
            if self.ack and record.get('type')=='sample' and record['t_ns']>self.before['t_ns']:
                before = {p['pid']:p['cap'] for p in self.before['procs']}
                self.checks['invalid_batch_no_partial_write'] = record['tiers']==self.before['tiers'] and all(
                    p['cap']==before[p['pid']] for p in ps.values())
                snapshot = compare.bridge(c.evaluator, {'operation':'prepare','records':c.records})
                self.capacity_before = {p['pid']:c.health[p['pid']]['cache_capacity'] for p in ps.values()}
                self.checks['joint_trial_sent'] = c.apply(self.plan, snapshot, 'advisor')
                self.stage, self.at = 2, now
                c.log('test_two_app_trial', synthetic=True, bypasses_ranking_for_test_only=True)
        elif self.stage == 2 and c.stats['ai_confirmed']:
            self.checks['both_caps_confirmed'] = all(next(p for p in c.sample['procs'] if p['pid']==x['pid'])['cap']==x['cap'] for x in self.plan['caps'])
            shrunk = all(c.health.get(x['pid'],{}).get('cache_capacity', 2**63)<self.capacity_before[x['pid']] for x in self.plan['caps'])
            if not shrunk and now-self.at < 5:
                return
            self.checks['both_cache_capacities_reduced'] = shrunk
            pid = ps['safety-ui']['pid']
            h = c.health[pid]
            c.ingest({'type':'event','kind':'report','pid':pid,'items':{**{k:h[k] for k in
                ('health','requests','failures','p99_us','rps_milli','cache_capacity')}, 'requests':h['requests']+1, 'failures':1}})
            c.enabled = False
            self.stage = 3
            c.log('test_critical_health_failure', synthetic=True)
        elif self.stage == 3 and restored(c.sample):
            self.checks['one_app_failure_reverted_whole_policy'] = c.stats['rollbacks'] == 1 and all(p['cap']==0 for p in ps.values())
            self.stage = 4
            c.log('test_multi_app_drill_complete', synthetic=True)


def run(args):
    key = '' if args.no_api or args.fault_drill else os.environ.get('OPENAI_API_KEY','').strip()
    analysis.require(args.no_api or args.fault_drill or key, 'OPENAI_API_KEY is missing')
    out = getattr(args, 'out', None) or ROOT/'measurements/multi-advisor'/(time.strftime('%Y%m%d-%H%M%S')+'-'+uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    cfg = copy.deepcopy(getattr(args, 'configs', None) or configs())
    pressure = getattr(args, 'pressure', None)
    rules_only = getattr(args, 'rules_only', False)
    control_seconds = getattr(args, 'control_seconds', 40)
    timeout = getattr(args, 'timeout', 110)
    compact_logs = getattr(args, 'compact_logs', False)
    paths = [ROOT/p for p in ('host/multi_advisor.py','host/live_advisor.py','scripts/advisor/run-multi-advisor.py',
             'scripts/advisor/run-live-advisor.py','host/qemu_serial.py','host/openai_shadow.py',
             'host/qnx_shadow_compare.py','host/advisor_contract.py','host/recording_io.py','config/memgov-multi.conf')]
    # Keep one fingerprint across normal and pressure runs in a campaign.
    paths += [ROOT/'.build/qnx'/n for n in ('memgov','memgovctl','memory_workload','memload')]
    paths += [compare.DEFAULT_EVALUATOR]
    report = {'step':16, 'mode':'rules_only' if rules_only else 'synthetic_fault_drill' if args.fault_drill else 'solver_only' if args.no_api else 'solver_openai',
              'applications':cfg, 'classes':APPS, 'checks':{}, 'passed':False,
              'measured_ai_superiority':False, 'synthetic_faults':args.fault_drill,
              'control_window_seconds':control_seconds, 'sample_interval_ms':1000, 'pressure':pressure,
              'compact_logs':compact_logs,
              'inputs_sha256':{str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in paths}}
    publish(out/'report.json', report)
    print(f'Live view: {out / "status.html"}\nMaximum API requests: {1 if key else 0}', flush=True)
    aliases = {n:ROOT/'.build/qnx/memory_workload' for n in APPS}
    aliases['memgov-multi.conf'] = ROOT/'config/memgov-multi.conf'
    if pressure:
        aliases['pressure-load'] = ROOT/'.build/qnx/memload'
    lab.build_guest(out, 0, commands=commands(cfg, pressure, compact_logs), extra_files=aliases)
    link = lab.SerialGuest(args.qemu, out, compare.without_key())
    incoming, overflow = queue.Queue(4096), threading.Event()
    reader_errors = []
    def read():
        operation = 'open_guest_log'
        try:
            with (out/'guest.log').open('wb') as log:
                while True:
                    operation = 'read_serial'
                    line = link.readline(1024*1024+1)
                    if not line:
                        break
                    operation = 'write_guest_log'
                    log.write(line); log.flush()
                    if len(line)>1024*1024:
                        overflow.set(); break
                    try:
                        incoming.put_nowait(line.decode('utf-8', errors='replace').strip())
                    except queue.Full:
                        overflow.set(); break
        except OSError as error:
            reader_errors.append((operation, error))
    reader = threading.Thread(target=read, daemon=True)
    reader.start()
    c = MultiController(link.send, out, key=key, model=args.model, max_requests=1 if key else 0)
    c.synthetic = args.fault_drill
    if rules_only:
        c.enabled = False
        c.phase, c.reason = 'rules', 'Configured QNX rules; no solver or API control'
    c.view()
    if not args.no_browser:
        webbrowser.open((out/'status.html').as_uri())
    drill = Drill() if args.fault_drill else None
    logs = {n:[] for n in APPS}
    exits, captured, records = {}, set(), []
    capture = None
    pressure_lines, pressure_capture, pressure_exit, pressure_complete = [], False, None, False
    checks = report['checks']
    checks.update(uninterrupted_telemetry=True, critical_never_capped=True, shutdown_restored_while_apps_alive=False)
    began, ready_at, stop_at, last_seq = time.monotonic(), None, None, None
    finished = False
    progress_at = began+30
    operation = 'open_stream'
    def record_error(error, stage):
        details = error_details(error, stage)
        report.setdefault('error_type', type(error).__name__)
        errors = report.setdefault('host_errors', [])
        if details not in errors:
            errors.append(details)
            print(json.dumps({'host_error':details}), file=sys.stderr, flush=True)
        checks['runner_completed_without_exception'] = False
    try:
        with (out/'stream.ndjson').open('w', encoding='utf-8') as stream:
            while time.monotonic()-began < timeout and link.proc.poll() is None:
                if reader_errors:
                    operation, error = reader_errors[0]
                    raise error
                operation = 'process_telemetry'
                analysis.require(not overflow.is_set(), 'Telemetry queue/line overflow')
                try:
                    line = incoming.get(timeout=.025)
                except queue.Empty:
                    line = ''
                record = {}
                if line.startswith('PRESSURE_DONE:'):
                    analysis.require(pressure_exit is None, 'Duplicate pressure completion')
                    pressure_exit = int(line.split(':')[1])
                elif line == 'PRESSURE_LOG_BEGIN':
                    pressure_capture = True
                elif line == 'PRESSURE_LOG_END':
                    pressure_complete = pressure_capture
                    pressure_capture = False
                elif pressure_capture:
                    pressure_lines.append(line)
                elif line.startswith('MULTI_DONE:'):
                    _, name, code = line.split(':')
                    analysis.require(name in APPS and name not in exits, 'Invalid/duplicate completion')
                    exits[name] = int(code)
                elif line.startswith('MULTI_LOG_BEGIN:'):
                    name = line.split(':')[1]
                    analysis.require(name in exits and name not in captured and capture is None, 'Unordered log')
                    capture = name
                elif line.startswith('MULTI_LOG_END:'):
                    analysis.require(capture == line.split(':')[1], 'Unordered log end')
                    captured.add(capture); capture = None
                elif line == 'MULTI_FINISHED':
                    finished = True
                    break
                elif capture:
                    logs[capture].append(line)
                elif line.startswith('{'):
                    try:
                        record = contract.parse_json(line)
                        analysis.require(isinstance(record, dict), 'Invalid telemetry')
                    except ValueError:
                        checks['uninterrupted_telemetry'] = False
                        c.rollback('malformed_telemetry', terminal=True)
                        record = {}
                    if record:
                        seq = stream_sequence(record)
                        if seq is not None:
                            checks['uninterrupted_telemetry'] &= last_seq is None or seq==last_seq+1
                            last_seq = seq
                        checks['uninterrupted_telemetry'] &= record.get('type')!='overflow'
                        records.append(record)
                        operation = 'write_stream'
                        stream.write(json.dumps(record)+'\n'); stream.flush()
                        operation = 'ingest_controller'
                        if record.get('type') != 'end' or not exits:
                            c.ingest(record)
                        if record.get('type')=='sample':
                            checks['critical_never_capped'] &= all(p['class']=='critical' and p['cap']==0 for p in record['procs'] if p['name']=='safety-ui')
                if ready_at is None and c.healthy():
                    operation = 'record_app_readiness'
                    ready_at = time.monotonic()
                    c.log('all_applications_ready', applications=list(APPS))
                if drill and not c.closed:
                    operation = 'fault_drill'
                    drill.tick(c, record)
                if not c.closed and ((ready_at and time.monotonic()-ready_at >= control_seconds)
                                     or (drill and drill.stage==4) or exits):
                    stop_at = c.sample['t_ns'] if c.sample else None
                    operation = 'close_controller'
                    c.close()
                if c.closed and members(c.sample) and restored(c.sample) and c.sample['t_ns'] > (stop_at or 0):
                    checks['shutdown_restored_while_apps_alive'] = True
                operation = 'controller_tick'
                c.tick()
                if time.monotonic() >= progress_at:
                    operation = 'print_progress'
                    print(f'  progress {int(time.monotonic()-began)}s; phase={c.phase}; '
                          f'app requests='+','.join(str(c.health.get(p['pid'],{}).get('requests',0))
                          for p in (members(c.sample) or {}).values()), flush=True)
                    progress_at += 30
    except KeyboardInterrupt:
        report['interrupted'] = True
        checks['runner_completed_without_interruption'] = False
    except (OSError, ValueError, subprocess.SubprocessError) as e:
        record_error(e, operation)
    finally:
        # A status/evidence failure in close must still release the guest and
        # preserve its original failure instead of replacing it with cleanup.
        try:
            c.close()
        except (OSError, ValueError, subprocess.SubprocessError) as error:
            record_error(error, 'close_controller')
        try:
            link.close()
        except (OSError, subprocess.SubprocessError) as error:
            record_error(error, 'close_guest')
        reader.join(timeout=2)
        for stage, error in reader_errors:
            record_error(error, stage)
        if c.advisor.thread is not None:
            c.advisor.thread.join(timeout=15)
        for name in APPS:
            publish(out/f'{name}.log', '\n'.join(logs[name])+'\n')
        checks['all_apps_completed'] = finished and captured==set(APPS) and exits==dict.fromkeys(APPS,0)
        checks['all_apps_healthy_before_control'] = ready_at is not None
        checks['shared_solver_applied'] = c.stats['solver_confirmed'] > 0 if not rules_only else c.stats['solver_confirmed']==0
        metrics = {}
        for name in APPS:
            try:
                metrics[name] = analysis.workload_summary('\n'.join(logs[name]), cfg[name])
                checks[name+'_requests_integrity_cleanup'] = True
            except ValueError as error:
                checks[name+'_requests_integrity_cleanup'] = False
                report.setdefault('workload_errors', {})[name] = str(error)
        if pressure:
            publish(out/'pressure.log', '\n'.join(pressure_lines)+'\n')
            checks['pressure_workload_completed'] = pressure_complete and pressure_exit == 0
        if drill:
            checks.update(drill.checks)
            checks['fault_drill_finished'] = drill.stage == 4
        else:
            checks['no_unexpected_rollback'] = c.stats['rollbacks'] == 0
        reports = [contract.load(p) for p in sorted(out.glob('api-*/report.json'))]
        report['api'] = analysis.usage_summary(reports, c.requests)
        if key:
            checks['api_validated_three_app_observation'] = c.stats['api_validated']>0 and any(
                {m['name']:m['class'] for m in contract.load(p)['observation']['models']} == APPS for p in out.glob('api-*/request.json'))
            checks['api_usage_available'] = report['api']['usage_unknown_requests'] == 0
        events = [contract.parse_json(line) for line in (out/'events.ndjson').read_text(encoding='utf-8').splitlines()]
        report.update(stats={**c.stats, 'ai_trials_completed':sum(e['event']=='trial_completed' for e in events)},
                      status_publication=copy.deepcopy(c.status_publication),
                      applications_metrics=metrics, api_requests=c.requests,
                      controller_events=events, elapsed_host_s=time.monotonic()-began,
                      ai_rejection_reasons=[e['reason'] for e in events if e['event']=='ai_rejected'],
                      passed=all(checks.values()))
        publish(out/'report.json', report)
        c.outcome, c.observing = report, False
        c.phase = 'completed' if report['passed'] else 'verification_failed'
        c.reason = 'Control and completion checks of the three applications finished. An AI saving needs separate repeated comparisons.'
        c.view()
        print(json.dumps({'passed':report['passed'], 'checks':checks, 'stats':c.stats}, indent=2), flush=True)
        print(f'Open: {out / "status.html"}\nReport: {out / "report.json"}', flush=True)
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--no-api', action='store_true')
    parser.add_argument('--fault-drill', action='store_true')
    parser.add_argument('--no-browser', action='store_true')
    parser.add_argument('--model', default=os.environ.get('OPENAI_MODEL','gpt-6.1-terra'))
    parser.add_argument('--qemu', type=Path, default=Path(os.environ.get('ProgramFiles','C:/Program Files'))/'qemu/qemu-system-x86_64.exe')
    try:
        raise SystemExit(run(parser.parse_args()))
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(json.dumps({'host_error':error_details(error, 'run_or_finalize')}), file=sys.stderr)
        raise SystemExit(2)
