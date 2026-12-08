"""Measured, paired policy comparisons. Forecast scores are never RAM savings."""
import html
import math
import re
import statistics

MIB = 1048576
MODES = ('rules', 'solver', 'hybrid')
LABELS = {'rules': '기본 규칙', 'solver': 'Solver', 'hybrid': 'Solver + OpenAI'}
METRICS = {'guest_used_mean_mib': 'QNX 사용 RAM 평균 (MiB)',
           'private_mean_mib': 'Workload private RAM 평균 (MiB)',
           'private_peak_mib': 'Workload private RAM 관측 최대 (MiB)',
           'payload_peak_mib': '캐시 payload 최대 (MiB)',
           'latency_p99_us': '요청 서비스 시간 p99 (µs)',
           'throughput_rps': '처리량 — 요청 간 대기 포함 (req/s)'}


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
            text = '대기 중' if value is None else f'{value:.3f} (범위 {s["min"]:.3f}–{s["max"]:.3f})'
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
    verdicts = {'incomplete_evidence':'비교 중이거나 유효한 측정이 부족합니다.',
                'solver_only_no_ai_comparison':'API 없이 기본 규칙과 solver를 비교했습니다.',
                'ai_not_applied_no_ai_savings_demonstrated':'AI 제안이 실제 적용되지 않았습니다. AI 메모리 절감 효과가 입증되지 않았습니다.',
                'no_consistent_ai_benefit_demonstrated':'설정한 기준을 모든 반복에서 만족하는 AI 이점을 확인하지 못했습니다.',
                'descriptive_screen_passed_more_validation_needed':'반복 측정 기준을 통과했습니다. 더 많은 부하·장시간 검증이 필요합니다.'}
    refresh = '<meta http-equiv="refresh" content="2">' if experiment['status']=='running' else ''
    active = experiment.get('active_job')
    live = f'<p>현재 실험: <a href="{e(live_url or active + "/control/status.html")}">{e(active)} 실시간 RAM / 정책 화면</a></p>' if active else ''
    limits = experiment['thresholds']
    return f'''<!doctype html><html lang="ko"><meta charset="utf-8">{refresh}<title>QNX policy benchmark</title>
<style>body{{font:16px system-ui;background:#f3f7fc;color:#16324e;margin:28px}}main{{max-width:1250px;margin:auto}}
section,header{{background:white;border:1px solid #cbd9e9;border-radius:12px;padding:20px;margin:14px 0}}
h1{{margin:0}}h2{{font-size:18px}}.grid{{display:grid;grid-template-columns:repeat(auto-fit,minmax(420px,1fr));gap:16px}}
.track{{height:18px;background:#e4ecf5;border-radius:4px;margin:5px 0 16px}}.bar{{height:100%;background:#91a4b7}}
.solver{{background:#247db9}}.hybrid{{background:#08a7aa}}table{{border-collapse:collapse;width:100%;font-size:14px}}
td,th{{padding:9px;border-bottom:1px solid #dce5ee;text-align:left}}.scroll{{overflow:auto}}p{{line-height:1.7}}</style>
<main><header><h1>Step 15 · QNX 실제 정책 비교</h1><p>{e(verdicts[report['verdict']])}</p>
<p>상태: {e(experiment['status'])} · 유효한 동일 조건 묶음: {report['complete_pairs']} / {report['expected_pairs']}
· AI 실제 적용: {report['ai_confirmed']}회 · API 요청: {report['api']['requests']}회
· 확인된 토큰: {report['api']['total_tokens']} · 사용량 미확인 요청: {report['api']['usage_unknown_requests']}회</p>{live}
<p>금액: 미산정 (실제 토큰 기록, 요금 가정 없음). 실행 중에는 2초마다 새로 고침합니다.</p></header>
<div class="grid">{''.join(charts)}</div><section class="scroll"><h2>실험별 완료·제어·API 기록</h2>
<table><tr><th>실험</th><th>상태</th><th>완료 요청</th><th>AI 적용</th><th>복구</th><th>API</th><th>토큰 / 미확인 호출</th><th>API 응답 ms</th><th>제외 이유</th></tr>{''.join(rows)}</table></section>
<section class="scroll"><h2>동일 입력 묶음별 변화율</h2><p>(비교 방식 − 기준 방식) / 기준 방식. 메모리·시간은 음수, 처리량은 양수가 좋습니다.</p>
<table><tr><th>묶음</th><th>비교 / 기준</th>{''.join(f'<th>{v}</th>' for v in METRICS.values())}</tr>{''.join(delta_rows)}</table></section>
<section><h2>측정 범위와 판정 기준</h2><p>모든 방식은 동일한 memgov 규칙과 캐시로 시작합니다. 기본 규칙은 host solver/API를 사용하지 않습니다.
각 실행은 새 512 MiB QNX VM에서 시작하며, 초기 관측 시간과 캐시 채우기도 전체 실행 측정에 포함합니다.
완료 요청 수·입력 해시·결과 checksum이 같고 제어 복구가 없는 묶음만 막대에 포함합니다. 실패·복구 실행은 위 표에 남습니다.</p>
<p>RAM은 workload가 존재하는 샘플 구간의 시간 가중 평균입니다. boot·종료 후 샘플은 제외합니다.
Workload private RAM, 캐시 payload, QNX 전체 RAM은 서로 다른 지표입니다. RAM 최대값은 샘플에서 관측한 값입니다.
p99 막대는 각 실행 p99의 평균이며 전체 요청을 합쳐 계산한 p99가 아닙니다. 서비스 시간은 wall time이고 요청 간 대기는 제외합니다.</p>
<p>사전 판정 기준: 3묶음 이상에서 AI 실제 적용, 15초 안전 시험 완료 및 15초 이상 관측, 복구 없음,
solver 대비 private RAM {limits['memory_reduction_percent']}% 이상 감소,
p99 악화 {limits['p99_regression_percent']}% 이내, 처리량 감소 {limits['throughput_regression_percent']}% 이내.
통계적 우월성 판정이 아닙니다. QEMU와 host 부하가 시간 측정에 영향을 줍니다.</p>
<p>이 단일 캐시 실험은 Step 9의 map/media 평균 서비스 시간 500 µs 목표와 다른 실험입니다.
장시간·메모리 압박·여러 애플리케이션 검증과 해당 성능 목표는 남아 있습니다.</p></section></main></html>'''
