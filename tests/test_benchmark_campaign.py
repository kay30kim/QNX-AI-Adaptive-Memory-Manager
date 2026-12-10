import copy
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'host'))
import benchmark_campaign as campaign
from test_policy_benchmark import experiment as single_record
from test_multi_benchmark import experiment as multi_record


class UnifiedCampaignTests(unittest.TestCase):
    def run_campaign(self, apps, action=None, no_api=True):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        out = Path(temporary.name)/'campaign'
        args = SimpleNamespace(apps=apps, no_api=no_api, no_browser=True, repeats=3,
            seed=42, requests=1750, pattern='steady', profiles=['steady'], seconds=60,
            soak_seconds=0, model='test', qemu=Path('unused'))
        jobs = campaign.plan(args)
        records = (single_record() if apps == 'single' else multi_record())['jobs']
        _, backend = campaign.components(apps)
        calls = []

        def run(out, job, args, fingerprint):
            calls.append(job['id'])
            result = copy.deepcopy(next(j for j in records if j['id'] == job['id']))
            for field in ('metrics', 'stats', 'api', 'inputs_sha256', 'status'):
                job[field] = result[field]
            job['api_successful_responses'] = int(job['mode'] == 'hybrid')
            job['stats']['api_validated'] = int(job['mode'] == 'hybrid')
            if action:
                action(job)

        with patch.object(backend, 'run_job', side_effect=run), \
             patch.object(campaign.benchmark_single, 'inputs_hash', return_value={'binary':'fixed'}), \
             patch.object(campaign.subprocess, 'run', return_value=SimpleNamespace(stdout='')), \
             patch.dict(campaign.os.environ, {'OPENAI_API_KEY':'unit-test-secret'}), redirect_stdout(io.StringIO()):
            code = campaign.campaign(args, jobs, {}, out=out)
        return code, json.loads((out/'experiment.json').read_text()), json.loads((out/'report.json').read_text()), out, calls

    def test_both_app_configurations_keep_matched_results_and_no_api_modes(self):
        for apps in ('single', 'multi'):
            with self.subTest(apps=apps):
                code, experiment, report, out, calls = self.run_campaign(apps)
                self.assertEqual(code, 0)
                self.assertEqual(experiment['status'], 'complete')
                self.assertEqual(experiment['max_api_requests'], 0)
                self.assertEqual(len(calls), 6)
                self.assertTrue(all(j['mode'] != 'hybrid' for j in experiment['jobs']))
                self.assertEqual(report.get('complete_pairs', report.get('included_pairs')), 3)
                self.assertTrue((out/'report.html').is_file())

    def test_interrupt_is_published_in_job_and_campaign_for_both_adapters(self):
        def interrupt(job):
            raise KeyboardInterrupt
        for apps, filename in (('single', 'result.json'), ('multi', 'benchmark-result.json')):
            code, experiment, report, out, calls = self.run_campaign(apps, interrupt)
            self.assertEqual(code, 1)
            self.assertEqual(experiment['status'], 'interrupted')
            self.assertEqual(len(calls), 1)
            job = experiment['jobs'][0]
            self.assertEqual(job['status'], 'interrupted')
            self.assertEqual(json.loads((out/job['id']/filename).read_text())['status'], 'interrupted')
            self.assertEqual(report.get('complete_pairs', report.get('included_pairs')), 0)

    def test_api_failure_retains_evidence_redacts_secret_and_stops_paid_retries(self):
        def fail(job):
            if job['mode'] == 'hybrid':
                job['stats']['api_validated'] = 0
                job['api_successful_responses'] = 0
                raise ValueError('API failure: unit-test-secret')
        for apps in ('single', 'multi'):
            code, experiment, report, out, calls = self.run_campaign(apps, fail, no_api=False)
            self.assertEqual(code, 1)
            self.assertEqual(len(calls), 3)
            self.assertEqual(experiment['jobs'][2]['status'], 'failed')
            self.assertIn('[REDACTED]', experiment['jobs'][2]['failure'])
            self.assertNotIn('unit-test-secret', (out/'experiment.json').read_text())
            self.assertEqual(experiment['jobs'][3]['status'], 'pending')


if __name__ == '__main__':
    unittest.main()
