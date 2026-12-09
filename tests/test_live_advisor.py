import copy
import json
from pathlib import Path
import sys
import tempfile
import time
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'host'))
import advisor_contract as contract
from live_advisor import Controller, Worker, acceptance, fresh_candidate, command_for, stream_sequence
from recording_io import open_recording


def sample(t=10_000_000_000):
    return {'type':'sample','t_ns':t,'governor_start_ns':123,'dry_run':False,
            'total':512*1048576,'free':400*1048576,'level':'ok',
            'tiers':{'normal':900,'background':750},
            'control':{'lease':False,'holder':'','mode':'rules'},
            'procs':[{'pid':2,'start_ns':44,'name':'cache','class':'normal','protected':0,
                      'private':8*1048576,'cap':0,'cap_reason':'none'}]}


class LiveTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.exe = Path(self.tmp.name)/'evaluator'
        self.exe.write_bytes(b'fixed evaluator')
        self.now, self.sent = 100., []
        self.c = Controller(self.sent.append, Path(self.tmp.name)/'out', evaluator=self.exe, clock=lambda:self.now)
        self.c.start = {'type':'event','kind':'start','config':{'tiers':{'normal':900,'background':750}}}
        self.c.ingest(sample())
        self.obs = contract.load(ROOT/'tests/fixtures/advisor-observation.json')
        self.obs['models'] = []
        self.snap = {'observation':self.obs}
        self.plan = {'tier_normal':950,'tier_background':850,'caps':[]}

    def health(self, failures=0,p99=100,rps=50000,requests=10):
        self.c.ingest({'type':'event','kind':'report','pid':2,'items':{'health':1,'requests':requests,
                       'failures':failures,'p99_us':p99,'rps_milli':rps}})

    def prime(self):
        for n in range(1,6):
            self.health(requests=n*10)

    def confirm(self, mode='solver'):
        self.prime()
        self.assertTrue(self.c.apply(self.plan,self.snap,mode))
        s = sample(10_100_000_000)
        s['tiers'] = {'normal':950,'background':850}
        s['control'] = {'lease':True,'holder':'ai-live','mode':mode}
        self.c.ingest(s)
        self.assertIsNotNone(self.c.pending)
        self.c.ingest({'type':'reply','cmd':'live-plan','request_id':self.c.pending['id'],'result':0,'applied':True})
        self.assertIsNone(self.c.pending)

    def test_requires_reply_and_new_readback(self):
        self.confirm()
        self.assertEqual(self.c.stats['solver_confirmed'],1)

    def test_api_wait_does_not_block_heartbeat(self):
        self.confirm()
        self.c.advisor.thread = object()  # an outstanding API request
        self.now += .9
        self.c.next_solver = self.now+10
        self.c.tick()
        self.assertTrue(self.sent[-1].startswith('lease 3000'))
        self.assertEqual(self.c.phase,'solver')

    def test_timeout_and_stale_readback_release_lease(self):
        self.c.apply(self.plan,self.snap,'solver')
        self.now += 2.1
        self.c.tick()
        self.assertIn('lease 0 holder=ai-live mode=rules',self.sent)
        self.assertIsNone(self.c.pending)
        self.assertFalse(self.c.lease_wanted)

    def test_regression_rolls_back_then_requires_target_confirmation(self):
        self.confirm('advisor')
        self.health(failures=1,requests=60)
        self.assertEqual(self.c.phase,'restoring_rules')
        self.c.ingest(sample(11_000_000_000))
        self.assertEqual(self.c.phase,'rules')
        self.assertTrue(any(e['event']=='rollback_confirmed' for e in self.c.events))

    def test_latency_needs_three_windows_and_recovery_resets_count(self):
        self.confirm('advisor')
        self.health(p99=900,requests=60)
        self.health(p99=900,requests=70)
        self.assertIsNotNone(self.c.trial)
        self.health(p99=100,requests=80)
        for n in (90,100,110): self.health(p99=900,requests=n)
        self.assertIsNone(self.c.trial)
        self.assertEqual(self.c.reason,'latency_or_throughput_regression')

    def test_missing_health_prevents_ai_application(self):
        self.assertFalse(self.c.apply(self.plan,self.snap,'advisor'))
        self.assertEqual(self.sent,[])

    def test_insufficient_measured_reserve_defers_without_replacing_lease(self):
        self.confirm()
        self.c.sample['free']=self.obs['reserve']-1
        sent=list(self.sent)
        self.assertFalse(self.c.apply(self.plan,self.snap,'solver'))
        self.assertEqual(self.sent,sent)
        self.assertTrue(self.c.lease_wanted)
        self.assertEqual(self.c.stats['rollbacks'],0)
        self.assertEqual(self.c.events[-1]['event'],'policy_deferred')

    def test_critical_level_cannot_start_a_new_policy(self):
        self.c.sample['level']='critical'
        self.assertFalse(self.c.apply(self.plan,self.snap,'solver'))
        self.assertEqual(self.sent,[])

    def test_process_reuse_invalidates_health_and_trial(self):
        self.confirm('advisor')
        s = sample(11_000_000_000); s['procs'][0]['start_ns']=55
        self.c.ingest(s)
        self.assertIsNone(self.c.trial)
        self.assertFalse(self.c.healthy())

    def test_never_release_another_controllers_lease(self):
        s=sample(11_000_000_000); s['control']={'lease':True,'holder':'studio','mode':'solver'}
        self.c.ingest(s)
        self.c.close()
        self.assertEqual(self.sent,[])

    def test_enforcement_error_triggers_fallback(self):
        self.confirm()
        self.c.ingest({'type':'decision','error':'Operation not permitted'})
        self.assertEqual(self.c.reason,'target_enforcement_failed')
        self.assertTrue(self.sent[-1].startswith('lease 0'))

    def test_freshness_and_identity_guards(self):
        a=sample(); b=copy.deepcopy(a)
        self.assertIsNone(fresh_candidate(a,b,4))
        self.assertEqual(fresh_candidate(a,b,16),'candidate_expired')
        b['procs'][0]['start_ns']+=1
        self.assertEqual(fresh_candidate(a,b,1),'process_identity_changed')
        b=copy.deepcopy(a); b['procs'][0]['cap']=9*1048576; b['procs'][0]['cap_reason']='pressure'
        self.assertEqual(fresh_candidate(a,b,1),'cap_ownership_changed')
        b=copy.deepcopy(a); b['free']=200*1048576
        self.assertEqual(fresh_candidate(a,b,1),'pressure_changed')

    def test_tie_small_gain_and_service_tradeoff_never_promote(self):
        metric={'min_free_bytes':100,'deficit_mib_s':[0,0,0],'budget_mib_s':[0,0,0]}
        s={'meaningful_predicted_improvement':False,'solver':copy.deepcopy(metric),'ai':copy.deepcopy(metric)}
        self.assertEqual(acceptance(s),'no_meaningful_improvement')
        s['meaningful_predicted_improvement']=True
        self.assertIsNone(acceptance(s))
        s['ai']['deficit_mib_s'][1]=1
        self.assertEqual(acceptance(s),'worse_predicted_service')

    def test_commands_have_current_identity_no_explanation_or_shell(self):
        p=copy.deepcopy(self.plan); p['caps']=[{'pid':2,'cap':12*1048576}]
        self.assertIn('2:44:0:12582912:1',command_for(p,sample(),128*1048576))
        p['caps'][0]['cap']=4*1048576
        with self.assertRaises(ValueError): command_for(p,sample(),128*1048576)
        p['caps'][0]['cap']=12*1048576
        s=sample(); s['procs'][0]['cap']=16*1048576; s['procs'][0]['cap_reason']='budget'
        with self.assertRaises(ValueError): command_for(p,s,128*1048576)

    def test_worker_never_starts_second_pending_job(self):
        import threading
        release=threading.Event()
        w=Worker()
        self.assertTrue(w.start(lambda:release.wait(1),{},self.now))
        self.assertFalse(w.start(lambda:7,{},self.now))
        release.set(); w.thread.join(1)
        self.assertEqual(w.take(),(True,True))
        self.assertFalse(w.busy())

    def test_old_reply_cannot_confirm_new_command(self):
        self.c.apply(self.plan,self.snap,'solver')
        self.c.ingest({'type':'reply','cmd':'live-plan','request_id':999,'result':0,'applied':True})
        self.assertFalse(self.c.pending['ack'])

    def test_lost_telemetry_stops_renewal(self):
        self.confirm()
        self.c.ingest({'type':'event','kind':'report','seq':20})
        self.c.ingest({'type':'event','kind':'report','seq':22})
        self.assertFalse(self.c.enabled)
        self.assertFalse(self.c.lease_wanted)
        self.assertEqual(self.c.reason,'telemetry_sequence_gap')

    def test_hello_cursor_is_not_a_stream_record_before_backlog(self):
        self.c.ingest({'type':'hello','version':4,'seq':15})
        self.assertIsNone(self.c.last_seq)
        self.c.ingest({'type':'event','kind':'report','seq':1})
        self.c.ingest({'type':'hello','version':4,'seq':22})
        self.c.ingest({'type':'event','kind':'report','seq':2})
        self.assertEqual(self.c.last_seq,2)
        self.assertTrue(self.c.enabled)
        self.assertEqual(self.c.stats['rollbacks'],0)
        self.assertEqual(stream_sequence({'type':'decision','seq':3}),3)
        self.assertIsNone(stream_sequence({'type':'reply','seq':100}))

    def test_viewer_read_does_not_interrupt_live_status_publication(self):
        self.c.view()
        path = self.c.out/'status.json'
        with open_recording(path) as reader:
            previous = json.load(reader)
            self.c.reason = 'new live state'
            self.c.view()
            self.assertNotEqual(previous['reason'],self.c.reason)
            self.assertEqual(json.loads(path.read_text())['reason'],self.c.reason)
        self.assertTrue(self.c.enabled)

    def test_overflow_still_disables_control_even_with_contiguous_sequence(self):
        self.c.ingest({'type':'event','kind':'report','seq':1})
        self.c.ingest({'type':'overflow','seq':2,'lost':'sample'})
        self.assertFalse(self.c.enabled)
        self.assertEqual(self.c.reason,'telemetry_overflow')

    def test_unexpected_lease_loss_clears_trial_instead_of_reasserting_ai(self):
        self.confirm('advisor')
        self.c.ingest(sample(11_000_000_000))
        self.assertIsNone(self.c.trial)
        self.assertFalse(self.c.lease_wanted)
        self.assertTrue(any(e.get('reason')=='target_lease_lost' for e in self.c.events))

    def judged(self, gain, generation=None):
        self.prime()
        metric={'min_free_bytes':200*1048576,'deficit_mib_s':[0,0,0],'budget_mib_s':[0,0,0]}
        score={'meaningful_predicted_improvement':gain,'solver':metric,'ai':copy.deepcopy(metric)}
        self.c.judge.context={'candidate':{'origin':sample(),'started':self.now-2,'plan':self.plan},
                              'snapshot':self.snap,'prepared_at':self.now,
                              'generation':self.c.generation if generation is None else generation}
        self.c.judge.thread=object()
        self.c.judge.results.put((True,score))
        self.c.next_solver=self.now+10
        self.c.tick()

    def test_validated_gain_enters_trial_only_after_readback(self):
        self.judged(True)
        self.assertEqual(self.c.pending['mode'],'advisor')
        self.assertIsNone(self.c.trial)
        self.assertEqual(self.c.stats['ai_confirmed'],0)

    def test_tie_keeps_solver_without_policy_write(self):
        self.judged(False)
        self.assertEqual(self.sent,[])
        self.assertEqual(self.c.events[-1]['reason'],'no_meaningful_improvement')

    def test_changed_generation_rejects_even_good_score(self):
        self.judged(True,generation=999)
        self.assertEqual(self.sent,[])
        self.assertEqual(self.c.events[-1]['reason'],'evaluation_stale')


if __name__=='__main__':
    unittest.main()
