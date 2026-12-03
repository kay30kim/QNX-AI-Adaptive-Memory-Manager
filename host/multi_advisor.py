"""Step 16: one guarded policy for an explicitly identified application cohort."""
import copy
import html
import json

from live_advisor import Controller, MIB
from recording_io import atomic_replace

APPS = {'safety-ui': 'critical', 'nav-cache': 'normal', 'media-cache': 'background'}


def members(sample):
    if not sample:
        return None
    result = {}
    for name, cls in APPS.items():
        found = [p for p in sample['procs'] if p['name'] == name]
        if len(found) != 1:
            return None
        p = found[0]
        if (p['class'] != cls or not p.get('start_ns') or not p['pid']
                or (cls != 'critical' and p['protected'])
                or (cls == 'critical' and p['cap'])):
            return None
        result[name] = p
    if any(p['class'] in ('critical', 'normal', 'background') and not p['protected']
           and p['name'] not in APPS for p in sample['procs']):
        return None
    return result


def signature(sample):
    ps = members(sample)
    return tuple((n, p['pid'], p['start_ns'], p['class'], p['protected'])
                 for n, p in ps.items()) if ps else None


def publish(path, value):
    temp = path.with_suffix(path.suffix + '.tmp')
    temp.write_text(value if isinstance(value, str) else json.dumps(value, indent=2, allow_nan=False), encoding='utf-8')
    atomic_replace(temp, path)


