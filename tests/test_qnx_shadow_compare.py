import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))
import advisor_contract as contract
import qnx_shadow_compare as qc


class ComparisonTests(unittest.TestCase):
    def setUp(self):
        self.obs = contract.load(ROOT / 'tests/fixtures/advisor-observation.json')
        self.plan = contract.load(ROOT / 'tests/fixtures/advisor-solver-plan.json')
        self.snapshot = {'observation': self.obs, 'solver_plan': self.plan, 'solver_engine': 'test engine',
                         'solver_stats': {}, 'solver_elapsed_ms': 2}
        self.calls = 0
        self.metric = {'cost': 10.0, 'min_free_bytes': 12345678, 'deficit_mib_s': [0, 0, 0], 'budget_mib_s': [0, 0, 0]}
        self.evaluation = {'kind': 'studio_simulation_same_snapshot', 'current': self.metric, 'solver': self.metric, 'ai': self.metric,
                           'verdict': 'tie', 'predicted_better_than_solver': False, 'meaningful_predicted_improvement': False,
                           'actual_performance_evaluated': False, 'eligible_for_application': False, 'applied': False}

    def api(self, body, key, timeout):
        self.calls += 1
        req = json.loads(body['input'])
        self.assertEqual(req['observation'], self.obs)
        self.assertEqual(req['solver_plan'], self.plan)
        ans = {'schema_version': 1, 'type': 'advisor_candidate', 'request_id': req['request_id'],
               'snapshot_sha256': req['snapshot_sha256'], 'plan': self.plan, 'explanation': '<script>alert(1)</script>'}
        return {'status': 'completed', 'model': 'test', 'output': [{'type': 'message', 'content': [{'type': 'output_text', 'text': json.dumps(ans)}]}]}

    def run_case(self, transport=None, no_api=False, key='test-secret', fail_evaluation=False):
        before = copy.deepcopy(self.snapshot)
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            responses = [copy.deepcopy(self.evaluation), ValueError('evaluation failure') if fail_evaluation else copy.deepcopy(self.evaluation)]
            with patch.object(qc, 'bridge', side_effect=responses) as engine:
                report = qc.compare_snapshot(self.snapshot, Path('evaluator'), out, {'kind': 'recorded_qnx_stream'}, key, 'test', no_api, transport or self.api)
            text = (out / 'comparison.html').read_text(encoding='utf-8')
            self.assertEqual(report, json.loads((out / 'comparison.json').read_text()))
            self.assertEqual(self.snapshot, before)
            self.assertFalse(report['applied'])
            self.assertFalse(report['policy_changed'])
            self.assertNotIn('test-secret', ''.join(p.read_text(encoding='utf-8') for p in out.rglob('*.json')))
            return report, text, engine.call_count

    def test_same_measurements_and_policies_are_scored_and_html_is_escaped(self):
        report, page, count = self.run_case()
        self.assertEqual(self.calls, 1)
        self.assertEqual(count, 2)
        self.assertEqual(report['status'], 'compared_not_applied')
        self.assertEqual(report['evaluation']['verdict'], 'tie')
        self.assertFalse(report['evaluation']['actual_performance_evaluated'])
        self.assertIn('&lt;script&gt;', page)
        self.assertNotIn('<script>', page)

    def test_no_api_does_not_fabricate_an_ai_score(self):
        report, page, count = self.run_case(no_api=True, key='')
        self.assertEqual(self.calls, 0)
        self.assertEqual(count, 1)
        self.assertEqual(report['status'], 'solver_ready_ai_not_requested')
        self.assertIsNone(report['evaluation']['ai'])
        self.assertIsNone(report['evaluation']['predicted_better_than_solver'])
        self.assertIn('Not evaluated', page)

    def test_missing_key_has_no_network_call_or_winner(self):
        report, _, count = self.run_case(key='')
        self.assertEqual(self.calls, 0)
        self.assertEqual(count, 1)
        self.assertEqual(report['status'], 'ai_rejected')
        self.assertIsNone(report['evaluation']['ai'])

    def test_refused_candidate_is_never_scored(self):
        report, _, count = self.run_case(lambda *args: {'status': 'incomplete'})
        self.assertEqual(count, 1)
        self.assertEqual(report['status'], 'ai_rejected')
        self.assertEqual(report['evaluation']['verdict'], 'ai_rejected')

    def test_unsafe_critical_cap_is_never_scored(self):
        def unsafe(*args):
            result = self.api(*args)
            item = result['output'][0]['content'][0]
            ans = json.loads(item['text'])
            ans['plan']['caps'] = [{'pid': 101, 'cap': 8388608}]
            item['text'] = json.dumps(ans)
            return result
        report, _, count = self.run_case(unsafe)
        self.assertEqual(count, 1)
        self.assertEqual(report['status'], 'ai_rejected')

    def test_evaluation_failure_does_not_leave_a_success_or_fake_winner(self):
        report, _, count = self.run_case(fail_evaluation=True)
        self.assertEqual(count, 2)
        self.assertEqual(report['status'], 'evaluation_failed')
        self.assertIsNone(report['evaluation']['ai'])

    def test_stream_validation_and_nontelemetry_filter(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / 'stream.ndjson'
            p.write_text('{"type":"sample"}\n{"type":"optimizer"}\n', encoding='utf-8')
            self.assertEqual(len(qc.read_stream(Path(d))[1]), 1)
            for bad in ('not json', '{"type":"sample","type":"event"}', '[]', '{"value":NaN}'):
                p.write_text(bad, encoding='utf-8')
                with self.assertRaises(ValueError): qc.read_stream(p)

    def test_child_processes_do_not_inherit_api_key(self):
        with patch.dict(qc.os.environ, {'OPENAI_API_KEY': 'test-secret'}):
            self.assertNotIn('OPENAI_API_KEY', qc.without_key())

    def test_observed_workload_results_are_bound_to_the_stream_and_separate_from_prediction(self):
        with tempfile.TemporaryDirectory() as d:
            out = Path(d)
            summary = {'stream_sha256': 'abc', 'checks': {'mean_service_under_500us': False},
                       'services': [{'service': '<bad>', 'requests': 10, 'expected_requests': 10,
                                     'service_mean_us': 600, 'alloc_fails': 3, 'late': 2}]}
            qc.write_json(out / 'capture-summary.json', summary)
            with self.assertRaisesRegex(ValueError, 'different stream'): qc.capture_summary(out / 'stream.ndjson', 'wrong')
            self.assertEqual(qc.capture_summary(out / 'stream.ndjson', 'abc'), summary)
            qc.render(out, {'status': 'compared_not_applied', 'evaluation': self.evaluation,
                            'provenance': {'capture_summary': summary}})
            page = (out / 'comparison.html').read_text(encoding='utf-8')
            self.assertIn('&lt;bad&gt;', page)
            self.assertIn('500 µs', page)
            self.assertIn('<b>False</b>', page)


if __name__ == '__main__':
    unittest.main(verbosity=2)
