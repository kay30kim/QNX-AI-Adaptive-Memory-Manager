import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import urllib.error

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))
import advisor_contract as contract
import openai_shadow as shadow


class ShadowTests(unittest.TestCase):
    def setUp(self):
        self.obs = contract.load(ROOT / 'tests/fixtures/advisor-observation.json')
        self.plan = contract.load(ROOT / 'tests/fixtures/advisor-solver-plan.json')
        self.calls = 0

    def response(self, body, key, timeout):
        self.calls += 1
        self.assertEqual(timeout, 45)
        self.assertFalse(body['store'])
        self.assertNotIn(key, json.dumps(body))
        req = json.loads(body['input'])
        candidate = {'schema_version': 1, 'type': 'advisor_candidate', 'request_id': req['request_id'],
                     'snapshot_sha256': req['snapshot_sha256'], 'plan': req['solver_plan'], 'explanation': 'Keep current plan.'}
        return {'id': 'resp_test', 'model': 'test-model', 'status': 'completed',
                'usage': {'input_tokens': 100, 'output_tokens': 50},
                'output': [{'type': 'message', 'content': [{'type': 'output_text', 'text': json.dumps(candidate)}]}]}

    def run_case(self, transport=None, key='test-secret-123'):
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / 'run'
            report = shadow.run(self.obs, self.plan, key, 'test-model', out, 'unit_test', transport or self.response)
            files = {p.name: p.read_text() for p in out.glob('*.json')}
            if key:
                self.assertNotIn(key, ''.join(files.values()))
            self.assertFalse(report['applied'])
            self.assertFalse(report['policy_changed'])
            self.assertEqual(json.loads(files['report.json'])['status'], report['status'])
            return report, files

    def test_valid_no_policy_mutation(self):
        report, files = self.run_case()
        self.assertEqual(self.calls, 1)
        self.assertEqual(report['status'], 'candidate_valid_not_applied')
        self.assertTrue(report['comparison']['same_plan'])
        self.assertIsNone(report['comparison']['better_than_solver'])
        self.assertIn('validation.json', files)
        self.assertEqual(report['usage']['input_tokens'], 100)

    def test_missing_key_does_not_call(self):
        report, _ = self.run_case(key='')
        self.assertEqual(self.calls, 0)
        self.assertEqual(report['reason'], 'missing_api_key')

    def test_network_failure_no_retry(self):
        def transport(*args):
            self.calls += 1
            raise shadow.ShadowError('network_or_timeout')
        report, _ = self.run_case(transport)
        self.assertEqual(self.calls, 1)
        self.assertEqual(report['status'], 'rejected')

    def test_refusal_incomplete_malformed(self):
        for response in ({'status': 'incomplete'}, [], {'status': 'completed', 'output': None},
                         {'status': 'completed', 'output': [{'type': 'message', 'content': None}]},
                         {'status': 'completed', 'output': [{'type': 'message', 'content': [{'type': 'refusal'}]}]},
                         {'status': 'completed', 'output': [{'type': 'message', 'content': [{'type': 'output_text', 'text': '{broken'}]}]}):
            with self.subTest(response=response):
                report, _ = self.run_case(lambda *args: response)
                self.assertEqual(report['status'], 'rejected')

    def test_duplicate_candidate_key_rejected(self):
        def transport(*args):
            response = self.response(*args)
            response['output'][0]['content'][0]['text'] = '{"plan":{},"plan":{}}'
            return response
        report, _ = self.run_case(transport)
        self.assertEqual(report['status'], 'rejected')

    def test_unsafe_candidate_rejected(self):
        def transport(*args):
            response = self.response(*args)
            text = response['output'][0]['content'][0]
            candidate = json.loads(text['text'])
            candidate['plan']['caps'] = [{'pid': 101, 'cap': 8388608}]
            text['text'] = json.dumps(candidate)
            return response
        report, files = self.run_case(transport)
        self.assertEqual(report['status'], 'rejected')
        self.assertNotIn('validation.json', files)

    def test_deadline_rejection(self):
        with patch.object(shadow.time, 'monotonic', side_effect=[0, 61, 61]):
            report, _ = self.run_case()
        self.assertEqual(report['status'], 'rejected')

    def test_http_errors_do_not_log_body_or_retry(self):
        error = urllib.error.HTTPError(shadow.ENDPOINT, 401, 'test-secret-123', {}, None)
        with patch.object(shadow.urllib.request, 'build_opener') as build:
            build.return_value.open.side_effect = error
            with self.assertRaisesRegex(shadow.ShadowError, '^http_401$'):
                shadow.call_api({}, 'test-secret-123', 45)
            self.assertEqual(build.return_value.open.call_count, 1)

    def test_comparison_preserves_absent_versus_zero(self):
        other = copy.deepcopy(self.plan)
        other['caps'] = [{'pid': 202, 'cap': 0}]
        result = shadow.compare(self.plan, other)
        self.assertFalse(result['same_plan'])
        self.assertEqual(result['cap_differences'], [{'pid': 202, 'reference': None, 'candidate': 0}])


if __name__ == '__main__':
    unittest.main(verbosity=2)
