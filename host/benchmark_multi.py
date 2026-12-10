"""Multi-application job adapter; all runs retain their raw evidence."""
import importlib.util
from pathlib import Path
from types import SimpleNamespace
import advisor_contract as contract
import multi_benchmark as analysis
from multi_advisor import APPS

ROOT = Path(__file__).resolve().parents[1]

def run_job(out, job, args, fingerprints):
    spec = importlib.util.spec_from_file_location('multi_lab', ROOT / 'scripts/advisor/run-multi-advisor.py')
    lab = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lab)
    cfg = job['config']
    run_args = SimpleNamespace(out=out/job['id'], configs=cfg['apps'], pressure=cfg['pressure'],
        no_api=job['mode']!='hybrid', rules_only=job['mode']=='rules', fault_drill=False,
        no_browser=True, model=args.model, qemu=args.qemu, control_seconds=cfg['control_seconds'],
        timeout=cfg['duration_s']*1.5+90, compact_logs=True)
    lab.run(run_args)
    result = contract.load(run_args.out/'report.json')
    job.update(stats=result['stats'], api=result['api'], checks=result['checks'],
               inputs_sha256=result['inputs_sha256'], ai_rejection_reasons=result['ai_rejection_reasons'])
    if result.get('interrupted'):
        raise KeyboardInterrupt
    if fingerprints is not None:
        analysis.require(job['inputs_sha256']==fingerprints, 'Campaign inputs changed between runs')
    records = [contract.parse_json(s) for s in (run_args.out/'stream.ndjson').read_text(encoding='utf-8').splitlines()]
    apps = result['applications_metrics']
    analysis.require(set(apps)==set(APPS), 'Incomplete app metrics')
    memory = analysis.memory_metrics(records, min(a['elapsed_seconds'] for a in apps.values()))
    job['metrics'] = {**memory, 'apps':apps}
    if job['profile']=='pressure':
        job['checks']['pressure_exercised'] = memory['min_free_percent']<25 and memory['pressure_private_peak_mib']>=330
    if job['profile']=='soak':
        job['checks']['full_soak_duration'] = all(a['elapsed_seconds']>=args.soak_seconds-1 for a in apps.values())
    analysis.require(all(job['checks'].values()), 'Failed checks: '+','.join(k for k,v in job['checks'].items() if not v))
    job['status'] = 'complete'
