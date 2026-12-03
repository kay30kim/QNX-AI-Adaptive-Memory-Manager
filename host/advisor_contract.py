"""Offline, provider-neutral advisor contract. No network or QNX mutation."""
import argparse
import hashlib
import json
from pathlib import Path
import time
import uuid

VERSION = 1
MIB = 1048576
MAX_DOCUMENT = 1024 * 1024


class Invalid(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise Invalid(message)


def keys(value, names, label):
    require(type(value) is dict and set(value) == set(names.split()), f'{label}: unexpected or missing fields')


def integer(value, low, high, label):
    require(type(value) is int and low <= value <= high, f'{label}: integer outside [{low}, {high}]')


def string(value, limit, label):
    require(type(value) is str and 0 < len(value) <= limit, f'{label}: invalid string')


def parse_json(raw):
    def pairs(items):
        result = {}
        for key, value in items:
            require(key not in result, f'duplicate JSON key: {key}')
            result[key] = value
        return result
    if isinstance(raw, str):
        raw = raw.encode('utf-8')
    require(len(raw) <= MAX_DOCUMENT, 'JSON document too large')
    def constant(value):
        raise Invalid(f'nonfinite JSON number: {value}')
    return json.loads(raw.decode('utf-8-sig'), object_pairs_hook=pairs, parse_constant=constant)


def load(path):
    with Path(path).open('rb') as stream:
        return parse_json(stream.read(MAX_DOCUMENT + 1))


def digest(value):
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(',', ':'),
                                    ensure_ascii=True, allow_nan=False).encode()).hexdigest()


def observation(value):
    # Same numeric fields as Studio observation_message/Model::to_json. The
    # free-form "rules" text is accepted as data; it never grants permissions.
    keys(value, 'type t_ns total free tiers bounds reserve horizon_s weights models rules', 'observation')
    require(value['type'] == 'observation', 'not a Studio observation')
    integer(value['t_ns'], 0, 2**64 - 1, 'guest t_ns')
    integer(value['total'], 1, 2**63 - 1, 'total bytes')
    for name in ('free', 'reserve'):
        integer(value[name], 0, value['total'], name)
    integer(value['horizon_s'], 1, 3600, 'horizon_s')
    keys(value['tiers'], 'normal background', 'tiers')
    keys(value['bounds'], 'normal background', 'bounds')
    for name in ('normal', 'background'):
        bound = value['bounds'][name]
        require(type(bound) is list and len(bound) == 2, 'bounds must contain two integers')
        for b in bound:
            integer(b, 0, 1000, 'tier bound')
        require(bound[0] <= bound[1], 'reversed tier bounds')
        integer(value['tiers'][name], bound[0], bound[1], 'current tier')
    keys(value['weights'], 'critical normal background reserve change budget_fraction', 'weights')
    for weight in value['weights'].values():
        require(type(weight) in (int, float) and 0 <= weight <= 1e12, 'invalid weight')
    string(value['rules'], 4096, 'rules')
    require(type(value['models']) is list and len(value['models']) <= 1024, 'invalid models')
    seen = set()
    for model in value['models']:
        keys(model, 'pid name class current slope_bps peak cap cap_reason', 'model')
        integer(model['pid'], 1, 2**31 - 1, 'pid')
        require(model['pid'] not in seen, 'duplicate observed PID')
        seen.add(model['pid'])
        string(model['name'], 256, 'process name')
        require(model['class'] in ('critical', 'normal', 'background', 'unmanaged'), 'invalid process class')
        require(model['cap_reason'] in ('none', 'remote', 'leak', 'pressure', 'budget'), 'invalid cap reason')
        for name in ('current', 'peak', 'cap', 'slope_bps'):
            integer(model[name], 0, 2**63 - 1, name)
    return value


