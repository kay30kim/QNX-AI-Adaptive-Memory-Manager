"""Capture/replay actual memgov telemetry, then score solver and API plans in Rust.

Only fitted managed-process measurements are sent to OpenAI. The evaluator has
no control channel; neither candidate nor solver policy is applied by this tool.
"""
import argparse
import copy
from datetime import datetime, timezone
import hashlib
import html
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import time
import uuid

import advisor_contract as contract
import openai_shadow as shadow

ROOT = Path(__file__).resolve().parents[1]
MAX_STREAM = 64 * 1024 * 1024
MAX_BRIDGE = 16 * 1024 * 1024
DEFAULT_EVALUATOR = ROOT / 'host/memgov-studio/target/release' / ('memgov-shadow.exe' if os.name == 'nt' else 'memgov-shadow')


def without_key():
    return {k: v for k, v in os.environ.items() if k.upper() != 'OPENAI_API_KEY'}


def write_json(path, value):
    path.write_text(json.dumps(value, indent=2, ensure_ascii=True, allow_nan=False), encoding='utf-8')


def read_stream(path):
    if path.is_dir():
        path = path / 'stream.ndjson'
    with path.open('rb') as f:
        raw = f.read(MAX_STREAM + 1)
    if len(raw) > MAX_STREAM:
        raise ValueError('Stream exceeds 64 MiB; export a shorter session.')
    records = []
    for line in raw.splitlines():
        if not line.strip():
            continue
        value = contract.parse_json(line)
        if type(value) is not dict:
            raise ValueError('Stream lines must be JSON objects.')
        if value.get('type') in ('sample', 'event', 'status'):
            records.append(value)
    if not records:
        raise ValueError('No memgov records in the stream.')
    return path, records, hashlib.sha256(raw).hexdigest()


def bridge(exe, message):
    data = json.dumps(message, allow_nan=False).encode()
    if len(data) > MAX_BRIDGE:
        raise ValueError('Evaluator input exceeds 16 MiB; use a shorter stream.')
    try:
        result = subprocess.run([str(exe)], input=data, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                timeout=30, env=without_key(), check=False)
    except subprocess.TimeoutExpired:
        raise ValueError('Evaluator exceeded 30 seconds; no policy applied.') from None
    if result.returncode:
        # Rust only prints our fixed diagnostic labels, never keys or model output.
        raise ValueError(result.stderr.decode('utf-8', errors='replace').strip()[:1000])
    if len(result.stdout) > MAX_BRIDGE:
        raise ValueError('Evaluator output exceeds its size limit.')
    value = json.loads(result.stdout)
    if type(value) is not dict:
        raise ValueError('Evaluator returned an invalid object.')
    return value


def capture_qnx(out, qemu):
    """Use the already-tested diskless guest harness; do not touch an existing VM."""
    spec = importlib.util.spec_from_file_location('memory_capture', ROOT / 'scripts/advisor/verify-memory-control.py')
    capture = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(capture)
    scenarios = json.loads((ROOT / 'scenarios/battery.json').read_text(encoding='utf-8'))['scenarios']
    scenario = copy.deepcopy(next(s for s in scenarios if s['name'] == 'ram-contract'))
    # Active memgov is essential: dry-run cap counters describe intentions,
    # not enforced limits. Only this fixed capture config runs on the guest.
    scenario['variants']['shadow'] = {'as': 'rules', 'config': 'memgov-shadow.conf', 'vars': {'policy': 'greedy'}}
    key = os.environ.pop('OPENAI_API_KEY', None)
    try:
        result = capture.run_case(out, 'qnx-capture', scenario, 'shadow', qemu)
    finally:
        if key is not None:
            os.environ['OPENAI_API_KEY'] = key
    if not all(result['checks'][k] for k in ('completed', 'policy_test', 'workload_exit')):
        raise ValueError('QNX capture did not complete cleanly; no API request sent. Inspect qnx-capture/result.json.')
    stream = out / 'stream.ndjson'
    with stream.open('w', encoding='utf-8', newline='\n') as f:
        for line in Path(result['log']).read_text(errors='replace').splitlines():
            if not line.lstrip().startswith('{'):
                continue
            v = contract.parse_json(line)
            if type(v) is dict and v.get('type') in ('sample', 'event', 'status'):
                f.write(json.dumps(v, ensure_ascii=True) + '\n')
    write_json(out / 'capture-summary.json', {'stream_sha256': hashlib.sha256(stream.read_bytes()).hexdigest(),
               'scope': 'observed_capture_workload_not_ai_or_solver_outcome',
               'checks': result['checks'], 'services': result['services']})
    return stream


