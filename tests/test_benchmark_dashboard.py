import json
from pathlib import Path
import sys
import tempfile
import threading
import unittest
from urllib.error import HTTPError
from urllib.request import Request, urlopen

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'host'))
import benchmark_dashboard as ui
from recording_io import atomic_replace
from test_policy_benchmark import experiment, sample
from test_multi_benchmark import experiment as multi_experiment
from test_multi_advisor import multi_sample


class DashboardTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.run = Path(self.temp.name)
        self.e = experiment()
        for job in self.e['jobs']:
            job['config']['requests']=1000
            (self.run/job['id']/'control').mkdir(parents=True)
        self.write(self.run/'experiment.json',self.e)
        self.d = ui.Dashboard(self.run)

    def write(self,path,value):
        path.write_text(json.dumps(value),encoding='utf-8')

    def test_work_completed_after_recovery_is_not_valid_policy_comparison(self):
        self.e['jobs'][1]['stats']['rollbacks']=1
        self.write(self.run/'experiment.json',self.e)
        s = self.d.snapshot('pair-01-solver')
        self.assertEqual(s['complete_pairs'],2)
        self.assertEqual(s['jobs'][1]['status'],'complete')
        self.assertEqual(s['notices'][0]['kind'],'recovery')
        self.assertEqual(s['excluded_pairs'][0]['reason'],'control_recovery_during_run')

    def test_live_counters_do_not_confuse_valid_api_response_with_applied_ai(self):
        self.e['status']='running'
        self.e['active_job']='pair-01-hybrid'
        job = self.e['jobs'][2]
        job['status']='running'
        job.pop('api'); job.pop('stats'); job.pop('metrics')
        self.write(self.run/'experiment.json',self.e)
        path = self.run/job['id']/'control'
        self.write(path/'status.json',{'finished':False,'phase':'solver','requests':1,
                   'stats':{'ai_confirmed':0,'api_validated':1,'ai_rejected':1,'rollbacks':0},
                   'sample':{'t_ns':1000,'control':{'mode':'solver','lease':True}}})
        (path/'api-01').mkdir()
        self.write(path/'api-01/report.json',{'usage':{'input_tokens':20,'output_tokens':5,'total_tokens':25}})
        s = self.d.snapshot()
        self.assertTrue(s['running'])
        self.assertFalse(s['stale'])
        self.assertEqual(s['totals']['ai_confirmed'],0)
        self.assertEqual(s['totals']['tokens'],45)

    def test_stale_live_sample_and_saved_run_are_distinct(self):
        self.e.update(status='running',active_job='pair-01-solver')
        self.e['jobs'][1]['status']='running'
        self.write(self.run/'experiment.json',self.e)
        path = self.run/'pair-01-solver/control/status.json'
        self.write(path,{'finished':False})
        d = ui.Dashboard(self.run,clock=lambda:path.stat().st_mtime+10)
        self.assertTrue(d.snapshot()['stale'])
        self.write(path,{'finished':True})
        self.assertFalse(d.snapshot()['stale'])

    def test_rewritten_status_does_not_make_an_unchanged_guest_sample_fresh(self):
        self.e.update(status='running',active_job='pair-01-solver')
        self.e['jobs'][1]['status']='running'
        self.write(self.run/'experiment.json',self.e)
        path = self.run/'pair-01-solver/control/status.json'
        status = {'finished':False,'sample':{'t_ns':1000}}
        self.write(path,status)
        now = [path.stat().st_mtime]
        d = ui.Dashboard(self.run,clock=lambda:now[0])
        self.assertFalse(d.snapshot()['stale'])
        now[0] += 10
        self.write(path,status)
        self.assertTrue(d.snapshot()['stale'])

    def test_trace_waits_for_partial_line_and_does_not_duplicate_points(self):
        path = self.run/'stream.ndjson'
        first,second = sample(1),sample(2)
        first['procs'][0]['name']=second['procs'][0]['name']='memory_workload'
        data = json.dumps(first)+'\n'+json.dumps(second)
        path.write_text(data)
        trace = ui.Trace(); trace.update(path)
        self.assertEqual(len(trace.points),1)
        trace.update(path)
        self.assertEqual(len(trace.points),1)
        with path.open('a') as f: f.write('\n')
        trace.update(path)
        self.assertEqual(len(trace.points),2)
        self.assertEqual(trace.points[0]['private_mib'],5)
        self.assertEqual(trace.points[0]['guest_mib'],10)

    def test_missing_workload_is_not_a_fake_zero_memory_measurement(self):
        point = sample(1); point['procs']=[]
        path = self.run/'stream.ndjson'; path.write_text(json.dumps(point)+'\n')
        trace = ui.Trace();trace.update(path)
        self.assertIsNone(trace.points[0]['private_mib'])

    def test_dashboard_reads_without_mutating_recordings(self):
        before = {p.relative_to(self.run):p.read_bytes() for p in self.run.rglob('*') if p.is_file()}
        self.d.snapshot()
        after = {p.relative_to(self.run):p.read_bytes() for p in self.run.rglob('*') if p.is_file()}
        self.assertEqual(before,after)
        with self.assertRaises(ValueError): self.d.snapshot('../../secret')

    def test_multi_app_recording_uses_same_view_and_keeps_per_app_metrics(self):
        recording = multi_experiment()
        self.write(self.run/'experiment.json', recording)
        folder = self.run/recording['jobs'][0]['id']
        folder.mkdir()
        point = multi_sample(10**9)
        (folder/'stream.ndjson').write_text(json.dumps(point)+'\n')
        snapshot = self.d.snapshot(recording['jobs'][0]['id'])
        self.assertEqual(snapshot['apps'], 'multi')
        self.assertEqual(snapshot['complete_pairs'], 3)
        self.assertEqual(snapshot['completed_requests'], 9000)
        self.assertEqual(set(snapshot['application_metrics']), set(ui.APPS))
        self.assertEqual(snapshot['points'][0]['private_mib'], sum(p['private'] for p in point['procs'])/ui.analysis.MIB)
        self.assertIsNone(snapshot['p99_us'])  # no invented aggregate of three percentiles

    def test_multi_app_trace_does_not_show_partial_cohort_as_memory_saving(self):
        point = multi_sample(10**9)
        point['procs'].pop()
        path = self.run/'stream.ndjson'
        path.write_text(json.dumps(point)+'\n')
        trace = ui.Trace(multi=True)
        trace.update(path)
        self.assertIsNone(trace.points[0]['private_mib'])

    def test_open_viewer_cannot_block_controller_atomic_status_replacement(self):
        path = self.run/'status.json'
        temporary = self.run/'status.json.tmp'
        self.write(path,{'generation':1})
        with ui.open_recording(path) as reader:
            self.write(temporary,{'generation':2})
            atomic_replace(temporary,path)
            self.assertEqual(json.load(reader),{'generation':1})
            self.assertEqual(ui.read_json(path),{'generation':2})

    def test_local_server_exposes_only_dashboard_and_measurements(self):
        self.e['jobs'][1]['stats']['rollbacks']=1
        self.write(self.run/'experiment.json',self.e)
        server = ui.make_server(self.d)
        thread = threading.Thread(target=server.serve_forever,kwargs={'poll_interval':.01})
        thread.start()
        try:
            base = f'http://127.0.0.1:{server.server_port}'
            with urlopen(base+'/',timeout=3) as response:
                page = response.read().decode('utf-8')
                self.assertIn('data-view="benchmark"',page)
                self.assertIn('/benchmark.js',page)
                self.assertIn('memgov studio',page)
            with urlopen(base+'/benchmark.js',timeout=3) as response:
                self.assertIn('Matched policy comparisons',response.read().decode('utf-8'))
            with urlopen(base+'/api/state',timeout=3) as response:
                self.assertEqual(response.headers['Cache-Control'],'no-store')
                data = json.load(response)
                self.assertTrue(data['read_only'])
                self.assertEqual(data['totals']['ai_confirmed'],0)
                self.assertEqual(data['complete_pairs'],2)
            with urlopen(base+'/report.html',timeout=3) as response:
                report = response.read().decode('utf-8')
                self.assertIn('Valid matched groups: 2 / 3',report)
                self.assertIn('control_recovery_during_run',report)
            self.assertFalse((self.run/'report.html').exists())
            for route in ('/.env','/experiment.json','/../secret'):
                with self.assertRaises(HTTPError) as error: urlopen(base+route,timeout=3)
                self.assertEqual(error.exception.code,404)
            with self.assertRaises(HTTPError) as error:
                urlopen(Request(base+'/api/state',headers={'Host':'external.example'}),timeout=3)
            self.assertEqual(error.exception.code,403)
        finally:
            server.shutdown();server.server_close();thread.join()


if __name__=='__main__':
    unittest.main()
