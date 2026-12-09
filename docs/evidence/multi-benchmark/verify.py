"""Replay saved benchmark metrics without a VM, API call, or ZIP extraction.

Run from this repository: python docs/evidence/multi-benchmark/verify.py PATH
PATH is a finished campaign directory or ZIP with experiment.json at its root.
Optional SHA256SUMS lists every file except itself: SHA256, two spaces, path.
Exit zero means the retained evidence agrees, including an honest incomplete
campaign. It does not mean the campaign passed or that AI improved performance.
"""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'host'))
import multi_benchmark as benchmark
import policy_benchmark as policy


def require(condition, message):
    if not condition:
        raise ValueError(message)


def safe_name(name):
    path = PurePosixPath(name)
    require(name and '\\' not in name and not path.is_absolute()
            and all(part not in ('', '.', '..') for part in name.split('/'))
            and ':' not in name, f'Unsafe artifact path: {name}')
    return name


class Evidence:
    def __init__(self, path):
        self.path = path.resolve()
        self.archive = None
        if path.is_dir():
            self.names = set()
            for entry in self.path.rglob('*'):
                require(not entry.is_symlink(), 'Evidence cannot contain symlinks')
                if entry.is_file():
                    self.names.add(safe_name(entry.relative_to(self.path).as_posix()))
        else:
            self.archive = zipfile.ZipFile(path)
            names = [safe_name(item.filename) for item in self.archive.infolist()
                     if not item.is_dir()]
            require(len(names) == len(set(names)), 'Duplicate files in ZIP')
            self.names = set(names)

    def close(self):
        if self.archive:
            self.archive.close()

    def read(self, name):
        safe_name(name)
        require(name in self.names, f'Missing artifact: {name}')
        return self.archive.read(name) if self.archive else (self.path / name).read_bytes()

    def text(self, name):
        return self.read(name).decode('utf-8-sig')

    def json(self, name):
        return json.loads(self.text(name))

    def manifest(self):
        if 'SHA256SUMS' not in self.names:
            return 'absent; bytes are not checked against a manifest'
        hashes = {}
        for line in self.text('SHA256SUMS').splitlines():
            match = re.fullmatch(r'([0-9a-f]{64})  (.+)', line)
            require(match is not None, 'Malformed SHA256SUMS entry')
            digest, name = match.groups()
            safe_name(name)
            require(name not in hashes, f'Duplicate manifest entry: {name}')
            hashes[name] = digest
        require(set(hashes) == self.names - {'SHA256SUMS'},
                'Manifest must cover every file except SHA256SUMS')
        for name, digest in hashes.items():
            require(hashlib.sha256(self.read(name)).hexdigest() == digest,
                    f'SHA-256 mismatch: {name}')
        return f'verified {len(hashes)} files'


def verify(source):
    manifest = source.manifest()
    experiment = source.json('experiment.json')
    report = source.json('report.json')
    require(experiment['status'] in ('complete', 'incomplete', 'interrupted'),
            'Campaign is not finalized')
    require(experiment['thresholds'] == benchmark.THRESHOLDS,
            'Recorded thresholds differ from the repository criteria')
    modes = tuple(experiment['modes'])
    require(modes in (benchmark.MODES, benchmark.MODES[:2]), 'Unexpected policy modes')
    jobs = experiment['jobs']
    require(bool(jobs), 'Campaign has no planned jobs')
    first = jobs[0]
    seed = first['config']['apps'][next(iter(benchmark.APPS))]['seed']
    if first['profile'] != 'soak':
        seed -= first['pair'] - 1
    expected = benchmark.plan(experiment['profiles'], experiment['repeats'],
                              experiment['seconds'], experiment['soak_seconds'], seed, modes)
    fields = ('id', 'profile', 'pair', 'mode', 'config')
    require([{k: j[k] for k in fields} for j in jobs]
            == [{k: j[k] for k in fields} for j in expected],
            'Planned jobs, order, or workload configuration changed')
    require(all(j['status'] in ('complete', 'failed', 'interrupted', 'pending') for j in jobs),
            'Campaign contains an unfinished running job or unknown status')
    require(experiment['status'] != 'complete' or all(j['status'] == 'complete' for j in jobs),
            'Complete campaign contains incomplete jobs')

    replayed, usage_checked = 0, 0
    for job in jobs:
        prefix = safe_name(job['id']) + '/'
        api_files = sorted(name for name in source.names
                           if re.fullmatch(re.escape(prefix) + r'api-\d+/report\.json', name))
        if 'api' in job:
            usage = policy.usage_summary([source.json(name) for name in api_files],
                                         job['api']['requests'])
            require(usage == job['api'], f'{job["id"]}: API accounting differs')
            usage_checked += 1
        else:
            require(not api_files, f'{job["id"]}: API reports lack campaign accounting')
        if job['status'] != 'complete':
            continue
        require(source.json(prefix + 'benchmark-result.json') == job,
                f'{job["id"]}: saved job differs from campaign')
        local = source.json(prefix + 'report.json')
        require(local['passed'] and all(local['checks'].values()) and all(job['checks'].values()),
                f'{job["id"]}: complete job has failed checks')
        apps = {name: policy.workload_summary(source.text(prefix + name + '.log'), config)
                for name, config in job['config']['apps'].items()}
        require(apps == local['applications_metrics'], f'{job["id"]}: app summaries differ')
        records = [json.loads(line) for line in source.text(prefix + 'stream.ndjson').splitlines()]
        memory = benchmark.memory_metrics(records, min(a['elapsed_seconds'] for a in apps.values()))
        require({**memory, 'apps': apps} == job['metrics'], f'{job["id"]}: measured metrics differ')
        if job['profile'] == 'pressure':
            require(memory['min_free_percent'] < 25 and memory['pressure_private_peak_mib'] >= 330,
                    f'{job["id"]}: pressure was not exercised')
        if job['profile'] == 'soak':
            require(all(a['elapsed_seconds'] >= experiment['soak_seconds'] - 1 for a in apps.values()),
                    f'{job["id"]}: soak duration was not reached')
        replayed += 1

    require(benchmark.aggregate(experiment) == report, 'Recomputed aggregate differs from report.json')
    print(f'Evidence agrees: {replayed} completed jobs replayed; {usage_checked} API summaries checked.')
    print(f'Manifest: {manifest}.')
    print(f'Campaign: {experiment["status"]}; jobs {report["complete_jobs"]}/{report["expected_jobs"]}; '
          f'valid groups {report["included_pairs"]}/{report["expected_pairs"]}.')
    print(f'AI policies confirmed: {report["ai_confirmed"]}; verdict: {report["verdict"]}.')
    print('Scope: recomputed exported app/memory metrics, accounting and comparisons. '
          'Recorded control checks and binary provenance are not independently re-executed; '
          'a self-contained hash manifest establishes consistency, not authenticity.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('evidence', type=Path)
    args = parser.parse_args()
    source = None
    try:
        source = Evidence(args.evidence)
        verify(source)
    except (OSError, ValueError, KeyError, TypeError, zipfile.BadZipFile) as error:
        print(f'Evidence verification failed: {error}', file=sys.stderr)
        return 1
    finally:
        if source:
            source.close()
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
