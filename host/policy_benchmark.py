"""Measured, paired policy comparisons. Forecast scores are never RAM savings."""
import html
import math
import re
import statistics

MIB = 1048576
MODES = ('rules', 'solver', 'hybrid')
LABELS = {'rules': 'Rules', 'solver': 'Solver', 'hybrid': 'Solver + OpenAI'}
METRICS = {'guest_used_mean_mib': 'Mean QNX RAM in use (MiB)',
           'private_mean_mib': 'Mean workload private RAM (MiB)',
           'private_peak_mib': 'Peak observed workload private RAM (MiB)',
           'payload_peak_mib': 'Peak cache payload (MiB)',
           'latency_p99_us': 'Request service time p99 (µs)',
           'throughput_rps': 'Throughput, including waits between requests (req/s)'}


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def plan(repeats, seed=42, modes=MODES):
    require(1 <= repeats <= 10 and 0 <= seed <= 2**32-repeats, 'Invalid repeats/seed')
    require(tuple(modes) in (MODES, MODES[:2]), 'Invalid policy modes')
    return [{'id': f'pair-{r+1:02d}-{mode}', 'pair': r+1, 'seed': seed+r, 'mode': mode}
            for r in range(repeats) for mode in modes[r % len(modes):]+modes[:r % len(modes)]]


def fields(line):
    return dict(re.findall(r'([a-z_][a-z0-9_]*)=([^\s]+)', line))


def workload_summary(log, expected):
    lines = log.splitlines()
    def one(prefix):
        found = [fields(s) for s in lines if s.startswith(prefix)]
        require(len(found) == 1, 'Missing/duplicate workload record: '+prefix)
        return found[0]
    summary = {}
    for prefix in ('mode=', 'sequence_hash=', 'elapsed_seconds=', 'run_id=', 'latency_p99_us=',
                   'pool_hits=', 'cache_hits='):
        summary.update(one(prefix))
    final = one('@@CACHE state=complete ')
    connection = one('memgov_cache updates=')
    require(summary['mode'] == 'cache' and summary['status'] == 'complete', 'Incomplete workload')
    for key in ('seed', 'requests', 'keys', 'bytes', 'interval_ms'):
        require(int(summary[key]) == expected[key], 'Workload option differs: '+key)
    require(summary['pattern'] == expected['pattern'], 'Workload pattern differs')
    require(int(summary['completed']) == expected['requests'] == int(final['completed']), 'Incomplete requests')
    require(int(final['requested']) == expected['cache_bytes'], 'Cache configuration differs')
    require(final['sequence'] == summary['sequence_hash'] and final['checksum'] == summary['result_checksum'],
            'Final workload signatures disagree')
    require(re.fullmatch('[0-9a-f]{16}', summary['sequence_hash']) is not None, 'Invalid sequence hash')
    denied = int(summary['allocation_failures'])
    recovery = {}
    if 'recovered_allocations' in summary or 'request_failures' in summary:
        require('recovered_allocations' in summary and 'request_failures' in summary,
                'Incomplete allocation recovery accounting')
        recovered = int(summary['recovered_allocations'])
        failed_requests = int(summary['request_failures'])
        require(denied == recovered >= 0 and failed_requests == 0,
                'Unrecovered allocation or failed request')
        recovery = {'recovered_allocations': recovered, 'request_failures': failed_requests}
    else:
        # Old logs cannot prove recovery. Preserve their strict acceptance and
        # exact metric schema so previously archived campaigns remain replayable.
        require(denied == 0, 'Allocation failure without recovery accounting')
    require(int(summary['post_cleanup_owned_bytes']) == 0, 'Incomplete cleanup')
    if not (connection['connected'] == '1' and connection['disconnects'] == '0' and final['connected'] == '1'):
        failures = [fields(s) for s in lines if s.startswith('memgov_cache failure_stage=')]
        detail = f'; stage={failures[0]["failure_stage"]}, error={failures[0]["error"]}' if failures else '; failure stage not recorded'
        raise ValueError('Workload disconnected from memgov'+detail)
    numbers = {k: float(summary[k]) for k in ('elapsed_seconds', 'latency_p99_us', 'throughput_rps')}
    require(all(math.isfinite(v) and v > 0 for v in numbers.values()), 'Missing/invalid measured timing')
    return {**numbers, 'completed': int(summary['completed']), 'sequence_hash': summary['sequence_hash'],
            'result_checksum': summary['result_checksum'], 'allocation_failures': denied, **recovery,
            'payload_peak_mib': int(final['peak'])/MIB, 'cache_capacity_bytes': int(final['capacity']),
            'cache_hit_ratio': int(summary['cache_hits'])/expected['requests'],
            'reclaimed_bytes': int(connection['released_bytes'])}


