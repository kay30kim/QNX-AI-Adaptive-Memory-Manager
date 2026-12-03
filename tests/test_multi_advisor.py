import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT/'host'))
import advisor_contract as contract
from multi_advisor import APPS, MultiController, members
from test_live_advisor import sample


def multi_sample(t=10_000_000_000):
    s = sample(t)
    base = s['procs'][0]
    s['procs'] = [{**base, 'pid':i+2, 'start_ns':44+i, 'name':name, 'class':cls,
                   'protected':int(cls=='critical')} for i,(name,cls) in enumerate(APPS.items())]
    return s


class MultiTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.out = Path(self.tmp.name)
        exe = self.out/'evaluator'; exe.write_bytes(b'test')
        self.now, self.sent = 100., []
        self.c = MultiController(self.sent.append, self.out, evaluator=exe, clock=lambda:self.now)
        self.c.start = {'type':'event','kind':'start','config':{'tiers':{'normal':900,'background':750}}}
        self.c.ingest(multi_sample())
        obs = contract.load(ROOT/'tests/fixtures/advisor-observation.json')
        model = obs['models'][1]
        obs['models'] = [{**model, 'pid':p['pid'], 'name':p['name'], 'class':p['class'],
                          'current':p['private']} for p in self.c.sample['procs']]
        self.snapshot = {'observation':obs, 'samples':[copy.deepcopy(self.c.sample)]}
        self.plan = {'tier_normal':925, 'tier_background':800, 'caps':[{'pid':3,'cap':12*1048576}, {'pid':4,'cap':12*1048576}]}

    def report(self, pid, requests=120, failures=0, p99=100, rps=50000):
        self.c.ingest({'type':'event','kind':'report','pid':pid,'items':{'health':1,'requests':requests,
            'failures':failures,'p99_us':p99,'rps_milli':rps,'cache_capacity':8*1048576}})

    def prime(self, pids=(2,3,4)):
        for pid in pids:
            for n in range(1,6): self.report(pid, requests=n*20)

    def confirmed(self, mode='solver'):
        self.prime()
        self.assertTrue(self.c.apply(self.plan, self.snapshot, mode))
        s = multi_sample(11_000_000_000)
        s['tiers'] = {'normal':925,'background':800}
        s['control'] = {'lease':True,'holder':'ai-live','mode':mode}
        for p in s['procs'][1:]: p.update(cap=12*1048576, cap_reason='remote')
        self.c.ingest(s)
        self.c.ingest({'type':'reply','cmd':'live-plan','request_id':self.c.pending['id'],'result':0,'applied':True})
        self.assertIsNone(self.c.pending)

    def test_critical_health_is_required_for_solver_and_ai(self):
        self.prime((3,4))
        for mode in ('solver','advisor'):
            self.assertFalse(self.c.apply(self.plan,self.snapshot,mode))
        self.assertFalse(self.sent)

    def test_duplicate_missing_class_and_unexpected_app_block_cohort(self):
        for alteration in ('duplicate','missing','class','outside'):
            s = multi_sample()
            if alteration=='duplicate': s['procs'].append(copy.deepcopy(s['procs'][0]))
            if alteration=='missing': s['procs'].pop()
            if alteration=='class': s['procs'][0]['class']='normal'
            if alteration=='outside': s['procs'].append({**s['procs'][1], 'pid':99, 'name':'unexpected'})
            self.assertIsNone(members(s))

    def test_all_models_and_current_identities_required(self):
        self.prime()
        snap = copy.deepcopy(self.snapshot); snap['observation']['models'].pop(0)
        self.assertFalse(self.c.apply(self.plan,snap,'solver'))
        snap = copy.deepcopy(self.snapshot); snap['samples'][-1]['procs'][0]['start_ns']+=1
        self.assertFalse(self.c.apply(self.plan,snap,'solver'))
        self.assertFalse(self.sent)

    def test_one_cap_readback_is_not_joint_confirmation(self):
        self.prime()
        self.c.apply(self.plan,self.snapshot,'solver')
        s = multi_sample(11_000_000_000)
        s['tiers'] = {'normal':925,'background':800}
        s['control'] = {'lease':True,'holder':'ai-live','mode':'solver'}
        s['procs'][1]['cap']=12*1048576
        self.c.ingest(s)
        self.c.ingest({'type':'reply','cmd':'live-plan','request_id':self.c.pending['id'],'result':0,'applied':True})
        self.assertIsNotNone(self.c.pending)
        self.assertEqual(self.c.stats['solver_confirmed'],0)

    def test_wrong_mode_cannot_confirm(self):
        self.prime(); self.c.apply(self.plan,self.snapshot,'solver')
        s = multi_sample(11_000_000_000); s['tiers']={'normal':925,'background':800}
        s['control']={'lease':True,'holder':'ai-live','mode':'advisor'}
        for p in s['procs'][1:]: p['cap']=12*1048576
        self.c.ingest(s)
        self.c.ingest({'type':'reply','cmd':'live-plan','request_id':self.c.pending['id'],'result':0,'applied':True})
        self.assertEqual(self.c.stats['solver_confirmed'],0)

    def test_protected_critical_restart_stops_whole_cohort(self):
        self.confirmed()
        s=copy.deepcopy(self.c.sample); s['t_ns']+=1; s['procs'][0]['start_ns']+=1
        self.c.ingest(s)
        self.assertEqual(self.c.reason,'application_cohort_changed')
        self.assertFalse(self.c.enabled)
        self.assertEqual(self.sent[-1],'lease 0 holder=ai-live mode=rules')

    def test_critical_failure_releases_both_caps(self):
        self.confirmed('advisor')
        self.report(2, failures=1)
        self.assertFalse(self.c.lease_wanted)
        self.assertIsNone(self.c.trial)
        self.assertEqual(self.sent[-1],'lease 0 holder=ai-live mode=rules')
        self.c.ingest(multi_sample(12_000_000_000))
        self.assertEqual(self.c.phase,'rules')

    def test_ai_service_guard_counts_distinct_reports(self):
        self.confirmed('advisor')
        for _ in range(5): self.report(4, requests=120, p99=900)
        self.assertTrue(self.c.lease_wanted)
        self.report(4, requests=130, p99=900)
        self.report(4, requests=140, p99=900)
        self.assertEqual(self.c.reason,'latency_or_throughput_regression')
        self.assertFalse(self.c.enabled)

    def test_solver_failure_still_releases_whole_lease(self):
        self.confirmed()
        self.report(2, failures=1)
        self.c.tick()
        self.assertEqual(self.c.reason,'application_health_missing_or_failed')
        self.assertFalse(self.c.enabled)
        self.assertEqual(self.sent[-1],'lease 0 holder=ai-live mode=rules')

    def test_one_stale_app_stops_heartbeat(self):
        self.confirmed(); self.now += 1.9
        self.report(3); self.report(4)
        self.now += .2
        s=copy.deepcopy(self.c.sample); s['t_ns']+=1
        self.c.ingest(s); self.c.tick()
        self.assertEqual(self.c.reason,'application_health_missing_or_failed')
        self.assertFalse(self.c.lease_wanted)

    def test_normal_shutdown_does_not_count_expected_app_exit_as_fault(self):
        self.confirmed('advisor'); self.c.close()
        s=multi_sample(12_000_000_000); s['procs']=[]
        self.c.ingest(s)
        self.assertEqual(self.c.stats['rollbacks'],0)
        self.c.view()
        self.assertFalse(json.loads((self.out/'status.json').read_text())['finished'])
        self.c.observing=False; self.c.view()
        status=json.loads((self.out/'status.json').read_text())
        self.assertTrue(status['finished'])
        self.assertEqual(len(status['apps']),3)
        self.assertFalse(any(a['fresh'] for a in status['apps']))
        self.assertIn('마지막 관측값', (self.out/'status.html').read_text(encoding='utf-8'))

    def test_critical_cap_is_never_accepted(self):
        self.prime()
        p=copy.deepcopy(self.plan); p['caps'].append({'pid':2,'cap':12*1048576})
        with self.assertRaises(ValueError): self.c.apply(p,self.snapshot,'advisor')
        self.assertFalse(self.sent)

    def test_invalid_cache_health_blocks_control_without_breaking_view(self):
        self.prime()
        self.c.health[2]['cache_capacity'] = 'invalid'
        self.assertFalse(self.c.healthy())
        self.assertFalse(self.c.apply(self.plan,self.snapshot,'solver'))
        self.c.view()
        self.assertFalse(self.sent)


if __name__=='__main__':
    unittest.main()
