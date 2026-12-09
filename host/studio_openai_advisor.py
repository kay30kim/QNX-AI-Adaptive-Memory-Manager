"""One paid proposal per Studio advisor process; QNX application stays in Studio."""
import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import re
import sys
import uuid

import advisor_contract as contract
import openai_shadow as shadow


def propose(message, *, key, model, out, timeout=25, transport=shadow.call_api):
    try:
        contract.require(type(message) is dict, 'invalid Studio request')
        observation = {k: v for k, v in message.items()
                       if k not in ('solver_plan', 'solver_cost')}
        contract.observation(observation)
        reference = message['solver_plan']
        contract.plan(reference, observation)
    except (ValueError, KeyError, TypeError):
        return {'type': 'error', 'reason': 'invalid_studio_request'}

    attempt = Path(out) / (datetime.now(timezone.utc).strftime('%Y%m%d-%H%M%S')
                           + '-' + uuid.uuid4().hex[:8])

    def bounded_transport(body, credential, requested_timeout):
        return transport(body, credential, min(25, timeout, requested_timeout))

    try:
        report = shadow.run(observation, reference, key, model, attempt,
                            'manual_studio_proposal', transport=bounded_transport)
        if report['elapsed_ms'] > min(25, timeout) * 1000:
            retained = contract.load(attempt / 'report.json')
            retained['studio_rejection'] = 'advisor_deadline_exceeded'
            (attempt / 'report.json').write_text(json.dumps(retained, indent=2), encoding='utf-8')
            return {'type': 'error', 'reason': 'advisor_deadline_exceeded'}
        if report['status'] != 'candidate_valid_not_applied':
            reason = report.get('reason', '')
            # Provider/model text is never treated as a protocol diagnostic.
            if not re.fullmatch(r'(missing_api_key|network_or_timeout|http_[0-9]{3})', reason):
                reason = 'candidate_rejected'
            return {'type': 'error', 'reason': reason}
        candidate = contract.load(attempt / 'candidate.json')
        usage = report.get('usage')
        token_names = ('input_tokens', 'output_tokens', 'total_tokens')
        usage = ({k: usage[k] for k in token_names}
                 if type(usage) is dict and all(type(usage.get(k)) is int
                    and 0 <= usage[k] <= 10**9 for k in token_names) else None)
        return {'type': 'plan', 'plan': candidate['plan'],
                'explanation': candidate['explanation'],
                'api': {'provider': 'OpenAI', 'model': model,
                        'request_id': report['request_id'], 'usage': usage,
                        'elapsed_ms': report['elapsed_ms'],
                        'report': str(attempt / 'report.json'), 'applied': False}}
    except (ValueError, OSError):
        return {'type': 'error', 'reason': 'advisor_recording_failed'}


def serve(source, destination, **options):
    used = False
    while True:
        line = source.readline(contract.MAX_DOCUMENT + 2)
        if not line:
            break
        if not line.strip():
            continue
        if len(line.encode('utf-8')) > contract.MAX_DOCUMENT:
            destination.write('{"type":"error","reason":"request_too_large"}\n')
            destination.flush()
            return 2
        if used:
            result = {'type': 'error', 'reason': 'request_limit_reached'}
        else:
            used = True
            try:
                message = contract.parse_json(line)
                result = propose(message, **options)
            except ValueError:
                result = {'type': 'error', 'reason': 'invalid_studio_request'}
        destination.write(json.dumps(result, ensure_ascii=True, allow_nan=False) + '\n')
        destination.flush()
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--out', type=Path, required=True)
    parser.add_argument('--model', default=os.environ.get('OPENAI_MODEL', shadow.DEFAULT_MODEL))
    parser.add_argument('--timeout', type=float, default=25)
    args = parser.parse_args()
    if not re.fullmatch(r'[A-Za-z0-9._:-]{1,100}', args.model) or not 1 <= args.timeout <= 25:
        parser.error('invalid model or timeout (1..25 seconds)')
    return serve(sys.stdin, sys.stdout, key=os.environ.get('OPENAI_API_KEY', '').strip(),
                 model=args.model, out=args.out, timeout=args.timeout)


if __name__ == '__main__':
    raise SystemExit(main())
