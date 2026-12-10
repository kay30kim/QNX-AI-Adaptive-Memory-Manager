"""Run the live advisor in a new diskless QNX VM; never takes over an existing VM."""
import argparse
import copy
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
import qnx_shadow_compare as compare
from live_advisor import Controller, command_for
from qemu_serial import SerialGuest

# Dedicated QEMU UART, not an interactive terminal. QNX's 8250 driver leaves
# the hardware FIFOs disabled unless -t/-T are supplied. Enable receive FIFO
# at the first byte and batch transmit interrupts, instead of overflowing a
# one-byte receiver / interrupting the guest for every telemetry byte.
# See QNX SDP 8.0 Utilities Reference: devc-ser8250 and devc-* options.
# COM1 belongs to the boot/kernel debug callout. Use COM2 exclusively for
# control; its first driver instance is still named /dev/ser1.
# Allow a bounded burst of control frames while command replies wait for output.
# The default 2 KiB driver input queue can truncate such a burst mid-command.
SERIAL_DRIVER = 'devc-ser8250 -E -S -F -b 115200 -I 8192 -t 1 -T 14 -u 1 2f8,3'


def build_guest(out, seconds, commands=None, extra_files=None):
    vm = ROOT.parent/'qnx-hello-vm'
    sdk = Path(json.loads((ROOT/'qnx.local.json').read_text(encoding='utf-8-sig'))['SdkEnv'])
    commands = commands if commands is not None else ['#!/bin/sh', SERIAL_DRIVER, 'waitfor /dev/ser1 10',
                '/proc/boot/memgov_policy_test > /dev/shmem/policy-test.log 2>&1',
                'echo POLICY_EXIT=$? > /dev/shmem/policy-exit.log',
                '/proc/boot/memgov -c /proc/boot/memgov-live.conf -s /dev/shmem/state > /dev/shmem/memgov.log 2>&1 &',
                'sleep 2',
                '/proc/boot/memgovctl stream 1000 --commands --serial-raw < /dev/ser1 > /dev/ser1 2>&1 &',
                'sleep 1',
                f'/proc/boot/memory_workload --mode cache --memgov --live-cache --bytes 65536 --pool-blocks 128 --cache-bytes 8388608 --keys 128 --requests {seconds*50+1500} --interval-ms 20 > /dev/shmem/workload.log 2>&1',
                'echo WORKLOAD_EXIT=$? >> /dev/shmem/workload.log', 'sleep 20']
    (out/'live.sh').write_text('\n'.join(commands)+'\n',encoding='ascii',newline='\n')
    base = (vm/'output/build/ifs.build').read_text()
    if base.count('/proc/boot/hello\n') != 1:
        raise ValueError('Unsupported boot template')
    base = base.replace('/proc/boot/hello\n','/proc/boot/sh /proc/boot/live.sh\n',1)
    # Do not launch the interactive startup script after the dedicated experiment.
    base = base.replace('    /proc/boot/startup.sh','    waitfor /dev/shmem/never-start-another-service 3600')
    files = {name:ROOT/'.build/qnx'/name for name in ('memgov','memgovctl','memory_workload','memgov_policy_test')}
    files.update({'live.sh':out/'live.sh','memgov-live.conf':ROOT/'config/memgov-live.conf'})
    files.update(extra_files or {})
    for name, path in files.items():
        if not path.is_file():
            raise ValueError(f'Missing binary: {name}')
        base += f'\n[uid=0 gid=0 perms=0755] /proc/boot/{name}={path.as_posix()}\n'
    (out/'live.build').write_text(base,encoding='ascii')
    target = sdk.parent/'target/qnx'
    batch = (f'@echo off\ncall "{sdk}" >nul\n@echo off\nif errorlevel 1 exit /b 1\ncd /d "{vm}"\n'
             f'set "MKFS_PATH={target}/x86_64;{target}/x86_64/boot/sys;{target};."\nset "PROCESSOR=x86_64"\n'
             f'mkifs -o "{out}" "{out / "live.build"}" "{out / "live.bin"}"\nexit /b %errorlevel%\n')
    (out/'build.cmd').write_text(batch,encoding='ascii')
    subprocess.run(['cmd','/d','/c',str(out/'build.cmd')],env=compare.without_key(),check=True)


