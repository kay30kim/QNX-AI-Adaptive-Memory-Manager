"""Matched multi-app QNX campaign: normal, burst, pressure and bounded soak runs."""
import argparse
from datetime import datetime, timezone
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import time
from types import SimpleNamespace
import uuid
import webbrowser

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'host'))
import advisor_contract as contract
import multi_benchmark as analysis
from multi_advisor import publish, APPS
from power_activity import check_power, keep_awake, PowerConditionError

spec=importlib.util.spec_from_file_location('multi_lab',ROOT/'scripts/advisor/run-multi-advisor.py')
lab=importlib.util.module_from_spec(spec);spec.loader.exec_module(lab)


def main(args):
    modes=analysis.MODES[:2] if args.no_api else analysis.MODES
    jobs=analysis.plan(args.profiles,args.repeats,args.seconds,args.soak_seconds,args.seed,modes)
    power=check_power(require_ac=sum(j['config']['duration_s'] for j in jobs)>=600)
    with keep_awake(keep_display=True) as active:
        return campaign(args,jobs,{**power,'windows_wake_request':active,
                                  'windows_display_request':active,
                                  'display_hold_requested':True})


def campaign(args,jobs,power):
    if not args.no_api:
        analysis.require(os.environ.get('OPENAI_API_KEY','').strip(),'OPENAI_API_KEY is missing')
    modes=analysis.MODES[:2] if args.no_api else analysis.MODES
    out=ROOT/'measurements/multi-benchmark'/(time.strftime('%Y%m%d-%H%M%S')+'-'+uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    experiment={'schema':1,'step':15,'status':'running','modes':modes,'model':args.model,
                'started_at_utc':datetime.now(timezone.utc).isoformat(),
                'thresholds':analysis.THRESHOLDS, 'repeats':args.repeats,'seconds':args.seconds,
                'soak_seconds':args.soak_seconds,'profiles':args.profiles,
                'ram_mib':512,'cpus':2,'sample_interval_ms':1000,
                'power_at_start':power,'jobs':jobs}
    harness_paths=[ROOT/p for p in ('scripts/advisor/benchmark-multi-advisor.py',
        'scripts/advisor/benchmark-multi-advisor.ps1','host/multi_benchmark.py','host/policy_benchmark.py','host/power_activity.py')]
    def harness_hashes():
        return {str(p.relative_to(ROOT)):hashlib.sha256(p.read_bytes()).hexdigest() for p in harness_paths}
    experiment['harness_sha256']=harness_hashes()
    experiment['max_api_requests']=sum(j['mode']=='hybrid' for j in experiment['jobs'])
    def save():
        report=analysis.aggregate(experiment)
        publish(out/'experiment.json',experiment)
        publish(out/'report.json',report)
        publish(out/'report.html',analysis.render(report,experiment))
        return report
    save()
    print(f'Campaign: {out}\nMaximum API requests: {experiment["max_api_requests"]}',flush=True)
    if not args.no_browser: webbrowser.open((out/'report.html').as_uri())
    fingerprint=None
    try:
        for index,job in enumerate(experiment['jobs'],1):
            experiment['active_job'],job['status']=job['id'],'running'
            save()
            print(f'[{index}/{len(experiment["jobs"])}] {job["id"]}',flush=True)
            cfg=job['config']
            run_args=SimpleNamespace(out=out/job['id'],configs=cfg['apps'],pressure=cfg['pressure'],
                no_api=job['mode']!='hybrid',rules_only=job['mode']=='rules',fault_drill=False,
                no_browser=True,model=args.model,qemu=args.qemu,control_seconds=cfg['control_seconds'],
                timeout=cfg['duration_s']*1.5+90,compact_logs=True)
            try:
                analysis.require(harness_hashes()==experiment['harness_sha256'],'Benchmark harness changed during campaign')
                lab.run(run_args)
                result=contract.load(run_args.out/'report.json')
                job.update(stats=result['stats'],api=result['api'],checks=result['checks'],
                           inputs_sha256=result['inputs_sha256'],ai_rejection_reasons=result['ai_rejection_reasons'])
                if result.get('interrupted'):
                    raise KeyboardInterrupt
                job['inputs_sha256'].update(harness_hashes())
                analysis.require(harness_hashes()==experiment['harness_sha256'],'Benchmark harness changed during run')
                if fingerprint is None: fingerprint=job['inputs_sha256']
                analysis.require(job['inputs_sha256']==fingerprint,'Campaign inputs changed between runs')
                records=[contract.parse_json(s) for s in (run_args.out/'stream.ndjson').read_text(encoding='utf-8').splitlines()]
                apps=result['applications_metrics']
                analysis.require(set(apps)==set(APPS),'Incomplete app metrics')
                memory=analysis.memory_metrics(records,min(a['elapsed_seconds'] for a in apps.values()))
                job['metrics']={**memory,'apps':apps}
                if job['profile']=='pressure':
                    job['checks']['pressure_exercised']=memory['min_free_percent']<25 and memory['pressure_private_peak_mib']>=330
                if job['profile']=='soak':
                    job['checks']['full_soak_duration']=all(a['elapsed_seconds']>=args.soak_seconds-1 for a in apps.values())
                analysis.require(all(job['checks'].values()),'Failed checks: '+','.join(k for k,v in job['checks'].items() if not v))
                job['status']='complete'
            except (ValueError,OSError,subprocess.SubprocessError) as error:
                job['status']='failed'
                job['failure']=str(error)[:500]
                key=os.environ.get('OPENAI_API_KEY','').strip()
                if key: job['failure']=job['failure'].replace(key,'[REDACTED]')
            finally:
                if run_args.out.is_dir(): publish(run_args.out/'benchmark-result.json',job)
                save()
            print(f'  {job["status"]}: {job.get("failure","all requests, control and memory coverage verified")}',flush=True)
            # Stop paid retries after an actual unsuccessful API request. A run
            # that never reached API readiness is still a retained failed run.
            if job.get('api',{}).get('requests') and job.get('stats',{}).get('api_validated',0)==0:
                print('API request did not validate; no further paid calls in this campaign.',flush=True)
                break
    except KeyboardInterrupt:
        job['status'],job['failure']='interrupted','User interrupted campaign'
        experiment['status']='interrupted'
        experiment['stop_reason']='User interrupted campaign; unfinished work is excluded.'
        if run_args.out.is_dir(): publish(run_args.out/'benchmark-result.json',job)
    finally:
        experiment.pop('active_job',None)
        if experiment['status']!='interrupted':
            experiment['status']='complete' if all(j['status']=='complete' for j in experiment['jobs']) else 'incomplete'
        experiment['finished_at_utc']=datetime.now(timezone.utc).isoformat()
        report=save()
        print(f'Completed: {report["complete_jobs"]}/{report["expected_jobs"]}; '
              f'groups: {report["included_pairs"]}/{report["expected_pairs"]}; {report["verdict"]}\nOpen: {out/"report.html"}',flush=True)
    return 0 if experiment['status']=='complete' else 1


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--no-api',action='store_true')
    p.add_argument('--no-browser',action='store_true')
    p.add_argument('--profiles',nargs='+',choices=analysis.PROFILES,default=list(analysis.PROFILES))
    p.add_argument('--repeats',type=int,default=3)
    p.add_argument('--seconds',type=int,default=60)
    p.add_argument('--soak-seconds',type=int,default=600)
    p.add_argument('--seed',type=int,default=42)
    p.add_argument('--model',default=os.environ.get('OPENAI_MODEL','gpt-6.1-terra'))
    p.add_argument('--qemu',type=Path,default=Path(os.environ.get('ProgramFiles','C:/Program Files'))/'qemu/qemu-system-x86_64.exe')
    a=p.parse_args()
    if not 60<=a.seconds<=180 or not 0<=a.soak_seconds<=3600:
        p.error('seconds: 60..180; soak-seconds: 0 or 60..3600')
    try: raise SystemExit(main(a))
    except PowerConditionError as error:
        print(str(error),file=sys.stderr)
        raise SystemExit(2)
    except (ValueError,OSError,subprocess.SubprocessError) as error:
        print(f'Campaign failed: {type(error).__name__}; inspect the printed output directory.',file=sys.stderr)
        raise SystemExit(2)
