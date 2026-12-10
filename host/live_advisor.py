"""Live advisor: bounded solver-first control over a live memgovctl connection.

The API never writes to the target. One event loop owns commands, validates
fresh state, confirms readback and renews a three-second target lease.
"""
import copy
import hashlib
import html
import json
import queue
import threading
import time
from pathlib import Path

import advisor_contract as contract
import openai_shadow as api
import qnx_shadow_compare as compare
from recording_io import publish, status_conflict, error_details

MIB = 1048576
HOLDER = 'ai-live'


def stream_sequence(record):
    # hello.seq is a snapshot of the *next* ring position. Backlog records
    # legitimately start before it; it is not a delivered telemetry record.
    if record.get('type') in ('event', 'sample', 'decision', 'overflow'):
        value = record.get('seq')
        return value if type(value) is int else None
    return None


class Worker:
    """At most one job per lane; a timed-out job cannot pile up replacements."""
    def __init__(self):
        self.thread = None
        self.results = queue.Queue(1)

    def busy(self):
        return self.thread is not None

    def start(self, function, context, now):
        if self.busy():
            return False
        self.context, self.started = context, now
        def work():
            try:
                self.results.put((True, function()))
            except Exception:
                # Untrusted transport exceptions may contain credentials.
                self.results.put((False, 'worker_failed'))
        self.thread = threading.Thread(target=work, daemon=True)
        self.thread.start()
        return True

    def take(self):
        try:
            value = self.results.get_nowait()
        except queue.Empty:
            return None
        self.thread = None
        return value


def identities(sample):
    return {p['pid']: (p.get('start_ns', 0), p['name'], p['class'], p['protected'])
            for p in sample['procs'] if not p['protected'] and p['class'] != 'unmanaged'}


def fresh_candidate(origin, current, elapsed):
    if elapsed > 15 or elapsed < 0:
        return 'candidate_expired'
    if origin.get('governor_start_ns') != current.get('governor_start_ns'):
        return 'governor_restarted'
    if identities(origin) != identities(current) or any(not i[0] for i in identities(current).values()):
        return 'process_identity_changed'
    old = {p['pid']: p for p in origin['procs']}
    for p in current['procs']:
        if p['pid'] not in identities(current):
            continue
        q = old[p['pid']]
        if (p['cap'], p['cap_reason']) != (q['cap'], q['cap_reason']):
            return 'cap_ownership_changed'
        if abs(p['private'] - q['private']) > max(8*MIB, q['private']*.2):
            return 'working_set_changed'
    if current['free'] < origin['free'] - max(8*MIB, origin['free']*.1):
        return 'pressure_changed'
    return None


def acceptance(score):
    if not score.get('meaningful_predicted_improvement'):
        return 'no_meaningful_improvement'
    ai, solver = score['ai'], score['solver']
    if ai['min_free_bytes'] + 1 < solver['min_free_bytes']:
        return 'worse_predicted_reserve'
    for field in ('deficit_mib_s', 'budget_mib_s'):
        if any(a > b + 1e-6 for a, b in zip(ai[field], solver[field])):
            return 'worse_predicted_service'
    return None


def command_for(plan, sample, reserve, request_id=0):
    """Only validated numeric fields become a target command. No explanation text."""
    if not sample.get('governor_start_ns') or sample.get('dry_run') is not False:
        raise ValueError('live identity/enforcement missing')
    procs = {p['pid']: p for p in sample['procs']}
    words = ['live-plan', str(request_id), str(sample['t_ns']), str(sample['governor_start_ns']), str(int(reserve)),
             str(sample['tiers']['normal']), str(sample['tiers']['background']),
             str(plan['tier_normal']), str(plan['tier_background'])]
    if len(plan['caps']) > 4:
        raise ValueError('too many cap changes')
    for item in plan['caps']:
        p = procs[item['pid']]
        if not p.get('start_ns') or p['protected'] or p['class'] not in ('normal', 'background'):
            raise ValueError('invalid process identity/class')
        if p['cap'] and p['cap_reason'] != 'remote':
            raise ValueError('rule-owned cap')
        if item['cap'] and item['cap'] < p['private']:
            raise ValueError('cap below current usage')
        words.append(f"{p['pid']}:{p['start_ns']}:{p['cap']}:{item['cap']}:{1 if p['class']=='normal' else 2}")
    line = ' '.join(words)
    if len(line) > 900:
        raise ValueError('command too large')
    return line


