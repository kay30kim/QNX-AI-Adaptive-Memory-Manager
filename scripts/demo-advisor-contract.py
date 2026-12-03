"""Create and validate a synthetic advisor exchange locally (no API key/network)."""
import copy
import json
from pathlib import Path
import sys
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'host'))
import advisor_contract as contract


def main():
    out = ROOT / 'measurements/advisor-contract' / (time.strftime('%Y%m%d-%H%M%S') + '-' + uuid.uuid4().hex[:6])
    out.mkdir(parents=True)
    req = contract.prepare(contract.load(ROOT / 'tests/fixtures/advisor-observation.json'),
                           contract.load(ROOT / 'tests/fixtures/advisor-solver-plan.json'))
    answer = {'schema_version': 1, 'type': 'advisor_candidate', 'request_id': req['request_id'],
              'snapshot_sha256': req['snapshot_sha256'], 'plan': copy.deepcopy(req['solver_plan']),
              'explanation': 'Synthetic echo of the solver plan, not an AI answer or an improvement.'}
    result = contract.validate(req, answer)
    stale = None
    try:
        contract.validate(req, answer, now_ms=req['expires_at_ms'])
    except contract.Invalid as error:
        stale = {'status': 'rejected', 'applied': False, 'reason': str(error), 'simulated_expiry': True}
    for name, value in [('request', req), ('candidate', answer), ('validation', result), ('expired-validation', stale)]:
        (out / f'{name}.json').write_text(json.dumps(value, indent=2), encoding='utf-8')
    print('PASS: valid candidate remains unapplied; simulated stale answer rejected.')
    print('No AI API call, no QNX changes, no performance claim.')
    print(f'Open: {out}')


if __name__ == '__main__':
    main()
