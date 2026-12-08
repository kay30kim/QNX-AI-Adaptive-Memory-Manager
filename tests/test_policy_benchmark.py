import copy
from pathlib import Path
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'host'))
import policy_benchmark as b


def experiment():
    jobs = b.plan(3)
    for j in jobs:
        j.update(status='complete', config={'seed':j['seed']}, inputs_sha256={'binary':'fixed'},
                 metrics={**{k:100. for k in b.METRICS}, 'completed':1000,'sequence_hash':'input',
                          'result_checksum':'output','policy_exposure_seconds':{'advisor':0}},
                 stats={'ai_confirmed':0,'rollbacks':0},
                 api={'requests':int(j['mode']=='hybrid'),'usage_known_requests':int(j['mode']=='hybrid'),
                      'usage_unknown_requests':0,'total_tokens':10 if j['mode']=='hybrid' else 0})
    return {'status':'complete','modes':b.MODES,'repeats':3,'jobs':jobs,
            'thresholds':{'memory_reduction_percent':5,'p99_regression_percent':5,'throughput_regression_percent':5}}


def sample(t, used=10, private=5):
    return {'type':'sample','t_ns':int(t*1e9),'governor_start_ns':123,'dry_run':False,
            'total':100*b.MIB,'free':(100-used)*b.MIB,'control':{'mode':'solver'},
            'procs':[{'name':'memory_workload','pid':5,'start_ns':2,'private':private*b.MIB}]}