def matches(plan, sample):
    ps = {p['pid']: p for p in sample['procs']}
    return (sample['tiers'] == {'normal': plan['tier_normal'], 'background': plan['tier_background']}
            and all(c['pid'] in ps and ps[c['pid']]['cap'] == c['cap'] for c in plan['caps']))


class Controller:
    def __init__(self, send, out, evaluator=compare.DEFAULT_EVALUATOR, key='', model=api.DEFAULT_MODEL,
                 max_requests=1, clock=time.monotonic, bridge=compare.bridge, transport=api.call_api):
        self.send, self.out, self.evaluator = send, Path(out), evaluator
        self.key, self.model, self.max_requests = key, model, max_requests
        self.clock, self.bridge, self.transport = clock, bridge, transport
        self.out.mkdir(parents=True, exist_ok=True)
        self.hash = hashlib.sha256(Path(evaluator).read_bytes()).hexdigest()
        self.records, self.health = [], {}
        self.sample, self.sample_at, self.start = None, 0, None
        self.last_seq = None
        self.command_id = 0
        self.synthetic = False
        self.phase, self.reason = 'warming_up', 'collecting five seconds of QNX data'
        self.solver, self.advisor, self.judge = Worker(), Worker(), Worker()
        self.pending = self.candidate = self.trial = None
        self.last_solver, self.next_solver, self.next_api, self.next_lease = None, 0, 0, 0
        self.requests, self.generation = 0, 0
        self.enabled, self.lease_wanted, self.closed = True, False, False
        self.events, self.last_view, self.rollback_at = [], 0, None
        self.stats = {'solver_confirmed': 0, 'ai_confirmed': 0, 'ai_rejected': 0, 'rollbacks': 0, 'api_validated':0}
        self.status_publication = {}
        self.log('started', model=model, max_api_requests=max_requests, step=14)

    def log(self, event, **fields):
        item = {'event': event, 'host_monotonic_s': round(self.clock(), 3), **fields}
        text = json.dumps(item, ensure_ascii=True, allow_nan=False)
        if self.key:
            text = text.replace(self.key, '[REDACTED]')
        item = json.loads(text)
        self.events.append(item)
        self.events = self.events[-30:]
        with (self.out/'events.ndjson').open('a', encoding='utf-8') as f:
            f.write(text+'\n')
        print(f'[{event}] {fields.get("reason") or fields.get("mode") or fields.get("status") or ""}', flush=True)

    def wire(self, line):
        try:
            self.send(line)
        except (OSError, ValueError):
            self.lease_wanted = False
            self.enabled = False
            self.phase, self.reason = 'link_failed', 'target lease expires without heartbeat'
            self.log('link_failed')
            return False
        return True

    def healthy(self):
        if not self.sample or self.clock()-self.sample_at > 2:
            return False
        # Require live health reports from every controlled noncritical service.
        ids = [p['pid'] for p in self.sample['procs'] if not p['protected'] and p['class'] in ('normal','background')]
        return bool(ids) and all(pid in self.health and self.clock()-self.health[pid]['at'] < 2
                                and self.health[pid]['count'] >= 5 and self.health[pid]['failures'] == 0
                                and self.health[pid]['rps_milli'] > 0 for pid in ids)

    def rollback(self, reason, terminal=False):
        owned = self.lease_wanted or (self.sample and self.sample.get('control',{}).get('holder') == HOLDER)
        self.generation += 1
        self.candidate = self.pending = self.trial = None
        self.lease_wanted = False
        self.phase, self.reason = 'restoring_rules', reason
        self.rollback_at = self.clock()
        self.stats['rollbacks'] += 1
        self.next_solver = self.clock()+5
        self.next_api = self.clock()+30
        if terminal:
            self.enabled = False
        if owned:
            self.wire('lease 0 holder=ai-live mode=rules')
        self.log('rollback_requested', reason=reason)

    def ingest(self, v):
        now = self.clock()
        typ = v.get('type')
        seq = stream_sequence(v)
        if seq is not None:
            if self.last_seq is not None and seq != self.last_seq+1:
                self.rollback('telemetry_sequence_gap', terminal=True)
            self.last_seq = seq
        if typ == 'overflow':
            self.rollback('telemetry_overflow', terminal=True)
        if typ == 'hello' and v.get('version', 0) < 4:
            self.enabled = False
            self.phase, self.reason = 'unsupported_target', 'rebuild memgov and memgovctl (API version 4 required)'
        if typ == 'end':
            self.rollback('stream_ended', terminal=True)
        if typ == 'event' and v.get('kind') == 'start':
            if self.start is not None:
                self.rollback('governor_restart', terminal=True)
            self.start, self.records, self.health = v, [], {}
        if typ in ('sample','event'):
            self.records.append(v)
            self.records = self.records[-1200:]
            if self.start and self.start not in self.records:
                self.records.insert(0, self.start)
        if typ == 'sample':
            if self.sample and (v['t_ns'] <= self.sample['t_ns'] or
                                v.get('governor_start_ns') != self.sample.get('governor_start_ns')):
                self.rollback('telemetry_time_or_generation_changed', terminal=True)
            previous = self.sample
            self.sample, self.sample_at = v, now
            if v.get('dry_run') is not False or not v.get('governor_start_ns'):
                self.enabled = False
                self.phase, self.reason = 'unsupported_target', 'enforced samples and governor identity required'
            if previous and identities(previous) != identities(v):
                before = identities(previous)
                after = identities(v)
                self.health = {pid:h for pid,h in self.health.items() if pid in after and before.get(pid)==after[pid]}
                self.generation += 1
                self.candidate = None
                if self.trial:
                    self.rollback('process_identity_changed')
            control = v.get('control', {})
            if (self.lease_wanted and previous and previous.get('control',{}).get('holder') == HOLDER
                    and previous.get('control',{}).get('lease') and not control.get('lease')):
                self.rollback('target_lease_lost')
            if control.get('lease') and control.get('holder') != HOLDER:
                # Never release or replace somebody else's lease.
                self.enabled = self.lease_wanted = False
                self.pending = self.trial = self.candidate = None
                self.phase, self.reason = 'other_controller', 'another controller owns the lease'
            if self.phase == 'restoring_rules' and not control.get('lease') and self.start:
                base = self.start['config']['tiers']
                if v['tiers'] == {'normal':base['normal'], 'background':base['background']} and not any(p['cap_reason']=='remote' for p in v['procs']):
                    self.phase, self.reason = 'rules', 'target confirmed configured tiers and cleared remote caps'
                    self.log('rollback_confirmed', tiers=v['tiers'])
            if self.trial and (v.get('level') != 'ok' or v['free'] < self.trial['reserve']):
                self.rollback('pressure_or_reserve_regression')
            self.confirm()
        if (typ == 'reply' and v.get('cmd') == 'live-plan' and self.pending
                and v.get('request_id') == self.pending['id']):
            if v.get('result') != 0 or not v.get('applied'):
                self.rollback('target_rejected_plan')
            else:
                self.pending['ack'] = True
                self.confirm()
        if typ == 'reply' and v.get('cmd') == 'lease' and v.get('result'):
            self.rollback('lease_rejected', terminal=True)
        if typ == 'decision' and v.get('error') and not v.get('rejected') and self.lease_wanted:
            self.rollback('target_enforcement_failed')
        if typ == 'event' and v.get('kind') == 'report' and v.get('items', {}).get('health') == 1:
            items = v['items']
            required = ('requests','failures','p99_us','rps_milli')
            if any(type(items.get(k)) is not int or items[k] < 0 for k in required):
                return
            pid = v['pid']
            old = self.health.get(pid, {})
            if old and items['requests'] <= old['requests']:
                return
            self.health[pid] = {**items, 'at':now, 'count':old.get('count',0)+1}
            if self.trial:
                baseline = self.trial['health'].get(pid)
                if baseline:
                    if items['failures'] > baseline['failures']:
                        self.rollback('allocation_failure')
                        return
                    bad = (items['p99_us'] > max(baseline['p99_us']*1.25, baseline['p99_us']+500)
                           or items['rps_milli'] < baseline['rps_milli']*.8)
                    self.trial['bad'][pid] = self.trial['bad'].get(pid,0)+1 if bad else 0
                    if self.trial['bad'][pid] >= 3:
                        self.rollback('latency_or_throughput_regression')

    def confirm(self):
        p = self.pending
        if not p or not p['ack'] or not self.sample or self.sample['t_ns'] <= p['sample_ns']:
            return
        control = self.sample.get('control',{})
        if not control.get('lease') or control.get('holder') != HOLDER or not matches(p['plan'], self.sample):
            return
        self.pending = None
        self.phase = 'ai_trial' if p['mode'] == 'advisor' else 'solver'
        self.reason = 'target reply and fresh telemetry confirmed'
        if p['mode'] == 'advisor':
            self.stats['ai_confirmed'] += 1
            self.trial = {'since':self.clock(), 'reserve':p['reserve'], 'health':p['health'], 'bad':{}, 'promoted':False}
        else:
            self.stats['solver_confirmed'] += 1
            self.last_solver = p['plan']
        self.log('policy_confirmed', mode=p['mode'], plan=p['plan'])

    def apply(self, plan, snapshot, mode):
        if self.pending or not self.enabled or self.clock()-self.sample_at > 1:
            return False
        if mode == 'advisor' and not self.healthy():
            self.log('ai_rejected', reason='health_missing_or_unhealthy')
            return False
        contract.plan(plan, snapshot['observation'])
        reserve = snapshot['observation']['reserve']
        # Mirror the target's current free-floor precondition. A forecast may
        # recommend a cap while the measured machine already lacks headroom.
        # Do not send a knowingly inadmissible batch or replace the current
        # lease; QNX's independent pressure rules continue to run.
        if self.sample['free'] < reserve or self.sample.get('level') == 'critical':
            self.log('policy_deferred', mode=mode, reason='current_memory_below_safety_floor',
                     free_bytes=self.sample['free'], reserve_bytes=reserve)
            return False
        self.command_id += 1
        line = command_for(plan, self.sample, reserve, self.command_id)
        self.lease_wanted = True
        if not self.wire(f'lease 3000 holder=ai-live mode={mode}'):
            return False
        self.pending = {'id':self.command_id, 'plan':copy.deepcopy(plan), 'mode':mode, 'ack':False, 'sent':self.clock(),
                        'sample_ns':self.sample['t_ns'], 'reserve':reserve, 'health':copy.deepcopy(self.health)}
        self.phase = 'applying_'+mode
        self.log('policy_sent', mode=mode, plan=plan)
        return self.wire(line)

    def api_job(self, snapshot, index):
        def transport(body, key, timeout):
            body['instructions'] = body['instructions'].replace('in shadow mode; no policy is applied',
                'for a guarded live controller; the host may trial a validated superior proposal')
            body['instructions'] += (' A nonzero cap must be at least current usage: RLIMIT_DATA does not reclaim held memory.'
                                     ' Tier slack costs 0.05 per unit below its maximum. A tie stays with the solver.')
            return self.transport(body, key, min(timeout, 12))
        folder = self.out/f'api-{index:02d}'
        report = api.run(snapshot['observation'], snapshot['solver_plan'], self.key, self.model,
                         folder, 'live_qnx_snapshot', transport=transport)
        if report['status'] != 'candidate_valid_not_applied':
            return {'report':report, 'candidate':None}
        return {'report':report, 'candidate':contract.load(folder/'candidate.json'), 'request':contract.load(folder/'request.json')}

    def tick(self):
        now = self.clock()
        if self.closed:
            return
        if self.sample and now-self.sample_at > 2 and self.lease_wanted:
            self.rollback('telemetry_stale')
        if self.pending and now-self.pending['sent'] > 2:
            self.rollback('application_not_confirmed')
        if self.trial and not self.healthy():
            self.rollback('health_stale_or_failed')
        if self.trial and now-self.trial['since'] >= 15 and not self.trial['promoted']:
            self.trial['promoted'] = True
            self.phase, self.reason = 'advisor', 'trial passed local guard window; effectiveness needs the policy benchmark'
            self.log('trial_completed', measured_superiority=False)
        # All heartbeats are driven by this loop, never by an independent thread.
        if self.enabled and self.lease_wanted and now >= self.next_lease and now-self.sample_at < 2:
            mode = self.pending['mode'] if self.pending else 'advisor' if self.trial else 'solver'
            self.wire(f'lease 3000 holder=ai-live mode={mode}')
            self.next_lease = now+.8
        result = self.advisor.take()
        if result:
            ok, answer = result
            context = self.advisor.context
            reason = 'api_failed'
            if ok and answer.get('candidate') and self.sample:
                self.stats['api_validated'] += 1
                reason = fresh_candidate(context['origin'], self.sample, now-context['started'])
                if context['generation'] != self.generation:
                    reason = 'controller_generation_changed'
                if not reason:
                    try:
                        contract.validate(answer['request'], answer['candidate'])
                        self.candidate = {**context, 'plan':answer['candidate']['plan']}
                        self.next_solver = now
                    except ValueError:
                        reason = 'candidate_validation_failed'
            self.log('api_finished', status=answer.get('report',{}).get('status') if ok else 'failed', reason=reason,
                     elapsed_ms=round((now-context['started'])*1000))
            if reason:
                self.stats['ai_rejected'] += 1
        result = self.judge.take()
        if result:
            ok, score = result
            ctx = self.judge.context
            reason = 'evaluation_failed'
            if ok and self.sample:
                reason = fresh_candidate(ctx['candidate']['origin'], self.sample, now-ctx['candidate']['started'])
                if ctx['generation'] != self.generation or now-ctx['prepared_at'] > 1.5:
                    reason = 'evaluation_stale'
                reason = reason or acceptance(score)
                if not reason and not self.healthy():
                    reason = 'health_missing_or_unhealthy'
                if not reason:
                    try:
                        if not self.apply(ctx['candidate']['plan'], ctx['snapshot'], 'advisor'):
                            reason = 'application_unavailable'
                    except (ValueError, KeyError):
                        reason = 'apply_guard_rejected'
            if reason:
                self.stats['ai_rejected'] += 1
                self.log('ai_rejected', reason=reason, score=score if ok else None)
            compare.write_json(self.out/f'evaluation-{self.requests:02d}.json', {
                'snapshot':ctx['snapshot'], 'candidate_plan':ctx['candidate']['plan'],
                'score':score if ok else None, 'trial_requested':reason is None,
                'reason':reason, 'application_requires_readback':True})
            self.candidate = None
        result = self.solver.take()
        if result:
            ok, snapshot = result
            ctx = self.solver.context
            if self.enabled and ok and self.sample and ctx['generation'] == self.generation and now-ctx['started'] < 2:
                reason = fresh_candidate(snapshot['samples'][-1], self.sample, now-ctx['started'])
                if reason:
                    self.log('solver_discarded', reason=reason)
                else:
                    self.log('solver_ready', cost=snapshot['solver_stats'].get('objective'), elapsed_ms=round((now-ctx['started'])*1000))
                    if self.candidate and not self.judge.busy() and not self.pending:
                        cand = copy.deepcopy(self.candidate)
                        self.judge.start(lambda: self.bridge(self.evaluator, {'operation':'evaluate','snapshot':snapshot,'candidate_plan':cand['plan']}),
                                         {'candidate':cand,'snapshot':snapshot,'prepared_at':now,'generation':self.generation}, now)
                    elif not self.pending and not self.trial:
                        try:
                            if not matches(snapshot['solver_plan'], self.sample) or self.last_solver is None:
                                self.apply(snapshot['solver_plan'], snapshot, 'solver')
                        except (ValueError, KeyError):
                            self.rollback('solver_apply_guard_rejected')
                    if (self.last_solver is not None and self.healthy() and self.key and self.requests < self.max_requests
                            and not self.advisor.busy() and not self.candidate and not self.trial and now>=self.next_api):
                        self.requests += 1
                        index = self.requests
                        self.advisor.start(lambda: self.api_job(snapshot, index),
                                           {'origin':copy.deepcopy(self.sample),'generation':self.generation,'started':now}, now)
                        self.next_api = now+30
                        self.log('api_started', request=index, solver_continues=True)
            elif self.enabled and self.sample and now-self.sample_at < 2:
                self.rollback('solver_failed_or_expired')
        if self.enabled and self.sample and now-self.sample_at < 1 and not self.solver.busy() and now>=self.next_solver:
            if len([r for r in self.records if r.get('type')=='sample']) >= 12:
                if hashlib.sha256(Path(self.evaluator).read_bytes()).hexdigest() != self.hash:
                    self.rollback('evaluator_changed', terminal=True)
                else:
                    records = copy.deepcopy(self.records)
                    self.solver.start(lambda: self.bridge(self.evaluator, {'operation':'prepare','records':records}),
                                      {'generation':self.generation,'started':now}, now)
                self.next_solver = now+3
        if self.solver.busy() and now-self.solver.started > 2 and self.lease_wanted:
            self.rollback('solver_deadline')
        if now-self.last_view > .5:
            self.view()
            self.last_view = now

    def publish_view(self, name, value):
        # Status pages are disposable views, not measurement evidence. A locked
        # reader must not stall lease renewal or terminate healthy workloads.
        # Retry with fresh content on the next normal view tick, without sleep.
        assert name in ('status.json', 'status.html')
        try:
            publish(self.out/name, value)
        except OSError as error:
            if not status_conflict(error):
                raise
            state = self.status_publication.setdefault(name, {'deferred':0, 'pending':False})
            state['deferred'] += 1
            state['last_error'] = error_details(error, 'publish_status')
            if not state['pending']:
                self.log('status_publish_deferred', artifact=name, error=state['last_error'])
            state['pending'] = True
            return False
        state = self.status_publication.get(name)
        if state and state['pending']:
            state['pending'] = False
            self.log('status_publish_recovered', artifact=name, deferred=state['deferred'])
        return True

    def view(self):
        status = {'step':14, 'phase':self.phase,'reason':self.reason, 'requests':self.requests,
                  'stats':self.stats, 'sample':self.sample, 'health':self.health,
                  'events':self.events, 'finished':self.closed, 'synthetic_faults':self.synthetic, 'measured_ai_superiority':False,
                  'status_publication':self.status_publication}
        self.publish_view('status.json', status)
        esc = lambda s: html.escape(str(s))
        used = (self.sample['total']-self.sample['free'])/MIB if self.sample else 0
        total = self.sample['total']/MIB if self.sample else 1
        rows = ''.join(f'<tr><td>{esc(e["event"])}</td><td>{esc(e.get("reason",e.get("mode","")))}</td></tr>' for e in reversed(self.events))
        health_rows = ''.join(f'<tr><td>{pid}</td><td>{h["requests"]}</td><td>{h["failures"]}</td>'
                              f'<td>{h["p99_us"]}</td><td>{h["rps_milli"]/1000:.1f}</td></tr>'
                              for pid,h in self.health.items())
        refresh = '' if self.closed else '<meta http-equiv="refresh" content="2">'
        banner = '<p><strong>Test candidates and injected failure signals: not real OpenAI proposals and not a performance advantage.</strong></p>' if self.synthetic else ''
        text = f'''<!doctype html><html lang="en"><meta charset="utf-8">{refresh}<title>QNX live advisor</title>
<style>body{{font:17px system-ui;background:#eef5fc;color:#173b60;max-width:1000px;margin:35px auto;padding:20px}}section{{background:white;padding:24px;margin:15px 0;border-radius:12px}}progress{{width:100%;height:28px}}td{{padding:7px;border-bottom:1px solid #dde8f3}}h1{{font-size:28px}}</style>
<h1>Live advisor · QNX / Solver / OpenAI</h1>{banner}<section><h2>{esc(self.phase)}</h2><p>{esc(self.reason)}</p>
<p>QNX RAM in use: {used:.2f} / {total:.0f} MiB</p><progress max="{total}" value="{used}"></progress>
<p>Solver confirmed {self.stats['solver_confirmed']} · AI confirmed {self.stats['ai_confirmed']} · rejected {self.stats['ai_rejected']} · rollbacks requested {self.stats['rollbacks']}</p>
<p>API requests {self.requests}/{self.max_requests} · {'run finished: saved result' if self.closed else 'refreshes every 2 s'}<br>An applied policy is not proof of a memory saving; the effect is compared in the policy benchmark.</p></section>
<section><h2>Measured service health</h2><table><tr><th>PID</th><th>Requests</th><th>Failed</th><th>Window p99 (µs)</th><th>Throughput (req/s)</th></tr>{health_rows}</table>
<p>p99 is the service time over the last 10 requests. Long-run performance needs separate repeated runs.</p></section>
<section><h2>Control record</h2><table>{rows}</table><p><a href="status.json">Measurements and status JSON</a> · <a href="events.ndjson">All events</a></p></section></html>'''
        self.publish_view('status.html', text)

    def close(self):
        if not self.closed:
            owned = self.lease_wanted or (self.sample and self.sample.get('control',{}).get('holder') == HOLDER)
            self.lease_wanted = self.enabled = False
            if owned:
                self.wire('lease 0 holder=ai-live mode=rules')
            self.log('stopping', reason='release lease; target fallback is independently verified by runner')
            self.closed = True
            self.view()
