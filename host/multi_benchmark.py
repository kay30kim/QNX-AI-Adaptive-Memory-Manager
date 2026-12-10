"""Predeclared matched multi-app comparisons; failed and unapplied trials stay visible."""
import html
import statistics

from multi_advisor import APPS, members
from policy_benchmark import MIB, MODES, LABELS, require, describe

THRESHOLDS = {'memory_reduction_percent':5, 'p99_regression_percent':5, 'throughput_regression_percent':5}
PROFILES = ('steady', 'burst', 'pressure')


def workload(profile, seed, seconds):
    require(profile in (*PROFILES,'soak'), 'Unknown profile')
    # Whole cycles preserve the burst schedule and identical work across policies.
    requests = seconds*50 if profile != 'burst' else int(seconds/3.24)*100
    require(requests >= 1500, 'Workload too short')
    cfg = {n:{'pattern':'burst' if profile=='burst' else 'steady', 'seed':seed+i,
              'requests':requests, 'keys':blocks, 'bytes':65536, 'interval_ms':20,
              'pool_blocks':blocks, 'cache_bytes':blocks*65536, 'health_window':100}
           for i,(n,blocks) in enumerate(zip(APPS,(32,128,192)))}
    duration = requests*.0324 if profile=='burst' else requests*.02
    pressure = None
    if profile=='pressure':
        pressure = {'pattern':'step', 'base_mib':0, 'peak_mib':345, 'start_s':20,
                    'hold_s':20, 'seconds':int(duration), 'chunk_mib':1, 'cooperative':0}
    return {'apps':cfg, 'pressure':pressure, 'duration_s':duration, 'control_seconds':duration-12}


def plan(profiles=PROFILES, repeats=3, seconds=60, soak_seconds=600, seed=42, modes=MODES):
    require(1<=repeats<=10 and 0<=seed<=2**32-20, 'Invalid repeat/seed')
    require(len(set(profiles))==len(profiles) and set(profiles)<=set(PROFILES), 'Invalid profiles')
    jobs=[]
    for profile in profiles:
        for r in range(repeats):
            cfg=workload(profile,seed+r,seconds)
            order=list(modes[r%len(modes):])+list(modes[:r%len(modes)])
            for mode in order:
                jobs.append({'id':f'{profile}-{r+1:02d}-{mode}', 'profile':profile, 'pair':r+1,
                             'mode':mode,'config':cfg,'status':'pending'})
    if soak_seconds:
        require(60<=soak_seconds<=3600,'Invalid soak duration')
        for mode in modes:
            jobs.append({'id':f'soak-01-{mode}','profile':'soak','pair':1,'mode':mode,
                         'config':workload('soak',seed,soak_seconds),'status':'pending'})
    return jobs


def memory_metrics(records, elapsed):
    rows=[]
    identity=None
    for s in records:
        if s.get('type')!='sample': continue
        ps=members(s)
        if not ps: continue  # Only the shared interval with all three applications alive.
        ident=(s.get('governor_start_ns'),tuple((p['pid'],p['start_ns']) for p in ps.values()))
        require(ident[0] and (identity is None or identity==ident), 'Process/governor identity changed')
        identity=ident
        require(s['dry_run'] is False and 0<=s['free']<=s['total'], 'Invalid memory sample')
        rows.append({'t':s['t_ns']/1e9,'guest':(s['total']-s['free'])/MIB, 'free':s['free']/MIB,
                     'free_pct':100*s['free']/s['total'], 'apps':{n:p['private']/MIB for n,p in ps.items()},
                     'mode':s.get('control',{}).get('mode','rules'),'level':s['level'],
                     'governor':s.get('memgov',{}).get('private',0)/MIB,
                     'pressure':sum(p['private'] for p in s['procs'] if p['name']=='pressure-load')/MIB})
    require(len(rows)>=6,'Too few shared memory samples')
    dt=[b['t']-a['t'] for a,b in zip(rows,rows[1:])]
    require(all(0<d<=2 for d in dt),'Memory sampling gap')
    duration=rows[-1]['t']-rows[0]['t']
    require(.85<=duration/elapsed<=1.05,'Insufficient memory time coverage')
    def mean(get):
        return sum((get(a)+get(b))/2*d for a,b,d in zip(rows,rows[1:],dt))/duration
    app_mean={n:mean(lambda r:r['apps'][n]) for n in APPS}
    exposure={m:sum(d for r,d in zip(rows,dt) if r['mode']==m) for m in ('rules','solver','advisor')}
    return {'guest_used_mean_mib':mean(lambda r:r['guest']), 'guest_used_peak_mib':max(r['guest'] for r in rows),
            'private_mean_mib':sum(app_mean.values()),'app_private_mean_mib':app_mean,
            'private_peak_mib':max(sum(r['apps'].values()) for r in rows),
            'min_free_mib':min(r['free'] for r in rows),'min_free_percent':min(r['free_pct'] for r in rows),
            'pressure_private_peak_mib':max(r['pressure'] for r in rows),
            'low_or_critical_seconds':sum(d for r,d in zip(rows,dt) if r['level']!='ok'),
            'governor_mean_mib':mean(lambda r:r['governor']),
            'observed_seconds':duration, 'memory_coverage_fraction':duration/elapsed,
            'memory_samples':len(rows), 'policy_exposure_seconds':exposure}