def run(args):
    out = ROOT/'measurements/live-advisor'/(time.strftime('%Y%m%d-%H%M%S')+'-'+uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    print(f'Live view: {out / "status.html"}',flush=True)
    build_guest(out, args.seconds)
    key = '' if args.no_api or args.fault_drill else os.environ.get('OPENAI_API_KEY','').strip()
    if not (args.no_api or args.fault_drill) and not key:
        raise ValueError('OPENAI_API_KEY is missing')
    link = SerialGuest(args.qemu,out,compare.without_key())
    proc = link.proc
    incoming = queue.Queue(2048)
    overflow = threading.Event()
    def read():
        with (out/'guest.log').open('wb') as log:
            while True:
                line = link.readline(1024*1024+1)
                if not line:
                    break
                log.write(line); log.flush()
                try:
                    obj = contract.parse_json(line.strip())
                    if isinstance(obj,dict):
                        incoming.put_nowait(obj)
                except queue.Full:
                    overflow.set(); break
                except ValueError:
                    continue
    reader = threading.Thread(target=read,daemon=True)
    reader.start()
    def send(line):
        link.send(line)
    c = Controller(send,out,key=key,model=args.model,max_requests=args.max_api_requests)
    c.synthetic = args.fault_drill
    began = time.monotonic()
    drill_stage, checks, injected_at = 0, {}, 0
    bad_cases = ['stale_time','reused_pid','protected_pid','below_minimum_cap','tier_out_of_bounds']
    bad_index, awaiting_sample = 0, False
    bad_sample_ns = 0
    probes = []
    def bad_command(name):
        s = copy.deepcopy(c.sample)
        plan = {'tier_normal':925,'tier_background':800,'caps':[]}
        target = next(x for x in s['procs'] if x['name']=='memory_workload')
        if name == 'stale_time': s['t_ns'] = 1
        if name == 'reused_pid':
            target['start_ns'] += 1
            plan['caps'] = [{'pid':target['pid'],'cap':16*1048576}]
        if name == 'below_minimum_cap':
            target['private'] = 0  # Deliberately bypass only the HOST helper in this fault test.
            plan['caps'] = [{'pid':target['pid'],'cap':1}]
        if name == 'tier_out_of_bounds': plan['tier_normal'] = 951
        line = command_for(plan,s,128*1048576)
        if name == 'protected_pid':
            protected = next(x for x in s['procs'] if x['pid']==1)
            line += f" 1:{protected['start_ns']}:0:16777216:1"
        return line
    seen = []
    def pump(wait=.05):
        try:
            v = incoming.get(timeout=wait)
            seen.append(v)
            with (out/'stream.ndjson').open('a',encoding='utf-8') as f:
                f.write(json.dumps(v)+'\n')
            c.ingest(v)
            return v
        except queue.Empty:
            return None
    try:
        while time.monotonic()-began < args.seconds and proc.poll() is None:
            v = pump()
            if overflow.is_set():
                c.rollback('telemetry_queue_overflow',terminal=True)
                break
            c.tick()
            if args.fault_drill and c.sample:
                # Explicitly labelled actuator tests, NOT OpenAI superiority.
                if drill_stage == 0 and c.stats['solver_confirmed'] and c.healthy():
                    if not probes:
                        # Unknown commands have no actuator effect and echo their
                        # received bytes. A burst exposes the old Windows stdio
                        # drop path while normal telemetry/heartbeats continue.
                        probes = [f'transport-probe {i:02d} '+('mode=solver-'*8) for i in range(32)]
                        for line in probes:
                            send(line)
                        injected_at = time.monotonic()
                        c.log('test_transport_probes', synthetic=True, count=len(probes))
                        continue
                    replies = [x for x in seen if x.get('type')=='reply' and x.get('cmd')=='transport-probe']
                    if len(replies)<len(probes) and time.monotonic()-injected_at<5:
                        continue
                    checks['serial_commands_intact'] = ([x.get('received') for x in replies]==[x+'\n' for x in probes]
                        and all(x.get('result') and not x.get('applied') for x in replies))
                    if not checks['serial_commands_intact']:
                        break
                    checks['solver_applied'] = True
                    c.enabled = False
                    c.lease_wanted = False
                    send(bad_command(bad_cases[bad_index]))
                    bad_sample_ns = c.sample['t_ns']
                    drill_stage, injected_at = 1,time.monotonic()
                    c.log('test_stale_plan_sent', synthetic=True)
                elif drill_stage == 1 and v and v.get('type')=='reply' and v.get('cmd')=='live-plan':
                    checks[bad_cases[bad_index]+'_rejected'] = v.get('result') != 0
                    awaiting_sample = True
                elif drill_stage == 1 and awaiting_sample and v and v.get('type')=='sample' and v['t_ns']>bad_sample_ns:
                    checks[bad_cases[bad_index]+'_no_partial_write'] = (v['tiers']=={'normal':950,'background':850}
                        and all(p['cap_reason'] != 'remote' for p in v['procs']))
                    bad_index += 1
                    awaiting_sample = False
                    if bad_index < len(bad_cases):
                        send('lease 3000 holder=ai-live mode=solver')
                        send(bad_command(bad_cases[bad_index]))
                        bad_sample_ns = c.sample['t_ns']
                        continue
                    # Re-enable only for a controlled actuator trial; ranking is tested separately.
                    c.enabled = True
                    snap = compare.bridge(c.evaluator,{'operation':'prepare','records':c.records})
                    pid = next(p['pid'] for p in c.sample['procs'] if p['name']=='memory_workload')
                    c.apply({'tier_normal':925,'tier_background':800,'caps':[{'pid':pid,'cap':16*1048576}]},snap,'advisor')
                    drill_stage = 2
                    c.log('test_actuator_trial', synthetic=True, bypasses_ranking_for_test_only=True)
                elif drill_stage == 2 and c.stats['ai_confirmed']:
                    checks['synthetic_trial_applied'] = True
                    hpid = next(iter(c.trial['health']))
                    h = c.health[hpid]
                    c.ingest({'type':'event','kind':'report','pid':hpid,'items':{'health':1,
                              'requests':h['requests']+1,'failures':h['failures']+1,'p99_us':h['p99_us'],'rps_milli':h['rps_milli']}})
                    drill_stage = 3
                    c.log('test_failure_injected', synthetic=True)
                elif drill_stage == 3 and any(e['event']=='rollback_confirmed' for e in c.events):
                    checks['regression_rollback_confirmed'] = True
                    c.enabled = False
                    send('lease 3000 holder=ai-live mode=solver')
                    send(command_for({'tier_normal':950,'tier_background':850,'caps':[]},c.sample,128*1048576))
                    drill_stage,injected_at = 4,time.monotonic()
                    c.log('test_heartbeat_stopped', synthetic=True)
                elif drill_stage == 4 and time.monotonic()-injected_at > 4:
                    checks['lease_expiry_event'] = any(x.get('kind')=='fallback' and x.get('reason','').startswith('lease expired:') for x in seen)
                    checks['lease_expiry_restored'] = (not c.sample['control']['lease'] and c.sample['tiers']=={'normal':900,'background':750})
                    break
        if not c.sample:
            raise ValueError('No live telemetry; inspect guest.log')
    finally:
        c.close()
        # Collect independent target fallback/readback after releasing the lease.
        until = time.monotonic()+4
        while time.monotonic()<until and proc.poll() is None:
            pump()
        link.close()
        reader.join(timeout=1)
        if c.sample:
            checks['shutdown_rules_restored'] = not c.sample.get('control',{}).get('lease') and c.sample['tiers']=={'normal':900,'background':750}
        checks['solver_confirmed'] = c.stats['solver_confirmed'] > 0
        if args.fault_drill:
            checks['drill_finished'] = drill_stage == 4
        else:
            checks['no_unexpected_control_failure'] = c.stats['rollbacks'] == 0
            if not args.no_api:
                checks['api_candidate_validated'] = c.stats['api_validated'] > 0
        c.phase = 'stopped_rules_confirmed' if checks.get('shutdown_rules_restored') else 'stopped_unconfirmed'
        c.reason = 'QNX lab ended; inspect report.json'
        c.view()
        report = {'step':14,'mode':'fault_drill' if args.fault_drill else 'solver_only' if args.no_api else 'openai_live',
                  'checks':checks,'passed':all(checks.values()),'stats':c.stats,'api_requests':c.requests,
                  'measured_ai_superiority':False,'synthetic_faults':args.fault_drill}
        compare.write_json(out/'report.json',report)
        print(json.dumps(report,indent=2),flush=True)
        print(f'Report: {out / "report.json"}\nOpen: {out / "status.html"}',flush=True)
    return 0 if report['passed'] else 1


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--seconds',type=int,default=60)
    p.add_argument('--no-api',action='store_true')
    p.add_argument('--fault-drill',action='store_true')
    p.add_argument('--max-api-requests',type=int,default=1)
    p.add_argument('--model',default=os.environ.get('OPENAI_MODEL','gpt-6.1-terra'))
    p.add_argument('--qemu',type=Path,default=Path(os.environ.get('ProgramFiles','C:/Program Files'))/'qemu/qemu-system-x86_64.exe')
    a = p.parse_args()
    if not 20<=a.seconds<=600 or not 1<=a.max_api_requests<=6:
        p.error('seconds must be 20..600 and max-api-requests 1..6')
    try:
        raise SystemExit(run(a))
    except (ValueError,OSError,subprocess.SubprocessError) as e:
        print(f'Live lab failed: {type(e).__name__}; inspect the printed output directory.',file=sys.stderr)
        raise SystemExit(2)