class MultiController(Controller):
    def __init__(self, *args, **kwargs):
        self.bound = None
        self.observing = True
        self.last_apps = {}
        self.last_health = {}
        self.outcome = None
        super().__init__(*args, **kwargs)

    def log(self, event, **fields):
        if event == 'started':
            fields.update(step=16, applications=APPS)
        super().log(event, **fields)

    def healthy(self):
        ps = members(self.sample)
        now = self.clock()
        return bool(ps) and now-self.sample_at < 2 and all(
            p['pid'] in self.health and now-self.health[p['pid']]['at'] < 2
            and self.health[p['pid']]['count'] >= 5
            and self.health[p['pid']]['requests'] >= 100
            and self.health[p['pid']]['failures'] == 0
            and self.health[p['pid']]['rps_milli'] > 0
            and type(self.health[p['pid']].get('cache_capacity')) is int
            and self.health[p['pid']]['cache_capacity'] >= 0 for p in ps.values())

    def ingest(self, record):
        if (record.get('type') == 'sample' and self.bound and not self.closed
                and self.enabled and signature(record) != self.bound):
            self.rollback('application_cohort_changed', terminal=True)
        super().ingest(record)
        for pid, health in self.health.items():
            self.last_health[pid] = copy.deepcopy(health)
        if record.get('type') == 'sample':
            for p in record['procs']:
                if p['name'] in APPS:
                    self.last_apps[p['name']] = copy.deepcopy(p)

    def apply(self, plan, snapshot, mode):
        if not self.healthy():
            return False
        current = signature(self.sample)
        samples = snapshot.get('samples', [])
        if not samples or signature(samples[-1]) != current:
            return False
        models = {m['name']: m for m in snapshot['observation']['models']}
        ps = members(self.sample)
        if any(n not in models or models[n]['pid'] != p['pid'] or models[n]['class'] != p['class'] for n, p in ps.items()):
            return False
        if self.bound and current != self.bound:
            return False
        applied = super().apply(plan, snapshot, mode)
        if applied:
            self.bound = current
        return applied

    def confirm(self):
        pending = self.pending
        if pending and (signature(self.sample) != self.bound
                        or self.sample.get('control', {}).get('mode') != pending['mode']):
            return
        super().confirm()
        if pending and self.pending is None and self.phase in ('solver', 'ai_trial'):
            self.log('cohort_policy_readback', mode=pending['mode'],
                     elapsed_ms=round((self.clock()-pending['sent'])*1000))

    def rollback(self, reason, terminal=False):
        # A cohort failure requires a new run; never silently drop one service.
        super().rollback(reason, terminal=True)

    def tick(self):
        if not self.closed and self.lease_wanted and not self.healthy():
            self.rollback('application_health_missing_or_failed', terminal=True)
        super().tick()
        if self.closed and self.observing and self.clock()-self.last_view > .5:
            self.view()
            self.last_view = self.clock()

    def close(self):
        self.pending = self.trial = self.candidate = None
        super().close()

    def view(self):
        now = self.clock()
        current = {p['name']: p for p in self.sample['procs']} if self.sample else {}
        apps = []
        for name, cls in APPS.items():
            p = current.get(name, self.last_apps.get(name))
            h = self.health.get(p['pid'], self.last_health.get(p['pid'], {})) if p else {}
            apps.append({'name':name, 'class':cls, 'process':p, 'health':h,
                         'present':name in current,
                         'fresh':name in current and now-self.sample_at < 2 and now-h.get('at', -1e20) < 2})
        finished = self.closed and not self.observing
        status = {'step':16, 'phase':self.phase, 'reason':self.reason, 'stats':self.stats,
                  'requests':self.requests, 'sample':self.sample, 'apps':apps, 'events':self.events,
                  'finished':finished, 'control_finished':self.closed, 'synthetic_faults':self.synthetic,
                  'measured_ai_superiority':False, 'outcome':self.outcome}
        publish(self.out/'status.json', status)
        esc = lambda x: html.escape(str(x))
        cards = []
        scale = max([a['process']['private']/MIB for a in apps if a['process']]+[16])
        for a in apps:
            p, h = a['process'], a['health']
            ram = p['private']/MIB if p else None
            capacity = h.get('cache_capacity')
            if type(capacity) is not int or capacity < 0:
                capacity = None
            cap = f"{p['cap']/MIB:.2f} MiB" if p and p['cap'] else '없음'
            freshness = '실시간' if a['fresh'] and not finished else '마지막 관측값' if p else '시작 대기'
            memory = f'{ram:.2f} MiB' if ram is not None else '—'
            cache = f'{capacity/MIB:.2f} MiB' if capacity is not None else '—'
            cards.append(f'''<article><h2>{esc(a['name'])}</h2><p>{esc(a['class'])} · {freshness}</p>
<p>프로세스 private RAM <b>{memory}</b></p><progress value="{ram or 0}" max="{scale}"></progress>
<p>캐시 용량 <b>{cache}</b> · 프로세스 cap {cap}</p>
<p>처리 {h.get('requests','—')} · 실패 {h.get('failures','—')}<br>구간 p99 {h.get('p99_us','—')} µs · 처리량 {h.get('rps_milli',0)/1000:.1f} req/s</p>
<small>{'중요 앱: cap 변경 금지, 상태 감시 포함' if a['class']=='critical' else '공동 정책의 제어 대상'} · PID {p['pid'] if p else '—'}</small></article>''')
        used = (self.sample['total']-self.sample['free'])/MIB if self.sample else 0
        total = self.sample['total']/MIB if self.sample else 512
        refresh = '' if finished else '<meta http-equiv="refresh" content="2">'
        rows = ''.join(f'<tr><td>{esc(e["event"])}</td><td>{esc(e.get("reason",e.get("mode","")))}</td></tr>' for e in reversed(self.events))
        badge = '합성 장애 시험 · 실제 AI 성능 결과 아님' if self.synthetic else '실측 QNX · Solver 우선 / OpenAI 후보 검증'
        outcome = ''
        if self.outcome:
            outcome = '<section><h2>검증 '+('통과' if self.outcome['passed'] else '실패')+'</h2><ul>'
            outcome += ''.join(f'<li>{"PASS" if v else "FAIL"} · {esc(k)}</li>' for k,v in self.outcome['checks'].items())
            outcome += '</ul><p><a href="report.json">전체 결과 JSON</a></p></section>'
        text = f'''<!doctype html><html lang="ko"><meta charset="utf-8">{refresh}<meta name="viewport" content="width=device-width"><title>QNX · Multi-app memory</title>
<style>body{{font:16px system-ui;background:#eef5fc;color:#173b60;max-width:1180px;margin:28px auto;padding:20px}}section,article{{background:white;padding:22px;border-radius:14px;margin-bottom:18px}}.apps{{display:grid;grid-template-columns:repeat(auto-fit,minmax(280px,1fr));gap:16px}}progress{{width:100%;height:26px;accent-color:#237dc0}}td{{padding:8px;border-bottom:1px solid #dde8f3}}h1{{font-size:29px}}h2{{font-size:21px}}small{{color:#4d6279}}</style>
<h1>Step 16 · 앱 3개의 메모리 공동 제어</h1><p>{badge}</p>
<section><h2>{esc(self.phase)}</h2><p>{esc(self.reason)}</p><p>QNX 전체 사용 RAM {used:.2f} / {total:.0f} MiB</p><progress value="{used}" max="{total}"></progress>
<p>공동 정책 적용: Solver {self.stats['solver_confirmed']} · AI {self.stats['ai_confirmed']} · API 요청 {self.requests}/{self.max_requests} · 복구 {self.stats['rollbacks']}</p>
<p>{'종료 · 저장된 결과' if finished else '제어 종료 · 앱 완료 관측 중' if self.closed else '2초마다 새 측정값 표시'}</p></section>
<div class="apps">{''.join(cards)}</div>
<p>앱 막대는 공통 0–{scale:.1f} MiB 눈금. 캐시 용량은 앱이 보고한 payload 한도이며 private RAM과 다릅니다.<br>최근 100개 요청의 서비스 p99와 대기를 포함한 처리량을 10개 요청마다 갱신합니다. 이 실행은 연결·제어 검증이며 AI의 절감 효과를 증명하지 않습니다.</p>
{outcome}<section><h2>공동 정책 기록</h2><table>{rows}</table><p><a href="status.json">상태 JSON</a> · <a href="events.ndjson">전체 이벤트</a></p></section></html>'''
        publish(self.out/'status.html', text)