def capture_summary(stream, digest):
    path = stream.parent / 'capture-summary.json'
    if not path.exists():
        return None
    summary = contract.load(path)
    if summary.get('stream_sha256') != digest:
        raise ValueError('Capture summary belongs to a different stream.')
    return summary


def render(out, report):
    e = report.get('evaluation') or {}
    rows = [('Current', e.get('current')), ('Solver', e.get('solver')), ('OpenAI', e.get('ai'))]
    costs = [r['cost'] for _, r in rows if r]
    max_cost = max(costs, default=0)
    table = []
    bars = []
    for name, score in rows:
        if score is None:
            table.append(f'<tr><th>{name}</th><td colspan="4">Not evaluated</td></tr>')
            continue
        width = 100 * score['cost'] / max_cost if max_cost > 0 else 0
        bars.append(f'<div class="barrow"><b>{name}</b><div class="track"><div class="bar" style="width:{width:.6f}%"></div></div><span>{score["cost"]:,.2f}</span></div>')
        table.append(f'<tr><th>{name}</th><td>{score["cost"]:,.2f}</td><td>{score["min_free_bytes"]/contract.MIB:,.2f}</td>'
                     f'<td>{score["deficit_mib_s"][0]:,.2f}</td><td>{score["deficit_mib_s"][1]:,.2f} / {score["deficit_mib_s"][2]:,.2f}</td></tr>')
    verdicts = {'tie': 'Tie: the AI proposal has the same predicted cost as the solver',
                'ai_lower_predicted_cost': 'The AI proposal has the lower predicted cost',
                'solver_lower_predicted_cost': 'The solver has the lower predicted cost',
                'ai_not_requested': 'Solver planned; API call skipped',
                'ai_rejected': 'AI answer rejected: no comparable proposal',
                'evaluation_failed': 'Evaluation failed: no ranking'}
    verdict = e.get('verdict', report['status'])
    text = verdicts.get(verdict, verdict)
    meta = report.get('provenance', {})
    def esc(v): return html.escape(str(v))
    observed = ''
    evidence = meta.get('capture_summary')
    if evidence:
        service_rows = ''.join(f'<tr><th>{esc(s.get("service"))}</th><td>{esc(s.get("requests"))} / {esc(s.get("expected_requests"))}</td>'
                              f'<td>{esc(s.get("service_mean_us"))}</td><td>{esc(s.get("alloc_fails"))}</td><td>{esc(s.get("late"))}</td></tr>'
                              for s in evidence.get('services', []))
        observed = f'''<section class="card"><h2>Observed in the input workload</h2>
<p>These values come from the fixed policy in force when they were collected, not from applying the solver or the AI.</p>
<table><tr><th>Service</th><th>Requests done / total</th><th>Mean CPU per request (µs)</th><th>Allocation failures</th><th>Deadline misses</th></tr>{service_rows}</table>
<p>Mean service time within the 500 µs target: <b>{esc(evidence.get('checks',{}).get('mean_service_under_500us'))}</b></p>
<p class="muted">When a limit stops usage from growing, a memory forecast alone can miss unmet demand; check the failure and latency metrics too.</p></section>'''
    page = f'''<!doctype html><html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>QNX · Solver / OpenAI comparison</title><style>
body{{font:16px system-ui,sans-serif;background:#f0f5fa;color:#16324b;margin:0;padding:32px}}main{{max-width:1040px;margin:auto}}
h1{{font-size:30px}}.card{{background:white;border:1px solid #c8d9e7;border-radius:12px;padding:24px;margin:20px 0}}
.badge{{background:#225d94;color:white;padding:8px 14px;border-radius:6px;display:inline-block}}
.muted{{color:#536b80}}table{{width:100%;border-collapse:collapse}}th,td{{padding:12px 8px;text-align:left;border-bottom:1px solid #e1e9f0}}
.barrow{{display:grid;grid-template-columns:85px 1fr 130px;align-items:center;gap:14px;margin:18px 0}}.track{{height:24px;background:#e4eef7}}.bar{{height:100%;background:#286ba5}}.barrow span{{text-align:right}}
code{{overflow-wrap:anywhere}}@media(max-width:650px){{body{{padding:12px}}.card{{padding:14px}}table{{font-size:12px}}.barrow{{grid-template-columns:60px 1fr 90px;gap:8px}}}}
</style><main><p class="muted">QNX ADAPTIVE MEMORY LAB · SHADOW COMPARISON</p><h1>Measured QNX snapshot → solver / OpenAI comparison</h1>
<span class="badge">No AI or solver proposal applied · predicted scores compared</span>
<section class="card"><h2>{esc(text)}</h2><p>The same snapshot was forecast 30 s ahead with the Studio simulator. <b>Lower scores are better.</b></p>
<p>No A/B run measuring real memory savings and latency was made here. This report is a saved snapshot, not a live graph.</p>
<p class="muted">Source: {esc(meta.get('kind'))} · {esc(meta.get('snapshot_offset_s'))} s into the recording · {esc(report.get('solver_engine'))}</p></section>
<section class="card"><h2>Predicted cost</h2>{''.join(bars)}<p class="muted">All bars share one linear axis from 0 to the highest cost; a zero bar stays empty.</p>
<table><thead><tr><th>Policy</th><th>Cost ↓</th><th>Minimum free RAM (MiB) ↑</th><th>Critical shortfall (MiB·s) ↓</th><th>Normal / background shortfall (MiB·s) ↓</th></tr></thead><tbody>{''.join(table)}</tbody></table>
<p class="muted">Cost adds memory shortfall, demand held back by caps, reserve shortfall and changes. A policy that only adds free RAM does not always score well. A new cap below current usage is rejected so that it is not mistaken for immediate reclaim.</p></section>
{observed}<section class="card"><h2>Checks and run information</h2><p>AI comparison verdict: <code>{esc(verdict)}</code><br>Meaningful predicted improvement: <code>{esc(e.get('meaningful_predicted_improvement'))}</code> (at least 5% and 10 cost units below the solver)<br>
Applied on QNX: <b>false</b><br>API answer time: {esc(report.get('api_elapsed_ms'))} ms · tokens: {esc(report.get('usage'))}</p>
<p>AI explanation: {esc(report.get('explanation', 'none'))}</p><p>Input SHA-256: <code>{esc(meta.get('stream_sha256'))}</code></p>
<p><a href="comparison.json">Comparison JSON</a> · <a href="snapshot.json">Fixed measurement snapshot</a> · <a href="api/report.json">API report (when called)</a></p></section></main></html>'''
    (out / 'comparison.html').write_text(page, encoding='utf-8')
    summary = [f'Status: {report["status"]}', f'Verdict: {verdict}', f'Solver engine: {report.get("solver_engine")}',
               'Same QNX snapshot / Studio simulation; predicted cost, NOT measured memory savings.',
               'Policy applied: false']
    for name, score in rows:
        if score:
            summary.append(f'{name}: cost={score["cost"]:.4f}, min_free={score["min_free_bytes"]/contract.MIB:.2f} MiB')
    (out / 'summary.txt').write_text('\n'.join(summary) + '\n', encoding='utf-8')
    return summary