def memory_metrics(records, elapsed):
    samples = [r for r in records if r.get('type') == 'sample']
    rows, identity = [], None
    previous = None
    for s in samples:
        t = s['t_ns']/1e9
        require(previous is None or t > previous, 'Non-increasing telemetry time')
        previous = t
        ps = [p for p in s['procs'] if p['name'] == 'memory_workload']
        if not ps:
            continue
        require(len(ps) == 1 and s['dry_run'] is False, 'Ambiguous or unenforced workload')
        p = ps[0]
        ident = (s['governor_start_ns'], p['pid'], p['start_ns'])
        require(all(ident) and (identity is None or ident == identity), 'Process/governor identity changed')
        identity = ident
        require(0 <= s['free'] <= s['total'] and p['private'] >= 0, 'Invalid measured memory')
        rows.append((t, (s['total']-s['free'])/MIB, p['private']/MIB, s['free']/MIB,
                     s.get('control', {}).get('mode', 'rules')))
    require(len(rows) >= 6, 'Too few workload memory samples')
    duration = rows[-1][0]-rows[0][0]
    require(.8 <= duration/elapsed <= 1.05, 'Insufficient workload memory time coverage')
    gaps = [b[0]-a[0] for a, b in zip(rows, rows[1:])]
    require(max(gaps) <= 2, 'Telemetry gap during workload')
    def weighted(column):
        return sum((a[column]+b[column])/2*dt for a, b, dt in zip(rows, rows[1:], gaps))/duration
    exposure = {mode: sum(dt for a, dt in zip(rows, gaps) if a[4] == mode) for mode in ('rules','solver','advisor')}
    return {'guest_used_mean_mib': weighted(1), 'guest_used_peak_mib': max(r[1] for r in rows),
            'private_mean_mib': weighted(2), 'private_peak_mib': max(r[2] for r in rows),
            'min_free_mib': min(r[3] for r in rows), 'memory_samples': len(rows),
            'memory_coverage_fraction': duration/elapsed, 'observed_seconds': duration,
            'policy_exposure_seconds': exposure}


def usage_summary(reports, requests):
    require(len(reports) <= requests, 'More API reports than requests')
    known = [r for r in reports if isinstance(r.get('usage'), dict) and
             all(type(r['usage'].get(k)) is int and r['usage'][k] >= 0
                 for k in ('input_tokens','output_tokens','total_tokens'))]
    return {'requests': requests, 'reported_requests': len(reports), 'usage_known_requests': len(known),
            'usage_unknown_requests': requests-len(known),
            **{k: sum(r['usage'][k] for r in known) for k in ('input_tokens','output_tokens','total_tokens')},
            'response_ms': [r['elapsed_ms'] for r in reports if isinstance(r.get('elapsed_ms'), (int,float))],
            'usd': None, 'cost_note': 'Recorded tokens only; unknown usage is not zero. No price assumed.'}


def describe(values):
    values = [v for v in values if v is not None]
    return {'n': len(values), 'mean': statistics.mean(values) if values else None,
            'min': min(values) if values else None, 'max': max(values) if values else None}


