"""Read-only local dashboard for running or saved QNX policy benchmarks."""
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import math
from pathlib import Path
import re
import threading
import time
from urllib.parse import parse_qs, urlsplit

import policy_benchmark as analysis
import multi_benchmark
from multi_advisor import APPS, members
from recording_io import open_recording

ROOT = Path(__file__).resolve().parents[1]
JOB_ID = re.compile(r'(pair|steady|burst|pressure|soak)-\d{2}-(rules|solver|hybrid)\Z')

def read_json(path, default=None, limit=4*1024*1024):
    try:
        with open_recording(path) as f:
            data = f.read(limit+1)
        if len(data)>limit:
            return default
        return json.loads(data)
    except (OSError, ValueError):
        return default


def analysis_for(experiment):
    return multi_benchmark if experiment.get('apps') == 'multi' or any('profile' in j for j in experiment['jobs']) else analysis


def latest_run(root=None):
    roots = [root] if root else [ROOT/'measurements/policy-benchmark', ROOT/'measurements/multi-benchmark']
    paths = [p for folder in roots for p in folder.glob('*') if p.is_dir() and (p/'experiment.json').is_file()]
    if not paths:
        raise ValueError('No recorded experiment. Run benchmark-advisor.ps1 first.')
    return max(paths, key=lambda p:(p/'experiment.json').stat().st_mtime_ns)


def number(value):
    return float(value) if type(value) in (int,float) and math.isfinite(value) else None


class Trace:
    """Incremental bounded tail: incomplete JSON lines wait for the next poll."""
    def __init__(self, multi=False):
        self.multi = multi
        self.offset = 0
        self.pending = b''
        self.points = deque(maxlen=240)
        self.health = None

    def update(self,path):
        try:
            size = path.stat().st_size
            if size<self.offset:
                self.__init__(self.multi)
            with open_recording(path) as f:
                # Starting on a saved large run only needs its recent history.
                if self.offset==0 and size>1024*1024:
                    f.seek(size-1024*1024)
                    f.readline()
                    self.offset = f.tell()
                f.seek(self.offset)
                data = f.read(1024*1024)
                self.offset = f.tell()
        except OSError:
            return
        parts = (self.pending+data).split(b'\n')
        self.pending = parts.pop()
        if len(self.pending)>1024*1024:
            self.pending = b''
        for line in parts:
            try:
                v = json.loads(line)
            except (ValueError,UnicodeError):
                continue
            if not isinstance(v,dict):
                continue
            if v.get('type')=='event' and v.get('kind')=='report' and v.get('items',{}).get('health')==1:
                h = v['items']
                if all(number(h.get(k)) is not None for k in ('requests','failures','p99_us','rps_milli')):
                    self.health = h
            if v.get('type')!='sample':
                continue
            t, total, free = (number(v.get(k)) for k in ('t_ns','total','free'))
            if t is None or total is None or free is None or not 0<=free<=total or total<=0:
                continue
            ps = [p for p in v.get('procs',[]) if p.get('name')=='memory_workload']
            private = number(ps[0].get('private')) if len(ps)==1 else None
            if self.multi:
                apps = members(v)
                sizes = [number(p.get('private')) for p in apps.values()] if apps else []
                private = sum(sizes) if len(sizes) == len(APPS) and all(v is not None for v in sizes) else None
            if self.points and t<=self.points[-1]['t_ns']:
                continue
            self.points.append({'t_ns':t,'guest_mib':(total-free)/analysis.MIB,'total_mib':total/analysis.MIB,
                                'private_mib':private/analysis.MIB if private is not None else None})


def read_events(path):
    try:
        with open_recording(path) as f:
            size = path.stat().st_size
            if size>256*1024:
                f.seek(size-256*1024); f.readline()
            lines = f.read(256*1024).splitlines()
    except OSError:
        return []
    rows = []
    for line in lines:
        try:
            value = json.loads(line)
            if isinstance(value,dict):
                rows.append({k:value[k] for k in ('event','reason','mode','status','host_monotonic_s') if k in value})
        except (ValueError,UnicodeError):
            pass
    return rows