def compare_snapshot(snapshot, evaluator, out, provenance, key, model, no_api=False, transport=shadow.call_api):
    def same_evaluator():
        expected = provenance.get('evaluator_sha256')
        if expected and hashlib.sha256(evaluator.read_bytes()).hexdigest() != expected:
            raise ValueError('Evaluator changed during comparison; refusing to mix scoring versions.')
    same_evaluator()
    obs, reference = snapshot['observation'], snapshot['solver_plan']
    contract.observation(obs)
    contract.plan(reference, obs)
    write_json(out / 'snapshot.json', snapshot)
    write_json(out / 'observation.json', obs)
    write_json(out / 'solver-plan.json', reference)
    # Score the baseline before any paid API request. A self-comparison is only
    # used to get baseline metrics; never display it as an AI result.
    baseline = bridge(evaluator, {'operation': 'evaluate', 'snapshot': snapshot, 'candidate_plan': reference})
    baseline.update(ai=None, verdict='ai_not_requested', predicted_better_than_solver=None,
                    meaningful_predicted_improvement=None, solver_minus_ai_cost=None, predicted_improvement_pct=None)
    report = {'status': 'solver_ready_ai_not_requested', 'applied': False, 'policy_changed': False,
              'provenance': provenance, 'solver_engine': snapshot['solver_engine'],
              'solver_stats': snapshot['solver_stats'], 'solver_elapsed_ms': snapshot['solver_elapsed_ms'],
              'evaluation': baseline}
    write_json(out / 'comparison.json', report)
    if not no_api:
        report['status'] = 'api_request_pending'
        report['evaluation']['verdict'] = 'ai_pending'
        write_json(out / 'comparison.json', report)
        def comparison_transport(body, secret, timeout):
            body['instructions'] += (' This comparison rejects every new nonzero cap below that process model current usage. '
                                     'Lowering RLIMIT_DATA cannot reclaim already-held memory. '
                                     'The simulator also charges 0.05 per tier unit below its configured maximum. '
                                     'All scores are forecasts, not measured policy outcomes.')
            return transport(body, secret, timeout)
        api = shadow.run(obs, reference, key, model, out / 'api', provenance['kind'], comparison_transport)
        report.update(api_status=api['status'], api_elapsed_ms=api['elapsed_ms'], usage=api.get('usage'),
                      model_requested=api['model_requested'], model_returned=api.get('model_returned'))
        if api['status'] == 'candidate_valid_not_applied':
            answer = contract.load(out / 'api/candidate.json')
            # The strict request/response identity validation has already passed
            # in shadow.run. Evaluate this same immutable snapshot, not newer telemetry.
            try:
                same_evaluator()
                evaluation = bridge(evaluator, {'operation': 'evaluate', 'snapshot': snapshot, 'candidate_plan': answer['plan']})
                report.update(status='compared_not_applied', evaluation=evaluation, explanation=answer['explanation'])
            except (ValueError, OSError, subprocess.SubprocessError) as error:
                reason = str(error).replace(key, '[REDACTED]') if key else str(error)
                report.update(status='evaluation_failed', reason=reason)
                report['evaluation']['verdict'] = 'evaluation_failed'
        else:
            report.update(status='ai_rejected', reason=api.get('reason'))
            report['evaluation']['verdict'] = 'ai_rejected'
    write_json(out / 'comparison.json', report)
    render(out, report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument('--stream', type=Path, help='Recorded QNX stream.ndjson or its session directory')
    source.add_argument('--capture-qnx', action='store_true', help='Fresh diskless QNX/QEMU measurement; requires QNX SDK')
    parser.add_argument('--at-seconds', type=float, default=20.0, help='Snapshot offset from first sample (default: 20)')
    parser.add_argument('--evaluator', type=Path, default=DEFAULT_EVALUATOR)
    parser.add_argument('--qemu', type=Path, default=Path(os.environ.get('ProgramFiles', 'C:/Program Files')) / 'qemu/qemu-system-x86_64.exe')
    parser.add_argument('--no-api', action='store_true', help='Prepare and score solver only; no OpenAI call')
    parser.add_argument('--model', default=os.environ.get('OPENAI_MODEL', shadow.DEFAULT_MODEL))
    args = parser.parse_args()
    out = ROOT / 'measurements/qnx-shadow' / (time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    print(f'Results: {out}', flush=True)
    try:
        if not args.evaluator.is_file():
            raise ValueError('Build scripts/advisor/build-shadow-evaluator.ps1 first.')
        stream = capture_qnx(out, args.qemu) if args.capture_qnx else args.stream
        stream, records, stream_hash = read_stream(stream)
        evaluator_hash = hashlib.sha256(args.evaluator.read_bytes()).hexdigest()
        print('Fitting measured QNX processes and solving with the Studio MILP...', flush=True)
        snapshot = bridge(args.evaluator, {'operation': 'prepare', 'records': records, 'at_seconds': args.at_seconds, 'reserve_mib': 128})
        provenance = {'kind': 'qnx_capture_snapshot' if args.capture_qnx else 'recorded_qnx_stream',
                      'source_path': str(stream.resolve()), 'stream_sha256': stream_hash,
                      'evaluator_sha256': evaluator_hash,
                      'prepared_at_utc': datetime.now(timezone.utc).isoformat(), 'snapshot_offset_s': snapshot['snapshot_offset_s'],
                      'sample_count': len(snapshot['samples']), 'guest_t_ns': snapshot['observation']['t_ns'],
                      'live_control': False, 'source_authenticated': False,
                      'capture_summary': capture_summary(stream, stream_hash)}
        write_json(out / 'provenance.json', provenance)
        if not args.no_api:
            print('One OpenAI request using measured process models; no policy will be applied.', flush=True)
        report = compare_snapshot(snapshot, args.evaluator, out, provenance, os.environ.get('OPENAI_API_KEY', '').strip(), args.model, args.no_api)
        for line in (out / 'summary.txt').read_text().splitlines():
            print(line)
        print(f'Open: {out / "comparison.html"}', flush=True)
        return 0 if report['status'] in ('compared_not_applied', 'solver_ready_ai_not_requested') else 2
    except (ValueError, OSError, KeyError, subprocess.SubprocessError) as error:
        # No raw HTTP exception is emitted; shadow.call_api sanitizes that boundary.
        reason = str(error)
        key = os.environ.get('OPENAI_API_KEY')
        if key:
            reason = reason.replace(key, '[REDACTED]')
        write_json(out / 'failure.json', {'status': 'failed', 'reason': reason, 'applied': False})
        print(f'FAILED: {reason}', flush=True)
        return 2


if __name__ == '__main__':
    raise SystemExit(main())