def aggregate(experiment):
    modes = tuple(experiment['modes'])
    jobs = experiment['jobs']
    cells = {}
    for job in jobs:
        cell = cells.setdefault(job['pair'], {})
        require(job['mode'] not in cell, 'Duplicate policy in pair')
        cell[job['mode']] = job
    included, excluded = [], []
    for index, cell in sorted(cells.items()):
        reason = None
        if set(cell) != set(modes) or any(j.get('status') != 'complete' for j in cell.values()):
            reason = 'missing_or_failed_run'
        elif any(j.get('stats',{}).get('rollbacks',0) for j in cell.values()):
            # Work can finish after reverting to rules. Do not label that run
            # as an uninterrupted solver/AI policy comparison.
            reason = 'control_recovery_during_run'
        else:
            first = cell[modes[0]]
            if any(j['config'] != first['config'] or j['inputs_sha256'] != first['inputs_sha256'] for j in cell.values()):
                reason = 'different_inputs'
            elif any(any(j['metrics'][k] != first['metrics'][k] for k in ('completed','sequence_hash','result_checksum'))
                     for j in cell.values()):
                reason = 'different_completed_work'
        if reason:
            excluded.append({'pair': index, 'reason': reason})
        else:
            included.append(cell)
    groups = []
    for mode in modes:
        groups.append({'mode': mode, 'metrics': {m: describe([c[mode]['metrics'][m] for c in included]) for m in METRICS}})
    pairs = []
    for cell in included:
        for mode, base in [('solver','rules'), ('hybrid','rules'), ('hybrid','solver')]:
            if mode not in modes or base not in modes:
                continue
            delta = {m: (100*(cell[mode]['metrics'][m]-cell[base]['metrics'][m])/cell[base]['metrics'][m]
                         if cell[base]['metrics'][m] else None) for m in METRICS}
            pairs.append({'pair': cell[mode]['pair'], 'candidate': mode, 'reference': base, 'change_percent': delta})
    requests = sum(j.get('api',{}).get('requests',0) for j in jobs)
    api = {k: sum(j.get('api',{}).get(k,0) for j in jobs) for k in
           ('usage_known_requests','usage_unknown_requests','input_tokens','output_tokens','total_tokens')}
    api['response_ms'] = describe([t for j in jobs for t in j.get('api',{}).get('response_ms',[])])
    applied = sum(j.get('stats',{}).get('ai_confirmed',0) for j in jobs)
    # Applied proposals and lower memory alone do not establish useful optimization.
    # This conservative descriptive screen requires all matched pairs to meet the
    # predeclared memory/performance thresholds; it is not a significance test.
    hybrid_pairs = [p for p in pairs if p['candidate']=='hybrid' and p['reference']=='solver']
    limits = experiment['thresholds']
    screen = bool(len(included) == experiment['repeats'] and len(included) >= 3 and hybrid_pairs)
    screen = screen and all(run['metrics'].get('allocation_failures', 0) == 0
                            for cell in included for run in cell.values())
    screen = screen and all(c['hybrid'].get('stats',{}).get('ai_confirmed',0) > 0
                            and c['hybrid'].get('stats',{}).get('ai_trials_completed',0) > 0
                            and c['hybrid']['metrics']['policy_exposure_seconds']['advisor'] >= 15
                            and c['hybrid'].get('stats',{}).get('rollbacks',0) == 0 for c in included)
    screen = screen and all(p['change_percent']['private_mean_mib'] is not None and
                            p['change_percent']['private_mean_mib'] <= -limits['memory_reduction_percent'] and
                            p['change_percent']['latency_p99_us'] <= limits['p99_regression_percent'] and
                            p['change_percent']['throughput_rps'] >= -limits['throughput_regression_percent'] for p in hybrid_pairs)
    if 'hybrid' not in modes:
        verdict = 'solver_only_no_ai_comparison'
    elif len(included) != experiment['repeats'] or api['usage_unknown_requests']:
        verdict = 'incomplete_evidence'
    elif applied == 0:
        verdict = 'ai_not_applied_no_ai_savings_demonstrated'
    else:
        verdict = 'descriptive_screen_passed_more_validation_needed' if screen else 'no_consistent_ai_benefit_demonstrated'
    return {'status': experiment['status'], 'expected_pairs': experiment['repeats'], 'complete_pairs': len(included),
            'excluded_pairs': excluded, 'groups': groups, 'paired_changes': pairs, 'verdict': verdict,
            'ai_confirmed': applied, 'descriptive_screen_passed': bool(screen), 'statistical_superiority_claimed': False,
            'api': {**api, 'requests': requests, 'usd': None}, 'jobs': jobs}


