import copy
from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))
import advisor_contract as contract
import openai_shadow as shadow
import studio_openai_advisor as adapter


class StudioAdvisorTests(unittest.TestCase):
    def setUp(self):
        self.observation = contract.load(ROOT / 'tests/fixtures/advisor-observation.json')
        self.plan = contract.load(ROOT / 'tests/fixtures/advisor-solver-plan.json')
        self.message = {**copy.deepcopy(self.observation), 'solver_plan': copy.deepcopy(self.plan)}
        self.secret = 'unit-test-secret-DO-NOT-EMIT'
        self.usage = {'input_tokens': 100, 'output_tokens': 20, 'total_tokens': 120}
        self.calls = []
        temporary = tempfile.TemporaryDirectory(prefix='studio-advisor-test-')
        self.addCleanup(temporary.cleanup)
        self.out = Path(temporary.name) / 'recordings'
        # A missing stub must fail the test before any network connection.
        guard = patch.object(shadow.urllib.request, 'build_opener',
                             side_effect=AssertionError('Unexpected real API transport'))
        guard.start()
        self.addCleanup(guard.stop)

    def response(self, body, key, timeout):
        self.calls.append((body, key, timeout))
        self.assertLessEqual(timeout, 25)
        self.assertGreater(timeout, 0)
        self.assertEqual(key, self.secret)
        self.assertNotIn(key, json.dumps(body))
        self.assertFalse(body['store'])
        request = json.loads(body['input'])
        candidate = {'schema_version': 1, 'type': 'advisor_candidate',
                     'request_id': request['request_id'],
                     'snapshot_sha256': request['snapshot_sha256'],
                     'plan': copy.deepcopy(request['solver_plan']),
                     'explanation': 'Keep the reference policy; no measured gain is claimed.'}
        return {'id': 'response-unit-test', 'model': 'test-model', 'status': 'completed',
                'usage': copy.deepcopy(self.usage),
                'output': [{'type': 'message', 'content': [
                    {'type': 'output_text', 'text': json.dumps(candidate)}]}]}

    def propose(self, message=None, **overrides):
        options = {'key': self.secret, 'model': 'test-model', 'out': self.out,
                   'transport': self.response}
        options.update(overrides)
        return adapter.propose(self.message if message is None else message, **options)

    def records(self):
        return {p.parent.name: {f.name: json.loads(f.read_text(encoding='utf-8'))
                               for f in p.parent.glob('*.json')}
                for p in self.out.glob('*/report.json')}

    def changed_candidate(self, mutate):
        def transport(*args):
            response = self.response(*args)
            content = response['output'][0]['content'][0]
            candidate = json.loads(content['text'])
            mutate(candidate)
            content['text'] = json.dumps(candidate)
            return response
        return transport

    def test_flat_studio_request_uses_bound_contract_and_retains_evidence(self):
        for with_cost in (False, True):
            with self.subTest(with_cost=with_cost):
                message = copy.deepcopy(self.message)
                if with_cost:
                    message['solver_cost'] = 4.0
                before = copy.deepcopy(message)
                reply = self.propose(message)
                self.assertEqual(message, before)
                self.assertEqual(reply['type'], 'plan')
                self.assertEqual(reply['plan'], self.plan)
                self.assertEqual(reply['api']['usage'], self.usage)
                self.assertFalse(reply['api']['applied'])
                folder = Path(reply['api']['report']).parent
                request = contract.load(folder / 'request.json')
                candidate = contract.load(folder / 'candidate.json')
                validation = contract.load(folder / 'validation.json')
                report = contract.load(folder / 'report.json')
                self.assertEqual(request['observation'], self.observation)
                self.assertEqual(request['solver_plan'], self.plan)
                self.assertNotIn('solver_cost', request)
                self.assertEqual(candidate['request_id'], request['request_id'])
                self.assertEqual(candidate['snapshot_sha256'], request['snapshot_sha256'])
                self.assertEqual(reply['api']['request_id'], request['request_id'])
                self.assertFalse(validation['applied'])
                self.assertTrue(validation['requires_solver_evaluation'])
                self.assertEqual(report['source'], 'manual_studio_proposal')
                self.assertFalse(report['policy_changed'])
        self.assertEqual(len(self.calls), 2)
        self.assertEqual(len(self.records()), 2)  # Distinct attempts do not overwrite evidence.

    def test_stream_has_one_reply_per_request_and_at_most_one_paid_call(self):
        source = io.StringIO('\n \n' + json.dumps(self.message) + '\n'
                             + json.dumps(self.message) + '\n')
        destination, incidental_stdout = io.StringIO(), io.StringIO()
        with redirect_stdout(incidental_stdout):
            code = adapter.serve(source, destination, key=self.secret,
                                 model='test-model', out=self.out, transport=self.response)
        replies = [json.loads(line) for line in destination.getvalue().splitlines()]
        self.assertEqual(code, 0)
        self.assertEqual(len(replies), 2)
        self.assertEqual(replies[0]['type'], 'plan')
        self.assertEqual(replies[1], {'type': 'error', 'reason': 'request_limit_reached'})
        self.assertEqual(len(self.calls), 1)
        self.assertEqual(incidental_stdout.getvalue(), '')

    def test_invalid_observations_and_reference_plans_never_call_transport(self):
        bad = []
        for field, value in (('free', -1), ('models', {}), ('type', 'command'), ('extra', 1)):
            message = copy.deepcopy(self.message)
            message[field] = value
            bad.append(message)
        missing_plan = copy.deepcopy(self.message)
        del missing_plan['solver_plan']
        bad += [missing_plan, [], None]
        critical_reference = copy.deepcopy(self.message)
        critical_pid = next(m['pid'] for m in self.observation['models'] if m['class'] == 'critical')
        critical_reference['solver_plan']['caps'] = [{'pid': critical_pid, 'cap': 8 * contract.MIB}]
        bad.append(critical_reference)
        for message in bad:
            with self.subTest(message=message):
                reply = adapter.propose(message, key=self.secret, model='test-model',
                                        out=self.out, transport=self.response)
                self.assertEqual(reply, {'type': 'error', 'reason': 'invalid_studio_request'})
        self.assertEqual(self.calls, [])
        self.assertFalse(self.out.exists())

    def test_malformed_duplicate_and_nonfinite_json_produce_protocol_errors(self):
        for line in ('{broken\n', '{"type":"observation","type":"command"}\n',
                     '{"free":NaN}\n', '{"free":Infinity}\n'):
            with self.subTest(line=line):
                output = io.StringIO()
                adapter.serve(io.StringIO(line), output, key=self.secret,
                              model='test-model', out=self.out, transport=self.response)
                self.assertEqual(json.loads(output.getvalue()),
                                 {'type': 'error', 'reason': 'invalid_studio_request'})
        self.assertEqual(self.calls, [])

    def test_oversized_line_stops_without_api_or_followup_processing(self):
        output = io.StringIO()
        code = adapter.serve(io.StringIO('x' * (contract.MAX_DOCUMENT + 1) + '\n'
                                        + json.dumps(self.message) + '\n'), output,
                             key=self.secret, model='test-model', out=self.out,
                             transport=self.response)
        self.assertEqual(code, 2)
        self.assertEqual(output.getvalue().count('\n'), 1)
        self.assertEqual(json.loads(output.getvalue())['reason'], 'request_too_large')
        self.assertEqual(self.calls, [])

    def test_critical_cap_and_mismatched_response_binding_are_rejected(self):
        critical_pid = next(m['pid'] for m in self.observation['models'] if m['class'] == 'critical')
        changes = (
            lambda c: c['plan'].update(caps=[{'pid': critical_pid, 'cap': 8 * contract.MIB}]),
            lambda c: c.update(request_id='a-different-request'),
            lambda c: c.update(snapshot_sha256='0' * 64),
        )
        for change in changes:
            reply = self.propose(transport=self.changed_candidate(change))
            self.assertEqual(reply, {'type': 'error', 'reason': 'candidate_rejected'})
        self.assertEqual(len(self.calls), 3)
        for files in self.records().values():
            self.assertIn('candidate.json', files)
            self.assertNotIn('validation.json', files)
            self.assertEqual(files['report.json']['status'], 'rejected')
            self.assertFalse(files['report.json']['applied'])

    def test_missing_key_is_recorded_without_network(self):
        reply = self.propose(key='')
        self.assertEqual(reply, {'type': 'error', 'reason': 'missing_api_key'})
        self.assertEqual(self.calls, [])
        files, = self.records().values()
        self.assertEqual(files['report.json']['reason'], 'missing_api_key')
        self.assertIsNone(files['report.json']['usage'])
        self.assertNotIn('candidate.json', files)

    def test_failed_paid_attempt_is_retained_and_never_retried(self):
        transport = Mock(side_effect=shadow.ShadowError('network_or_timeout'))
        output = io.StringIO()
        adapter.serve(io.StringIO((json.dumps(self.message) + '\n') * 2), output,
                      key=self.secret, model='test-model', out=self.out, transport=transport)
        replies = [json.loads(line) for line in output.getvalue().splitlines()]
        self.assertEqual([r['reason'] for r in replies],
                         ['network_or_timeout', 'request_limit_reached'])
        self.assertEqual(transport.call_count, 1)
        files, = self.records().values()
        report = files['report.json']
        self.assertEqual(report['status'], 'rejected')
        self.assertEqual(report['reason'], 'network_or_timeout')
        self.assertIsNone(report['usage'])  # Unknown usage must not become zero tokens.
        self.assertIsNone(report['cost'])
        self.assertIn('request.json', files)

    def test_usage_preserves_known_zero_and_marks_missing_or_invalid_unknown(self):
        for usage in (None, {}, {'input_tokens': 1, 'output_tokens': 2},
                      {'input_tokens': True, 'output_tokens': 0, 'total_tokens': 0},
                      {'input_tokens': -1, 'output_tokens': 0, 'total_tokens': 0},
                      {'input_tokens': 10**9 + 1, 'output_tokens': 0, 'total_tokens': 10**9 + 1}):
            with self.subTest(usage=usage):
                self.usage = usage
                reply = self.propose()
                self.assertEqual(reply['type'], 'plan')
                self.assertIsNone(reply['api']['usage'])
                report = contract.load(reply['api']['report'])
                self.assertEqual(report['usage'], usage)
        self.usage = dict.fromkeys(('input_tokens', 'output_tokens', 'total_tokens'), 0)
        self.assertEqual(self.propose()['api']['usage'], self.usage)

    def test_secret_is_redacted_from_candidate_reply_and_recordings(self):
        reply = self.propose(transport=self.changed_candidate(
            lambda c: c.update(explanation='Untrusted echo: ' + self.secret)))
        self.assertEqual(reply['type'], 'plan')
        self.assertIn('[REDACTED]', reply['explanation'])
        self.assertNotIn(self.secret, json.dumps(reply))
        transport = Mock(side_effect=shadow.ShadowError('provider leaked ' + self.secret))
        self.assertEqual(self.propose(transport=transport),
                         {'type': 'error', 'reason': 'candidate_rejected'})
        for files in self.records().values():
            self.assertNotIn(self.secret, json.dumps(files))

    def test_recording_failure_is_generic_and_prevents_api(self):
        with patch.object(adapter.Path, 'mkdir', side_effect=OSError(self.secret)):
            reply = self.propose()
        self.assertEqual(reply, {'type': 'error', 'reason': 'advisor_recording_failed'})
        self.assertEqual(self.calls, [])

    def test_transport_receives_the_requested_bounded_timeout(self):
        for timeout in (1, 12.5, 25, 100):
            with self.subTest(timeout=timeout):
                self.assertEqual(self.propose(timeout=timeout)['type'], 'plan')
                self.assertEqual(self.calls[-1][2], min(timeout, 25))

    def test_late_response_is_rejected_with_usage_and_evidence_retained(self):
        for timeout in (1, 25):
            elapsed = timeout + 0.1
            with self.subTest(timeout=timeout), patch.object(
                    shadow.time, 'monotonic', side_effect=[100, 100 + elapsed, 100 + elapsed]):
                reply = self.propose(timeout=timeout)
            self.assertEqual(reply, {'type': 'error', 'reason': 'advisor_deadline_exceeded'})
        self.assertEqual(len(self.calls), 2)
        for files in self.records().values():
            report = files['report.json']
            self.assertEqual(report['studio_rejection'], 'advisor_deadline_exceeded')
            self.assertEqual(report['usage'], self.usage)
            self.assertFalse(report['applied'])
            self.assertFalse(report['policy_changed'])
            self.assertIn('candidate.json', files)
            self.assertIn('request.json', files)

    def test_cli_rejects_invalid_timeout_before_serving(self):
        for timeout in ('0', '-1', '25.1', 'nan', 'inf'):
            with self.subTest(timeout=timeout), \
                    patch.object(sys, 'argv', ['studio-advisor', '--out', str(self.out),
                                               '--timeout', timeout]), \
                    patch.object(adapter, 'serve') as serve, redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as stopped:
                    adapter.main()
                self.assertEqual(stopped.exception.code, 2)
                serve.assert_not_called()


if __name__ == '__main__':
    unittest.main(verbosity=2)