def compatible(cell,modes):
    if set(cell)!=set(modes) or any(j['status']!='complete' for j in cell.values()):
        return 'missing_or_failed_run'
    first=cell[modes[0]]
    if any(j['config']!=first['config'] or j['inputs_sha256']!=first['inputs_sha256'] for j in cell.values()):
        return 'different_inputs'
    for j in cell.values():
        if j['stats']['rollbacks']: return 'control_recovery'
        for app in APPS:
            for key in ('completed','sequence_hash','result_checksum'):
                if j['metrics']['apps'][app][key]!=first['metrics']['apps'][app][key]:
                    return 'different_completed_work'
    return None


def change(value, reference):
    return 100*(value-reference)/reference if reference else None


def aggregate(experiment):
    modes=tuple(experiment['modes'])
    cells={}
    for j in experiment['jobs']:
        cell=cells.setdefault((j['profile'],j['pair']),{})
        require(j['mode'] not in cell,'Duplicate policy in group')
        cell[j['mode']]=j
    included,excluded,comparisons=[],[],[]
    for (profile,pair),cell in cells.items():
        reason=compatible(cell,modes)
        if reason:
            excluded.append({'profile':profile,'pair':pair,'reason':reason})
            continue
        included.append(cell)
        for mode,base in (('solver','rules'),('hybrid','rules'),('hybrid','solver')):
            if mode not in cell or base not in cell: continue
            a,b=cell[mode]['metrics'],cell[base]['metrics']
            comparisons.append({'profile':profile,'pair':pair,'candidate':mode,'reference':base,
                'memory_change_percent':change(a['private_mean_mib'],b['private_mean_mib']),
                'guest_memory_change_percent':change(a['guest_used_mean_mib'],b['guest_used_mean_mib']),
                'apps':{n:{'p99_change_percent':change(a['apps'][n]['latency_p99_us'],b['apps'][n]['latency_p99_us']),
                           'throughput_change_percent':change(a['apps'][n]['throughput_rps'],b['apps'][n]['throughput_rps'])} for n in APPS}})
    groups=[]
    profiles=list(dict.fromkeys(j['profile'] for j in experiment['jobs']))
    for profile in profiles:
        group={'profile':profile,'expected_pairs':sum(p==profile for p,_ in cells),
               'included_pairs':sum(next(iter(c.values()))['profile']==profile for c in included),'modes':[]}
        for mode in modes:
            jobs=[c[mode] for c in included if c[mode]['profile']==profile]
            group['modes'].append({'mode':mode, 'memory':describe([j['metrics']['private_mean_mib'] for j in jobs]),
                'guest_memory':describe([j['metrics']['guest_used_mean_mib'] for j in jobs]),
                'min_free':describe([j['metrics']['min_free_mib'] for j in jobs]),
                'apps':{n:{'p99':describe([j['metrics']['apps'][n]['latency_p99_us'] for j in jobs]),
                           'throughput':describe([j['metrics']['apps'][n]['throughput_rps'] for j in jobs])} for n in APPS}})
        groups.append(group)
    jobs=experiment['jobs']
    api={k:sum(j.get('api',{}).get(k,0) for j in jobs) for k in ('requests','usage_unknown_requests','input_tokens','output_tokens','total_tokens')}
    api['response_ms']=describe([v for j in jobs for v in j.get('api',{}).get('response_ms',[])])
    applied=sum(j.get('stats',{}).get('ai_confirmed',0) for j in jobs)
    limits=experiment['thresholds']
    screen=bool(included) and not excluded and 'hybrid' in modes and not api['usage_unknown_requests']
    for cell in included:
        # Work may complete by recycling cache blocks after denied growth, but
        # the original AI-effectiveness screen still requires zero raw denials.
        screen &= all(app.get('allocation_failures', 0) == 0
                      for run in cell.values() for app in run['metrics']['apps'].values())
        j=cell.get('hybrid',{})
        screen &= j.get('stats',{}).get('ai_confirmed',0)>0 and j.get('stats',{}).get('ai_trials_completed',0)>0
        screen &= j.get('metrics',{}).get('policy_exposure_seconds',{}).get('advisor',0)>=15
    for comp in comparisons:
        if (comp['candidate'],comp['reference'])!=('hybrid','solver'): continue
        screen &= comp['memory_change_percent'] is not None and comp['memory_change_percent']<=-limits['memory_reduction_percent']
        for v in comp['apps'].values():
            screen &= v['p99_change_percent'] is not None and v['p99_change_percent']<=limits['p99_regression_percent']
            screen &= v['throughput_change_percent'] is not None and v['throughput_change_percent']>=-limits['throughput_regression_percent']
    repeated=[g for g in groups if g['profile']!='soak']
    enough=bool(repeated) and all(g['included_pairs']>=3 for g in repeated)
    screen &= enough
    verdict=('no_api_comparison' if 'hybrid' not in modes else 'incomplete_evidence' if excluded or api['usage_unknown_requests']
             else 'ai_not_applied' if not applied else 'descriptive_screen_passed' if screen else 'no_consistent_ai_benefit')
    return {'status':experiment['status'], 'complete_jobs':sum(j['status']=='complete' for j in jobs),
            'expected_jobs':len(jobs),'included_pairs':len(included),'expected_pairs':len(cells),
            'excluded_pairs':excluded,'groups':groups,'comparisons':comparisons,'api':api,
            'ai_confirmed':applied,'verdict':verdict,'descriptive_screen_passed':bool(screen),
            'statistical_superiority_claimed':False,'jobs':jobs}