def request_count(path):
    try:
        with open_recording(path) as f:
            size = path.stat().st_size
            f.seek(max(0,size-16384))
            tail = f.read(16384).decode('utf-8',errors='replace')
    except OSError:
        return None
    rows = [analysis.fields(line) for line in tail.splitlines() if line.startswith('sequence_hash=')]
    try:
        return int(rows[0]['completed']) if len(rows)==1 else None
    except (ValueError,KeyError):
        return None


class Dashboard:
    def __init__(self, run, clock=time.time):
        self.run = Path(run).resolve()
        self.clock = clock
        self.traces = {}
        self.observed_samples = {}
        self.lock = threading.Lock()

    def snapshot(self, selected=None):
        with self.lock:
            return self._snapshot(selected)

    def _snapshot(self,selected):
        experiment = read_json(self.run/'experiment.json')
        if not isinstance(experiment,dict) or not isinstance(experiment.get('jobs'),list):
            raise ValueError('Experiment recording is not ready')
        jobs = experiment['jobs']
        module = analysis_for(experiment)
        multi = module is multi_benchmark
        if not jobs or any(not JOB_ID.fullmatch(j.get('id','')) for j in jobs):
            raise ValueError('Invalid recorded job identifiers')
        ids = [j['id'] for j in jobs]
        if selected and selected not in ids:
            raise ValueError('Unknown experiment job')
        active = experiment.get('active_job')
        selected = selected or (active if active in ids else next((j['id'] for j in reversed(jobs) if j['status']!='pending'), ids[0]))
        job = next(j for j in jobs if j['id']==selected)
        folder = (self.run/selected).resolve()
        if not folder.is_relative_to(self.run):
            raise ValueError('Job directory outside experiment')
        status = read_json(folder/'control/status.json',{}) or {}
        trace = self.traces.setdefault(selected,Trace(multi))
        trace.update(folder/'stream.ndjson')
        events = read_events(folder/'control/events.ndjson')
        summary = module.aggregate(experiment)
        cards, notices = [], []
        totals = {'api_requests':0,'ai_confirmed':0,'rollbacks':0,'tokens':0,'unknown_usage':0}
        for item in jobs:
            work = (self.run/item['id']).resolve()
            if not work.is_relative_to(self.run):
                raise ValueError('Job directory outside experiment')
            live = status if item['id']==selected else read_json(work/'control/status.json',{}) or {}
            stats = item.get('stats') or live.get('stats') or {}
            api = item.get('api')
            if api is None:
                reports = [r for p in sorted((work/'control').glob('api-*/report.json')) if isinstance(r:=read_json(p),dict)]
                api = analysis.usage_summary(reports,max(len(reports),live.get('requests',0)))
            totals['api_requests'] += api.get('requests',0)
            totals['tokens'] += api.get('total_tokens',0)
            totals['unknown_usage'] += api.get('usage_unknown_requests',0)
            totals['ai_confirmed'] += stats.get('ai_confirmed',0)
            totals['rollbacks'] += stats.get('rollbacks',0)
            rollbacks = stats.get('rollbacks',0)
            card = {'id':item['id'],'pair':item['pair'],'mode':item['mode'],'status':item['status'],
                    'rollbacks':rollbacks,'ai_confirmed':stats.get('ai_confirmed',0),
                    'profile':item.get('profile'), 'failure':item.get('failure'),'tokens':api.get('total_tokens',0)}
            cards.append(card)
            if item.get('failure'):
                notices.append({'job':item['id'],'kind':'failure','message':item['failure']})
            elif rollbacks:
                notices.append({'job':item['id'],'kind':'recovery','message':'Rules restored during control: excluded from the stable policy comparison'})
        # A controller can keep rewriting status.json while its guest sample
        # has stopped advancing. Track the sample itself, not just file writes.
        sample = status.get('sample') or {}
        stamp = number(sample.get('t_ns'))
        previous = self.observed_samples.get(selected)
        if stamp is not None and (previous is None or previous[0]!=stamp):
            try:
                seen_at = min(self.clock(),(folder/'control/status.json').stat().st_mtime)
            except OSError:
                seen_at = self.clock()
            self.observed_samples[selected] = (stamp,seen_at)
        observed = self.observed_samples.get(selected)
        age = max(0,self.clock()-observed[1]) if stamp is not None and observed else None
        running = experiment['status']=='running' and selected==active and not status.get('finished',False)
        health = trace.health or next(iter(status.get('health',{}).values()),{})
        metrics = job.get('metrics',{})
        completed = metrics.get('completed')
        if completed is None:
            completed = request_count(folder/'workload.log')
        if completed is None:
            completed = health.get('requests') if health else None
        configured = job.get('config',{}).get('requests')
        application_metrics = metrics.get('apps', {})
        if multi:
            configured = sum(c['requests'] for c in job.get('config',{}).get('apps',{}).values())
            application_metrics = application_metrics or status.get('health', {})
            counts = [v.get('completed', v.get('requests')) for v in application_metrics.values()]
            completed = sum(counts) if len(counts) == len(APPS) and all(number(v) is not None for v in counts) else None
        return {'run':self.run.name, 'apps':'multi' if multi else 'single', 'application_metrics':application_metrics,'status':experiment['status'],'active_job':active,'selected':selected,
                'jobs':cards,'finished_jobs':sum(j['status'] in ('complete','failed','interrupted') for j in jobs),
                'complete_pairs':summary.get('complete_pairs',summary.get('included_pairs',0)),'expected_pairs':summary['expected_pairs'],
                'excluded_pairs':summary['excluded_pairs'],'groups':summary['groups'],'verdict':summary['verdict'],
                'notices':notices,'totals':totals,'running':running,'sample_age_s':age,
                'stale':bool(running and (age is None or age>3)),
                'phase':status.get('phase','preparing'),'reason':status.get('reason',''),
                'control':sample.get('control',{}),'stats':status.get('stats',job.get('stats',{})),
                'events':events[-100:],'points':list(trace.points),'completed_requests':completed,
                'configured_requests':configured,
                'p99_us':None if multi else metrics.get('latency_p99_us') if metrics else (health or {}).get('p99_us'),
                'throughput_rps':None if multi else metrics.get('throughput_rps') if metrics else
                    ((health or {}).get('rps_milli',0)/1000 if health else None),
                'health_scope':'whole_run' if metrics else 'recent_window','read_only':True}


