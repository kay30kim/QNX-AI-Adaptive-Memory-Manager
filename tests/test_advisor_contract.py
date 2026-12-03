import copy
import json
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))
import advisor_contract as contract


class ContractTests(unittest.TestCase):
    def setUp(self):
        self.obs = contract.load(ROOT / 'tests/fixtures/advisor-observation.json')
        self.solver = contract.load(ROOT / 'tests/fixtures/advisor-solver-plan.json')
        self.req = contract.prepare(self.obs, self.solver, now_ms=1000)
        self.answer = {'schema_version': 1, 'type': 'advisor_candidate',
                       'request_id': self.req['request_id'], 'snapshot_sha256': self.req['snapshot_sha256'],
                       'plan': {'tier_normal': 900, 'tier_background': 750, 'caps': [{'pid': 202, 'cap': 32 * contract.MIB}]},
                       'explanation': 'Synthetic proposal; performance must still be evaluated.'}

    def test_valid_candidate_is_never_applied(self):
        result = contract.validate(self.req, self.answer, now_ms=1001)
        self.assertFalse(result['applied'])
        self.assertTrue(result['requires_solver_evaluation'])
        self.assertEqual(result['studio_candidate']['plan'], self.answer['plan'])

    def test_reject_candidate_mutations(self):
        for field, value in [('schema_version', True), ('schema_version', 2), ('request_id', 'wrong'),
                             ('snapshot_sha256', '0' * 64), ('type', 'plan'), ('explanation', ''),
                             ('explanation', 'x' * 1001)]:
            with self.subTest(field=field, value=str(value)[:20]):
                answer = copy.deepcopy(self.answer)
                answer[field] = value
                with self.assertRaises(contract.Invalid):
                    contract.validate(self.req, answer, now_ms=1001)

    def test_expired_and_future_request(self):
        for now in (999, 6000, 6001):
            with self.subTest(now=now), self.assertRaises(contract.Invalid):
                contract.validate(self.req, self.answer, now_ms=now)

    def test_invalid_caps(self):
        for caps in ([{'pid': 101, 'cap': 8 * contract.MIB}], [{'pid': 999, 'cap': 8 * contract.MIB}],
                     [{'pid': 202, 'cap': 1}], [{'pid': 202, 'cap': -1}],
                     [{'pid': 202, 'cap': True}], [{'pid': 202, 'cap': 1.5}],
                     [{'pid': 202, 'cap': self.obs['total'] + 1}], [{'pid': 202}],
                     [{'pid': 202, 'cap': 0}, {'pid': 202, 'cap': 0}]):
            with self.subTest(caps=caps):
                answer = copy.deepcopy(self.answer)
                answer['plan']['caps'] = caps
                with self.assertRaises(contract.Invalid):
                    contract.validate(self.req, answer, now_ms=1001)

    def test_memgov_caps_preserved(self):
        for reason in ('leak', 'pressure', 'budget'):
            with self.subTest(reason=reason):
                obs = copy.deepcopy(self.obs)
                obs['models'][1].update(cap=32 * contract.MIB, cap_reason=reason)
                req = contract.prepare(obs, self.solver, now_ms=1000)
                answer = copy.deepcopy(self.answer)
                answer.update(request_id=req['request_id'], snapshot_sha256=req['snapshot_sha256'])
                answer['plan']['caps'][0]['cap'] = 0
                with self.assertRaises(contract.Invalid):
                    contract.validate(req, answer, now_ms=1001)

    def test_remote_cap_can_be_removed(self):
        self.answer['plan']['caps'][0]['cap'] = 0
        self.assertEqual(contract.validate(self.req, self.answer, now_ms=1001)['status'], 'candidate_valid')

    def test_tier_bounds_and_wraparound(self):
        for value in (849, 951, 2**32 + 900, True, 900.0):
            with self.subTest(value=value), self.assertRaises(contract.Invalid):
                answer = copy.deepcopy(self.answer)
                answer['plan']['tier_normal'] = value
                contract.validate(self.req, answer, now_ms=1001)

    def test_no_extra_commands(self):
        self.answer['command'] = 'kill 101'
        with self.assertRaises(contract.Invalid):
            contract.validate(self.req, self.answer, now_ms=1001)

    def test_mutated_snapshot(self):
        self.req['observation']['free'] -= 1
        with self.assertRaises(contract.Invalid):
            contract.validate(self.req, self.answer, now_ms=1001)

    def test_observation_validation(self):
        for key, value in [('free', -1), ('free', self.obs['total'] + 1), ('horizon_s', 0), ('models', {})]:
            with self.subTest(key=key), self.assertRaises(contract.Invalid):
                obs = copy.deepcopy(self.obs)
                obs[key] = value
                contract.prepare(obs, self.solver, now_ms=1000)
        self.obs['models'].append(copy.deepcopy(self.obs['models'][0]))
        with self.assertRaises(contract.Invalid):
            contract.prepare(self.obs, self.solver)

    def test_json_rejects_ambiguous_and_nonfinite_values(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'bad.json'
            for raw in ('{"a":1,"a":2}', '{"a":NaN}', '{"a":Infinity}', '{broken', ' ' * (contract.MAX_DOCUMENT + 1)):
                with self.subTest(raw=raw[:25]), self.assertRaises(ValueError):
                    path.write_text(raw)
                    contract.load(path)

    def test_hash_independent_of_key_order(self):
        reversed_obs = dict(reversed(list(self.obs.items())))
        other = contract.prepare(reversed_obs, self.solver, now_ms=1000)
        self.assertEqual(other['snapshot_sha256'], self.req['snapshot_sha256'])
        self.assertNotEqual(other['request_id'], self.req['request_id'])


if __name__ == '__main__':
    unittest.main(verbosity=2)