class BenchmarkTests(unittest.TestCase):
    def test_counterbalanced_order_and_same_seed_within_pairs(self):
        p = b.plan(3)
        self.assertEqual([j['mode'] for j in p],['rules','solver','hybrid','solver','hybrid','rules','hybrid','rules','solver'])
        for i in range(3):
            self.assertEqual({j['seed'] for j in p[i*3:i*3+3]},{42+i})
        self.assertNotIn('hybrid',[j['mode'] for j in b.plan(3,modes=b.MODES[:2])])

    def test_complete_pairs_and_no_ai_application_cannot_claim_benefit(self):
        e = experiment()
        for j in e['jobs']:
            if j['mode']=='hybrid': j['metrics']['private_mean_mib']=10
        r = b.aggregate(e)
        self.assertEqual(r['complete_pairs'],3)
        self.assertEqual(r['api']['requests'],3)
        self.assertEqual(r['verdict'],'ai_not_applied_no_ai_savings_demonstrated')
        self.assertFalse(r['descriptive_screen_passed'])

    def test_incomplete_or_wrong_checksum_excludes_whole_pair(self):
        for mutation in ('status','result_checksum','sequence_hash','completed','config','inputs_sha256'):
            with self.subTest(mutation=mutation):
                e = experiment()
                if mutation=='status': e['jobs'][0]['status']='failed'
                elif mutation in ('config','inputs_sha256'): e['jobs'][0][mutation]={}
                else: e['jobs'][0]['metrics'][mutation]='different'
                r = b.aggregate(e)
                self.assertEqual(r['complete_pairs'],2)
                self.assertTrue(all(g['metrics']['private_mean_mib']['n']==2 for g in r['groups']))
                self.assertEqual(r['verdict'],'incomplete_evidence')

    def test_zero_reference_is_not_division_by_zero_or_infinity(self):
        e = experiment()
        e['jobs'][0]['metrics']['payload_peak_mib']=0
        r = b.aggregate(e)
        self.assertIsNone(r['paired_changes'][0]['change_percent']['payload_peak_mib'])

    def test_usage_missing_from_failed_request_is_unknown_not_free(self):
        result = b.usage_summary([{'status':'rejected','elapsed_ms':12000}],1)
        self.assertEqual(result['usage_unknown_requests'],1)
        self.assertIsNone(result['usd'])
        result = b.usage_summary([{'usage':{'input_tokens':50,'output_tokens':20,'total_tokens':70}}],2)
        self.assertEqual(result['total_tokens'],70)
        self.assertEqual(result['usage_unknown_requests'],1)

    def test_descriptive_screen_requires_applied_observed_repeated_tradeoff(self):
        e = experiment()
        for j in e['jobs']:
            if j['mode']=='hybrid':
                j['stats']['ai_confirmed']=1
                j['stats']['ai_trials_completed']=1
                j['metrics']['policy_exposure_seconds']['advisor']=20
                j['metrics']['private_mean_mib']=90
        self.assertTrue(b.aggregate(e)['descriptive_screen_passed'])
        for mode in b.MODES:
            changed = copy.deepcopy(e)
            job = next(j for j in changed['jobs'] if j['mode'] == mode)
            job['metrics'].update(allocation_failures=1, recovered_allocations=1, request_failures=0)
            self.assertEqual(b.aggregate(changed)['complete_pairs'], 3)
            self.assertFalse(b.aggregate(changed)['descriptive_screen_passed'])
        for field in ('latency','throughput','rollback','exposure','unfinished_trial'):
            changed = copy.deepcopy(e)
            j = next(j for j in changed['jobs'] if j['mode']=='hybrid')
            if field=='latency': j['metrics']['latency_p99_us']=106
            if field=='throughput': j['metrics']['throughput_rps']=94
            if field=='rollback': j['stats']['rollbacks']=1
            if field=='exposure': j['metrics']['policy_exposure_seconds']['advisor']=1
            if field=='unfinished_trial': j['stats']['ai_trials_completed']=0
            self.assertFalse(b.aggregate(changed)['descriptive_screen_passed'])

    def test_private_ram_is_separate_from_guest_ram_and_time_weighted(self):
        rows = [sample(t,10+t,5+t) for t in (0,1,2,3,4,5,6,7,8,9,10)]
        # Irregular extra sample must not bias a time-weighted mean.
        rows.insert(1,sample(.1,10.1,5.1))
        m = b.memory_metrics(rows,10)
        self.assertAlmostEqual(m['guest_used_mean_mib'],15)
        self.assertAlmostEqual(m['private_mean_mib'],10)
        self.assertEqual(m['private_peak_mib'],15)
        self.assertAlmostEqual(m['policy_exposure_seconds']['solver'],10)

    def test_boot_shutdown_samples_are_excluded(self):
        boot, after = sample(-1,99),sample(11,99)
        boot['procs']=after['procs']=[]
        m = b.memory_metrics([boot]+[sample(t) for t in range(11)]+[after],10)
        self.assertEqual(m['guest_used_peak_mib'],10)

    def test_rejects_sparse_time_pid_reuse_and_unenforced_samples(self):
        for case in ('coverage','gap','pid','dry_run','time'):
            rows = [sample(t) for t in range(11)]
            if case=='coverage': rows=rows[:7]
            if case=='gap': rows=rows[:3]+rows[6:]
            if case=='pid': rows[5]['procs'][0]['start_ns']=3
            if case=='dry_run': rows[5]['dry_run']=True
            if case=='time': rows[5]['t_ns']=rows[4]['t_ns']
            with self.subTest(case=case), self.assertRaises(ValueError):
                b.memory_metrics(rows,10)

    def test_workload_summary_requires_complete_connected_matching_result(self):
        cfg = dict(seed=42,requests=100,keys=128,bytes=65536,interval_ms=20,pattern='steady',cache_bytes=8388608)
        log = '''@@CACHE state=complete connected=1 requested=8388608 capacity=8388608 peak=65536 completed=100 sequence=0123456789abcdef checksum=123
memgov_cache updates=1 connected=1 disconnects=0 released_bytes=0
mode=cache pattern=steady seed=42 requests=100 keys=128 bytes=65536 interval_ms=20
sequence_hash=0123456789abcdef completed=100 allocations=20 result_checksum=123
elapsed_seconds=2.1 (includes pacing)
run_id=run status=complete allocation_failures=0
latency_p99_us=543.1 throughput_rps=47.6
pool_hits=0 post_cleanup_owned_bytes=0
cache_hits=80 cache_misses=20'''
        m = b.workload_summary(log,cfg)
        self.assertEqual(m['latency_p99_us'],543.1)
        self.assertEqual(m['cache_hit_ratio'],.8)
        diagnostic = log.replace('connected=1','connected=0')+'\nmemgov_cache failure_stage=policy error=260 rpc_timeout_ms=100'
        with self.assertRaisesRegex(ValueError,'stage=policy, error=260'):
            b.workload_summary(diagnostic,cfg)
        for a,z in [('completed=100','completed=90'),('checksum=123','checksum=456'),
                    ('connected=1','connected=0'),('allocation_failures=0','allocation_failures=1'),
                    ('elapsed_seconds=2.1','elapsed_seconds=nan')]:
            with self.subTest(a=a),self.assertRaises(ValueError):
                b.workload_summary(log.replace(a,z,1),cfg)

        recovered_log = log.replace('allocation_failures=0',
            'allocation_failures=2 recovered_allocations=2 request_failures=0')
        recovered = b.workload_summary(recovered_log, cfg)
        self.assertEqual(recovered['allocation_failures'], 2)
        self.assertEqual(recovered['recovered_allocations'], 2)
        self.assertEqual(recovered['request_failures'], 0)
        self.assertNotIn('recovered_allocations', m)  # Historical replay stays exact.
        for before, after in (
                ('recovered_allocations=2', 'recovered_allocations=1'),
                ('recovered_allocations=2', 'recovered_allocations=3'),
                ('request_failures=0', 'request_failures=1'),
                (' request_failures=0', ''),
                (' recovered_allocations=2', ''),
                ('post_cleanup_owned_bytes=0', 'post_cleanup_owned_bytes=65536'),
                ('checksum=123', 'checksum=456'),
                ('completed=100', 'completed=99')):
            with self.subTest(before=before, after=after), self.assertRaises(ValueError):
                b.workload_summary(recovered_log.replace(before, after, 1), cfg)

    def test_report_escapes_failure_and_has_no_live_refresh_when_done(self):
        e = experiment()
        e['jobs'][0]['failure']='<script>alert(1)</script>'
        page = b.render(b.aggregate(e),e)
        self.assertIn('&lt;script&gt;',page)
        self.assertNotIn('<script>',page)
        self.assertNotIn('http-equiv="refresh"',page)


if __name__=='__main__':
    unittest.main()
