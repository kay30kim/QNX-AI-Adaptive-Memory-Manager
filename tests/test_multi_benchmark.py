import copy
from pathlib import Path
import sys
import unittest

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'host'))
import multi_benchmark as a
from test_multi_advisor import multi_sample


def experiment(repeats=3):
    e={'status':'complete','modes':a.MODES,'thresholds':a.THRESHOLDS,'max_api_requests':repeats,
       'jobs':a.plan(('steady',),repeats,60,0)}
    for j in e['jobs']:
        j.update(status='complete',inputs_sha256={'binary':'fixed'},stats={'rollbacks':0,'ai_confirmed':0,'ai_trials_completed':0},
                 api={'requests':int(j['mode']=='hybrid'),'usage_unknown_requests':0,'response_ms':[]},
                 metrics={'private_mean_mib':30,'guest_used_mean_mib':60,'min_free_mib':400,
                          'policy_exposure_seconds':{'advisor':0},
                          'apps':{n:{'completed':3000,'sequence_hash':'same','result_checksum':'same',
                                     'latency_p99_us':100,'throughput_rps':50} for n in a.APPS}})
    return e


class CampaignTests(unittest.TestCase):
    def test_counterbalance_and_bounded_api_count(self):
        jobs=a.plan()
        self.assertEqual(len(jobs),30)
        self.assertEqual(sum(j['mode']=='hybrid' for j in jobs),10)
        for profile in a.PROFILES:
            first=[next(j['mode'] for j in jobs if j['profile']==profile and j['pair']==r) for r in (1,2,3)]
            self.assertEqual(first,list(a.MODES))
            for r in (1,2,3):
                cfg=[j['config'] for j in jobs if j['profile']==profile and j['pair']==r]
                self.assertTrue(all(c==cfg[0] for c in cfg))

    def test_burst_control_finishes_before_workload_and_soak_is_ten_minutes(self):
        cfg=a.workload('burst',42,60)
        self.assertEqual(cfg['apps']['safety-ui']['requests'],1800)
        self.assertAlmostEqual(cfg['duration_s'],58.32)
        self.assertLess(cfg['control_seconds']+5,cfg['duration_s'])
        self.assertEqual(a.workload('soak',42,600)['apps']['safety-ui']['requests'],30000)

    def test_time_weighted_sum_not_average_of_apps(self):
        records=[]
        for i in range(7):
            s=multi_sample((10+i)*10**9)
            for p in s['procs']: p['private']=i*a.MIB
            records.append(s)
        m=a.memory_metrics(records,6)
        self.assertEqual(m['private_mean_mib'],9)
        self.assertEqual(m['private_peak_mib'],18)
        self.assertEqual(m['policy_exposure_seconds']['rules'],6)
        self.assertEqual(m['guest_used_mean_mib'],112)

    def test_gap_reuse_and_short_coverage_are_not_valid_memory_data(self):
        rows=[multi_sample((10+i)*10**9) for i in range(7)]
        with self.assertRaises(ValueError): a.memory_metrics(rows,12)
        changed=copy.deepcopy(rows);changed[-1]['procs'][0]['start_ns']+=1
        with self.assertRaises(ValueError): a.memory_metrics(changed,6)
        changed=copy.deepcopy(rows);changed[-1]['t_ns']+=3*10**9
        with self.assertRaises(ValueError): a.memory_metrics(changed,9)

    def test_unapplied_ai_can_never_claim_savings(self):
        e=experiment()
        for j in e['jobs']:
            if j['mode']=='hybrid': j['metrics']['private_mean_mib']=1
        r=a.aggregate(e)
        self.assertEqual(r['verdict'],'ai_not_applied')
        self.assertFalse(r['descriptive_screen_passed'])

    def test_changed_binary_work_or_recovery_excludes_whole_pair(self):
        for kind in ('binary','work','recovery','failure'):
            e=experiment();j=e['jobs'][0]
            if kind=='binary':j['inputs_sha256']={'binary':'different'}
            if kind=='work':j['metrics']['apps']['safety-ui']['result_checksum']='wrong'
            if kind=='recovery':j['stats']['rollbacks']=1
            if kind=='failure':j['status']='failed'
            r=a.aggregate(e)
            self.assertEqual(r['included_pairs'],2)
            self.assertEqual(len(r['jobs']),9)
            self.assertEqual(r['verdict'],'incomplete_evidence')

    def improved(self):
        e=experiment()
        for j in e['jobs']:
            if j['mode']=='hybrid':
                j['stats'].update(ai_confirmed=1,ai_trials_completed=1)
                j['metrics']['policy_exposure_seconds']['advisor']=20
                j['metrics']['private_mean_mib']=27
        return e

    def test_each_app_must_meet_service_limits(self):
        e=self.improved()
        self.assertTrue(a.aggregate(e)['descriptive_screen_passed'])
        next(j for j in e['jobs'] if j['mode']=='hybrid')['metrics']['apps']['safety-ui']['latency_p99_us']=106
        self.assertFalse(a.aggregate(e)['descriptive_screen_passed'])

    def test_unknown_usage_short_trial_and_two_pairs_never_pass_screen(self):
        for kind in ('usage','trial','pairs'):
            e=self.improved();j=next(j for j in e['jobs'] if j['mode']=='hybrid')
            if kind=='usage':j['api']['usage_unknown_requests']=1
            if kind=='trial':j['metrics']['policy_exposure_seconds']['advisor']=14
            if kind=='pairs':e['jobs']=[j for j in e['jobs'] if j['pair']<3]
            self.assertFalse(a.aggregate(e)['descriptive_screen_passed'])

    def test_recovered_allocation_preserves_work_but_not_strict_ai_screen(self):
        for mode in a.MODES:
            e = self.improved()
            app = next(j for j in e['jobs'] if j['mode'] == mode)['metrics']['apps']['media-cache']
            app.update(allocation_failures=1, recovered_allocations=1, request_failures=0)
            r = a.aggregate(e)
            self.assertEqual(r['included_pairs'], 3)
            self.assertFalse(r['descriptive_screen_passed'])
            self.assertEqual(r['verdict'], 'no_consistent_ai_benefit')

    def test_html_shows_failed_jobs_and_never_invents_empty_values(self):
        e=experiment();e['jobs'][0]['status']='failed';e['jobs'][0]['failure']='<script>bad</script>'
        page=a.render(a.aggregate(e),e)
        self.assertIn('&lt;script&gt;bad&lt;/script&gt;',page)
        self.assertNotIn('<script>bad</script>',page)
        self.assertIn('steady-01-rules/status.html',page)
        self.assertNotIn('http-equiv="refresh"',page)

    def test_duplicate_group_is_rejected(self):
        e=experiment();e['jobs'].append(copy.deepcopy(e['jobs'][0]))
        with self.assertRaises(ValueError): a.aggregate(e)


if __name__=='__main__': unittest.main()