def render(report, experiment, live_url=None):
    e = html.escape
    charts = []
    for metric, title in METRICS.items():
        maximum = max((g['metrics'][metric]['max'] or 0 for g in report['groups']), default=0) or 1
        bars = []
        for g in report['groups']:
            s = g['metrics'][metric]
            value = s['mean']
            text = 'pending' if value is None else f'{value:.3f} (range {s["min"]:.3f}–{s["max"]:.3f})'
            bars.append(f'<div>{LABELS[g["mode"]]} · {text}</div><div class="track"><div class="bar {g["mode"]}" '
                        f'style="width:{0 if value is None else 100*value/maximum:.3f}%"></div></div>')
        charts.append(f'<section><h2>{title}</h2>{"".join(bars)}</section>')
    rows = []
    for j in report['jobs']:
        stats, api = j.get('stats',{}), j.get('api',{})
        m = j.get('metrics',{})
        times = api.get('response_ms',[])
        elapsed = f'{statistics.mean(times):.0f}' if times else '—'
        rows.append(f'<tr><td>{e(j["id"])}</td><td>{e(j["status"])}</td>'
                    f'<td>{m.get("completed","—")}</td><td>{stats.get("ai_confirmed",0)}</td>'
                    f'<td>{stats.get("rollbacks",0)}</td><td>{api.get("requests",0)}</td>'
                    f'<td>{api.get("total_tokens",0)} / {api.get("usage_unknown_requests",0)}</td><td>{elapsed}</td>'
                    f'<td>{e(j.get("failure") or ("control_recovery_during_run" if stats.get("rollbacks") else ""))}</td></tr>')
    delta_rows = []
    for p in report['paired_changes']:
        nums = ''.join(f'<td>{v:+.2f}%</td>' if v is not None else '<td>—</td>' for v in p['change_percent'].values())
        delta_rows.append(f'<tr><td>{p["pair"]}</td><td>{LABELS[p["candidate"]]} / {LABELS[p["reference"]]}</td>{nums}</tr>')
    verdicts = {'incomplete_evidence':'Comparison running, or not enough valid measurements.',
                'solver_only_no_ai_comparison':'Rules and solver compared without the API.',
                'ai_not_applied_no_ai_savings_demonstrated':'No AI proposal was applied. No AI memory saving was demonstrated.',
                'no_consistent_ai_benefit_demonstrated':'No AI benefit met the preset criteria in every round.',
                'descriptive_screen_passed_more_validation_needed':'The repeated-measurement screen passed. More load and longer runs are needed.'}
    refresh = '<meta http-equiv="refresh" content="2">' if experiment['status']=='running' else ''
    active = experiment.get('active_job')
    live = f'<p>Current experiment: <a href="{e(live_url or active + "/control/status.html")}">{e(active)} live RAM / policy view</a></p>' if active else ''
    limits = experiment['thresholds']
    return f'''<!doctype html><html lang="ko"><meta charset="utf-8">{refresh}<title>QNX policy benchmark</title>
<style>body{{font:16px system-ui;background:#f3f7fc;color:#16324e;margin:28px}}main{{max-width:1250px;margin:auto}}
section,header{{background:white;border:1px solid #cbd9e9;border-radius:12px;padding:20px;margin:14px 0}}
h1{{margin:0}}h2{{font-size:18px}}.grid{{display:grid;grid-template-columns:repeat(auto-fit,minmax(420px,1fr));gap:16px}}
.track{{height:18px;background:#e4ecf5;border-radius:4px;margin:5px 0 16px}}.bar{{height:100%;background:#91a4b7}}
.solver{{background:#247db9}}.hybrid{{background:#08a7aa}}table{{border-collapse:collapse;width:100%;font-size:14px}}
td,th{{padding:9px;border-bottom:1px solid #dce5ee;text-align:left}}.scroll{{overflow:auto}}p{{line-height:1.7}}</style>
<main><header><h1>Step 15 · QNX policy comparison</h1><p>{e(verdicts[report['verdict']])}</p>
<p>Status: {e(experiment['status'])} · Valid matched groups: {report['complete_pairs']} / {report['expected_pairs']}
· AI policies applied: {report['ai_confirmed']} · API requests: {report['api']['requests']}
· confirmed tokens: {report['api']['total_tokens']} · requests with unknown usage: {report['api']['usage_unknown_requests']}</p>{live}
<p>Cost: not estimated (tokens are recorded; no price is assumed). Refreshes every 2 s while running.</p></header>
<div class="grid">{''.join(charts)}</div><section class="scroll"><h2>Completion, control and API record per run</h2>
<table><tr><th>Run</th><th>Status</th><th>Requests done</th><th>AI applied</th><th>Rollbacks</th><th>API</th><th>Tokens / unknown calls</th><th>API answer ms</th><th>Excluded because</th></tr>{''.join(rows)}</table></section>
<section class="scroll"><h2>Change per matched group</h2><p>(compared - reference) / reference. Negative is better for memory and time, positive for throughput.</p>
<table><tr><th>Group</th><th>Compared / reference</th>{''.join(f'<th>{v}</th>' for v in METRICS.values())}</tr>{''.join(delta_rows)}</table></section>
<section><h2>Scope and criteria</h2><p>Every mode starts with the same memgov rules and cache. The rules mode uses neither the host solver nor the API.
Each run starts in a new 512 MiB QNX VM; the initial observation and the cache fill are part of the whole-run measurement.
Only groups with the same completed requests, input hash and result checksum and no control rollback are in the bars. Failed and rolled-back runs stay in the table above.</p>
<p>RAM is the time-weighted mean over the samples where the workload exists; samples during boot and after exit are excluded.
Workload private RAM, cache payload and total QNX RAM are different metrics. RAM peaks are the highest sampled values.
The p99 bars are the mean of the per-run p99 values, not a p99 over all requests pooled. Service time is wall time and excludes waits between requests.</p>
<p>Preset criteria: AI applied in at least 3 groups, a completed 15 s safety trial and at least 15 s observed, no rollback,
private RAM at least {limits['memory_reduction_percent']}% lower than with the solver,
p99 at most {limits['p99_regression_percent']}% worse, throughput at most {limits['throughput_regression_percent']}% lower.
This is not a test of statistical superiority. QEMU and host load affect the timings.</p>
<p>This single-cache experiment is separate from the 500 µs mean service-time target for map/media in Step 9.
Long-run, memory-pressure and multi-application validation, and that performance target, remain open.</p></section></main></html>'''
