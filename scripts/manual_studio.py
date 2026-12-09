"""Connect the live Studio or an interactive shell to a manual QNX session."""
import argparse
from datetime import datetime, timezone
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import uuid

from manual_qnx import ROOT, SESSION, process_identity, same_process, ssh_arguments


def load_session(path):
    session = json.loads(path.read_text(encoding='utf-8-sig'))
    if (type(session) is not dict or session.get('schema') != 1 or session.get('owner') != 'manual_qnx.py'
            or session.get('status') not in ('starting', 'ready')
            or session.get('host') != '127.0.0.1' or session.get('user') != 'root'
            or type(session.get('port')) is not int or not 1024 <= session['port'] <= 65535
            or session.get('ctlpath') != '/proc/boot/memgovctl'):
        raise ValueError('Not a running manual QNX session; start start-manual-qnx.ps1 first')
    for field in ('identity', 'known_hosts'):
        if not isinstance(session.get(field), str) or not Path(session[field]).is_file():
            raise ValueError('Missing session ' + field)
    pid = session.get('qemu_pid')
    recorded = session.get('process_identity')
    if (type(pid) is not int or pid <= 0 or type(recorded) is not dict
            or type(recorded.get('created')) is not int or recorded['created'] <= 0
            or not isinstance(recorded.get('executable'), str) or not recorded['executable']):
        raise ValueError('Missing QEMU process identity')
    if not same_process(session, process_identity(pid)):
        raise ValueError('The recorded QEMU process is no longer running')
    return session


def studio_arguments(session, *, http_port, name, sessions, api, model, observe, duration=None):
    executable = ROOT / 'host/memgov-studio/target/release/memgov-studio.exe'
    command = [str(executable), 'live', '--host', session['host'], '--port', str(session['port']),
               '--user', session['user'], '--identity', session['identity'],
               '--known-hosts', session['known_hosts'], '--ctl', session['ctlpath'],
               '--http', f'127.0.0.1:{http_port}', '--record', name, '--sessions', str(sessions)]
    if observe:
        command.append('--no-optimizer')
    if duration is not None:
        command.extend(['--duration', str(duration)])
    if api:
        advisor = [sys.executable, str(ROOT / 'host/studio_openai_advisor.py'),
                   '--out', str(sessions / (name + '-api')), '--model', model, '--timeout', '25']
        command.extend(['--advisor-command', json.dumps(advisor), '--advisor-deadline-ms', '30000'])
    return command


def stage_executable(source, name):
    # Windows locks a running executable. A private copy leaves Cargo's output
    # available for rebuilding while an older live session is still running.
    directory = ROOT / '.build/manual-studio' / name
    directory.mkdir(parents=True, exist_ok=False)
    target = directory / 'memgov-studio.exe'
    shutil.copy2(source, target)
    return target


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--session', type=Path, default=SESSION)
    parser.add_argument('--http-port', type=int, default=8765)
    parser.add_argument('--no-api', action='store_true')
    parser.add_argument('--model', default=os.environ.get('OPENAI_MODEL', 'gpt-6.1-terra'))
    parser.add_argument('--observe', action='store_true')
    parser.add_argument('--no-browser', action='store_true')
    parser.add_argument('--shell', action='store_true')
    parser.add_argument('--duration', type=float)
    args = parser.parse_args()
    if not 1024 <= args.http_port <= 65535 or (args.duration is not None and not 0 < args.duration <= 86400):
        parser.error('Invalid HTTP port or duration')
    session = load_session(args.session.resolve())
    safe_env = {k: v for k, v in os.environ.items() if k != 'OPENAI_API_KEY'}
    if args.shell:
        print('Interactive QNX shell. Type exit to disconnect; the VM keeps running.', flush=True)
        return subprocess.call(ssh_arguments(session), env=safe_env)
    checked = subprocess.run(ssh_arguments(session, '/proc/boot/memgovctl status'),
                             env=safe_env, capture_output=True, timeout=12)
    try:
        status = json.loads(checked.stdout)
    except (ValueError, UnicodeDecodeError):
        status = {}
    if checked.returncode or type(status) is not dict or status.get('type') != 'hello' or status.get('version') != 4:
        raise ValueError('QNX governor is not ready. Wait for "QNX manual lab ready" in its console.')
    api = not args.no_api and bool(os.environ.get('OPENAI_API_KEY', '').strip())
    name = datetime.now(timezone.utc).strftime('%Y%m%d-%H%M%S') + '-manual-' + uuid.uuid4().hex[:6]
    sessions = ROOT / 'measurements/manual-studio'
    command = studio_arguments(session, http_port=args.http_port, name=name, sessions=sessions,
                               api=api, model=args.model, observe=args.observe, duration=args.duration)
    if not Path(command[0]).is_file():
        raise ValueError('Studio executable is missing. Rerun start-manual-studio.ps1 without -NoBuild.')
    command[0] = str(stage_executable(command[0], name))
    if not args.no_browser:
        command.append('--open')
    print(f'Live Studio: http://127.0.0.1:{args.http_port}/', flush=True)
    print('Recordings folder: ' + str(sessions), flush=True)
    print('Real OpenAI: ' + ('ready; only Ask AI once sends one request' if api
                            else 'off (NoApi or no OPENAI_API_KEY); Solver remains available'), flush=True)
    print('Start applications in QNX: run-safety &  run-nav &  run-media &', flush=True)
    print('For matched baseline/managed runs, use the same Scenario battery case in each mode.', flush=True)
    # The key stays on the host. Studio strips it from SSH children and passes it
    # only to the explicitly requested advisor child; no API call is made here.
    return subprocess.call(command, cwd=ROOT, env=None if api else safe_env)


if __name__ == '__main__':
    try:
        raise SystemExit(main())
    except KeyboardInterrupt:
        print('Manual Studio stopped.', file=sys.stderr)
        raise SystemExit(130)
    except (ValueError, OSError, subprocess.TimeoutExpired) as exc:
        print('Manual Studio: ' + str(exc), file=sys.stderr)
        raise SystemExit(2)