def render(report,experiment):
    esc=lambda v:html.escape(str(v))
    number=lambda v:'—' if v is None else f'{v:.3f}'
    verdicts={'no_api_comparison':'Checking rules and solver without the API.',
              'incomplete_evidence':'Running, or some comparisons failed or are missing. Failed results stay below.',
              'ai_not_applied':'No AI proposal was applied. No AI memory saving was demonstrated.',
              'no_consistent_ai_benefit':'The preset memory and per-application performance criteria were not met consistently.',
              'descriptive_screen_passed':'The repeated-measurement criteria were met. This is neither statistical superiority nor stability in every environment.'}
    cards=[]
    for g in report['groups']:
        maximum=max([m['memory']['max'] or 0 for m in g['modes']]+[1])
        bars=''
        for m in g['modes']:
            stats=m['memory']; value=stats['mean']
            bars+=f'<p>{LABELS[m["mode"]]}: {number(value)} MiB · range {number(stats["min"])}–{number(stats["max"])}</p><div class="track"><div class="{m["mode"]}" style="width:{100*(value or 0)/maximum:.2f}%"></div></div>'
        rows=''.join(f'<tr><td>{LABELS[m["mode"]]}</td><td>{n}</td><td>{number(m["apps"][n]["p99"]["mean"])}</td><td>{number(m["apps"][n]["throughput"]["mean"])}</td></tr>' for m in g['modes'] for n in APPS)
        cards.append(f'<section><h2>{esc(g["profile"])} · valid groups {g["included_pairs"]}/{g["expected_pairs"]}</h2><p>Private RAM of the three applications, summed · time-weighted mean</p>{bars}<table><tr><th>Policy</th><th>Application</th><th>p99 µs</th><th>req/s</th></tr>{rows}</table></section>')
    rows=''.join(f'<tr><td><a href="{esc(j["id"])}/status.html">{esc(j["id"])}</a></td><td>{esc(j["status"])}</td><td>{j.get("stats",{}).get("ai_confirmed",0)}</td><td>{j.get("stats",{}).get("rollbacks",0)}</td><td>{esc(j.get("failure",""))}</td></tr>' for j in report['jobs'])
    deltas=''
    for d in report['comparisons']:
        worst=max((v['p99_change_percent'] for v in d['apps'].values() if v['p99_change_percent'] is not None), default=None)
        deltas+=f'<tr><td>{esc(d["profile"])} / {d["pair"]}</td><td>{LABELS[d["candidate"]]} / {LABELS[d["reference"]]}</td><td>{number(d["memory_change_percent"])}%</td><td>{number(worst)}%</td></tr>'
    active=experiment.get('active_job')
    live=f'<p>Current run: <a href="{esc(active)}/status.html">{esc(active)} · live bars per application</a></p>' if active else ''
    stopped=f'<p><strong>Run interrupted</strong> · {esc(experiment.get("stop_reason",""))}</p>' if experiment['status']=='interrupted' else ''
    refresh='<meta http-equiv="refresh" content="5">' if experiment['status']=='running' else ''
    return f'''<!doctype html><html lang="ko"><meta charset="utf-8">{refresh}<meta name="viewport" content="width=device-width"><title>QNX multi-app comparison</title>
<style>body{{font:16px system-ui;background:#eef5fc;color:#173b60;max-width:1240px;margin:28px auto;padding:20px}}header,section{{background:white;padding:22px;border-radius:14px;margin:15px 0}}.grid{{display:grid;grid-template-columns:repeat(auto-fit,minmax(420px,1fr));gap:18px}}table{{width:100%;border-collapse:collapse;font-size:14px}}td,th{{padding:8px;border-bottom:1px solid #d8e3ee;text-align:left}}.scroll{{overflow:auto}}.track{{height:18px;background:#e4edf5}}.track div{{height:100%}}.rules{{background:#8fa3b6}}.solver{{background:#237dbc}}.hybrid{{background:#13a29e}}p{{line-height:1.7}}</style>
<header><h1>Step 15 · multi-application performance and stability</h1>{stopped}<p>{verdicts[report['verdict']]}</p><p>Jobs passed {report['complete_jobs']}/{report['expected_jobs']} · valid groups {report['included_pairs']}/{report['expected_pairs']} · AI applied {report['ai_confirmed']}</p>{live}
<p>Three policies compared with the same seeds, requests and input files. Target: memory at least 5% lower, with p99 at most 5% worse and throughput at most 5% lower for every application. An AI proposal that was not applied never counts as an improvement.</p>
<p>API {report['api']['requests']}/{experiment['max_api_requests']} requests · {report['api']['total_tokens']} tokens · unknown usage {report['api']['usage_unknown_requests']} · no price is assumed.</p></header>
<div class="grid">{''.join(cards)}</div><section class="scroll"><h2>Differences under the same conditions</h2><p>Negative memory is a decrease; positive latency is a regression. All per-application values are in report.json.</p><table><tr><th>Profile / round</th><th>Comparison</th><th>Memory change</th><th>Largest application p99 change</th></tr>{deltas}</table></section>
<section class="scroll"><h2>Every run</h2><table><tr><th>Run / detail view</th><th>Status</th><th>AI applied</th><th>Rollbacks</th><th>Failure reason</th></tr>{rows}</table></section>
<p>Values cover the whole lifetime of each job, including setup and the final restore. Short QEMU repeats and 10-minute runs do not guarantee indefinite stability on real hardware. <a href="report.json">Results JSON</a> · <a href="experiment.json">Fixed experiment conditions</a></p></html>'''