def make_server(dashboard, port=0):
    class Handler(BaseHTTPRequestHandler):
        def setup(self):
            super().setup()
            self.connection.settimeout(5)

        def log_message(self,*args):
            pass

        def do_GET(self):
            route = urlsplit(self.path)
            if self.headers.get('Host') not in (f'127.0.0.1:{self.server.server_port}',f'localhost:{self.server.server_port}'):
                self.send_error(403); return
            try:
                if route.path=='/':
                    body = (ROOT/'host/memgov-studio/web/index.html').read_text(encoding='utf-8').replace('<html lang="en">', '<html lang="en" data-view="benchmark">').encode('utf-8')
                    mime = 'text/html; charset=utf-8'
                elif route.path=='/benchmark.js':
                    body = (ROOT/'host/memgov-studio/web/benchmark.js').read_bytes()
                    mime = 'text/javascript; charset=utf-8'
                elif route.path=='/api/state':
                    selected = parse_qs(route.query).get('job',[None])[0]
                    body = json.dumps(dashboard.snapshot(selected),ensure_ascii=False,allow_nan=False).encode('utf-8')
                    mime = 'application/json; charset=utf-8'
                elif route.path=='/report.html':
                    experiment = read_json(dashboard.run/'experiment.json')
                    module = analysis_for(experiment)
                    body = module.render(module.aggregate(experiment),experiment).encode('utf-8')
                    mime = 'text/html; charset=utf-8'
                else:
                    self.send_error(404); return
            except (OSError,ValueError,KeyError,TypeError):
                self.send_error(503,'Recording not available'); return
            self.server.last_request = time.monotonic()
            self.send_response(200)
            self.send_header('Content-Type',mime)
            self.send_header('Content-Length',str(len(body)))
            self.send_header('Cache-Control','no-store')
            self.send_header('X-Content-Type-Options','nosniff')
            self.end_headers()
            try:
                self.wfile.write(body)
            except (BrokenPipeError,ConnectionResetError):
                pass
    server = ThreadingHTTPServer(('127.0.0.1',port),Handler)
    server.timeout = 1
    server.last_request = time.monotonic()
    return server