def plan(value, obs):
    keys(value, 'tier_normal tier_background caps', 'plan')
    for name in ('normal', 'background'):
        integer(value['tier_' + name], *obs['bounds'][name], 'proposed tier')
    require(type(value['caps']) is list and len(value['caps']) <= len(obs['models']), 'invalid caps list')
    models = {m['pid']: m for m in obs['models']}
    seen = set()
    for cap in value['caps']:
        keys(cap, 'pid cap', 'cap')
        integer(cap['pid'], 1, 2**31 - 1, 'cap PID')
        require(cap['pid'] in models and cap['pid'] not in seen, 'unknown or duplicate cap PID')
        seen.add(cap['pid'])
        model = models[cap['pid']]
        require(model['class'] in ('normal', 'background'), 'critical/unmanaged process cannot be capped')
        require(model['cap'] == 0 or model['cap_reason'] == 'remote', 'memgov-owned cap cannot be changed')
        integer(cap['cap'], 0, obs['total'], 'cap bytes')
        require(cap['cap'] == 0 or cap['cap'] >= 4 * MIB, 'cap below 4 MiB')
    return value


def prepare(obs, solver_plan, ttl_ms=5000, now_ms=None):
    observation(obs)
    plan(solver_plan, obs)
    integer(ttl_ms, 100, 60000, 'TTL ms')
    now = int(time.time() * 1000) if now_ms is None else now_ms
    integer(now, 0, 2**63 - 60000, 'host issue time')
    payload = {'observation': obs, 'solver_plan': solver_plan}
    return {'schema_version': VERSION, 'type': 'advisor_request', 'request_id': uuid.uuid4().hex,
            'issued_at_ms': now, 'expires_at_ms': now + ttl_ms,
            'snapshot_sha256': digest(payload), **payload}


def request(value):
    keys(value, 'schema_version type request_id issued_at_ms expires_at_ms snapshot_sha256 observation solver_plan', 'request')
    integer(value['schema_version'], VERSION, VERSION, 'schema version')
    require(value['type'] == 'advisor_request', 'invalid request type')
    string(value['request_id'], 128, 'request_id')
    integer(value['issued_at_ms'], 0, 2**63 - 60000, 'issue time')
    integer(value['expires_at_ms'], value['issued_at_ms'] + 100, value['issued_at_ms'] + 60000, 'expiry')
    observation(value['observation'])
    plan(value['solver_plan'], value['observation'])
    require(value['snapshot_sha256'] == digest({'observation': value['observation'], 'solver_plan': value['solver_plan']}), 'request snapshot hash mismatch')
    return value


def validate(expected, candidate, now_ms=None):
    request(expected)
    keys(candidate, 'schema_version type request_id snapshot_sha256 plan explanation', 'candidate')
    integer(candidate['schema_version'], VERSION, VERSION, 'schema version')
    require(candidate['type'] == 'advisor_candidate', 'invalid candidate type')
    require(candidate['request_id'] == expected['request_id'], 'response for a different request')
    require(candidate['snapshot_sha256'] == expected['snapshot_sha256'], 'response snapshot mismatch')
    now = int(time.time() * 1000) if now_ms is None else now_ms
    integer(now, 0, 2**63 - 1, 'host current time')
    require(expected['issued_at_ms'] <= now < expected['expires_at_ms'], 'expired request or host clock moved backwards')
    string(candidate['explanation'], 1000, 'explanation')
    plan(candidate['plan'], expected['observation'])
    return {'status': 'candidate_valid', 'applied': False, 'requires_solver_evaluation': True,
            'request_id': expected['request_id'],
            'studio_candidate': {'type': 'plan', 'plan': candidate['plan'], 'explanation': candidate['explanation']}}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest='command', required=True)
    make = sub.add_parser('prepare')
    make.add_argument('--observation', required=True, type=Path)
    make.add_argument('--solver-plan', required=True, type=Path)
    make.add_argument('--ttl-ms', type=int, default=5000)
    check = sub.add_parser('validate')
    check.add_argument('--request', required=True, type=Path)
    check.add_argument('--candidate', required=True, type=Path)
    args = parser.parse_args()
    try:
        result = (prepare(load(args.observation), load(args.solver_plan), args.ttl_ms)
                  if args.command == 'prepare' else validate(load(args.request), load(args.candidate)))
    except (ValueError, OSError) as error:
        print(json.dumps({'status': 'rejected', 'applied': False, 'reason': str(error)}))
        return 2
    print(json.dumps(result, indent=2, ensure_ascii=True))
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
