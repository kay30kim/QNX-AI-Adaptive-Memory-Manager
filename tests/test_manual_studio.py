import copy
from contextlib import redirect_stderr, redirect_stdout
import io
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts' / 'manual'))
import manual_studio as studio


class ManualStudioTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='manual-studio-test-')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name) / 'Repository with spaces'
        self.root.mkdir()
        self.identity = self.root / 'client identity'
        self.known_hosts = self.root / 'pinned known hosts'
        self.identity.write_text('test fixture; not a private key', encoding='utf-8')
        self.known_hosts.write_text('test fixture; not a host key', encoding='utf-8')
        self.current_process = {'created': 123456789, 'executable': 'C:/Program Files/QEMU/qemu.exe'}
        self.session = {'schema': 1, 'owner': 'manual_qnx.py', 'status': 'ready',
                        'host': '127.0.0.1', 'user': 'root', 'port': 2244,
                        'identity': str(self.identity), 'known_hosts': str(self.known_hosts),
                        'ctlpath': '/proc/boot/memgovctl', 'qemu_pid': 4321,
                        'process_identity': copy.deepcopy(self.current_process)}
        self.session_path = self.root / 'manual session.json'
        self.save_session(self.session)
        self.executable = self.root / 'host/memgov-studio/target/release/memgov-studio.exe'
        self.executable.parent.mkdir(parents=True)
        self.executable.write_bytes(b'unit test placeholder; never executed')
        self.secret = 'unit-test-key-DO-NOT-EMIT'
        self.environment = {'UNIT_TEST_MARKER': 'preserve this value'}
        for attribute in ('run', 'call', 'Popen'):
            guard = patch.object(studio.subprocess, attribute,
                                 side_effect=AssertionError('Unexpected real child process'))
            mock = guard.start()
            self.addCleanup(guard.stop)
            setattr(self, attribute, mock)
        process = patch.object(studio, 'process_identity', return_value=self.current_process)
        self.process = process.start()
        self.addCleanup(process.stop)
        root = patch.object(studio, 'ROOT', self.root)
        root.start()
        self.addCleanup(root.stop)

    def save_session(self, session):
        self.session_path.write_text(json.dumps(session), encoding='utf-8-sig')

    def argument(self, command, name):
        return command[command.index(name) + 1]

    def main(self, *arguments, env=None):
        output = io.StringIO()
        with patch.object(sys, 'argv', ['manual-studio', '--session', str(self.session_path),
                                       *arguments]), \
                patch.dict(studio.os.environ, self.environment if env is None else env, clear=True), \
                redirect_stdout(output):
            result = studio.main()
        return result, output.getvalue()

    def ready_probe(self):
        self.run.side_effect = None
        self.run.return_value = subprocess.CompletedProcess([], 0, b'{"type": "hello", "version": 4}\n', b'')
        self.call.side_effect = None
        self.call.return_value = 17

    def test_session_accepts_ready_or_starting_with_verified_process_identity(self):
        for status in ('starting', 'ready'):
            with self.subTest(status=status):
                self.session['status'] = status
                self.save_session(self.session)
                self.assertEqual(studio.load_session(self.session_path), self.session)
                self.process.assert_called_with(4321)
        self.run.assert_not_called()
        self.call.assert_not_called()

    def test_invalid_session_metadata_is_rejected_before_process_lookup(self):
        changes = [('schema', 2), ('owner', 'another-launcher'), ('status', 'stopped'),
                   ('host', '192.0.2.1'), ('user', 'qnxuser'), ('port', True),
                   ('port', '2244'), ('port', 1023), ('port', 65536),
                   ('ctlpath', '/tmp/memgovctl')]
        for field, value in changes:
            with self.subTest(field=field, value=value):
                session = {**self.session, field: value}
                self.save_session(session)
                with self.assertRaises(ValueError):
                    studio.load_session(self.session_path)
        self.process.assert_not_called()

    def test_malformed_session_shapes_and_pid_are_rejected_without_os_lookup(self):
        malformed = [[], None, 'session']
        for field in ('identity', 'known_hosts', 'process_identity'):
            session = copy.deepcopy(self.session)
            del session[field]
            malformed.append(session)
        for field, value in [('qemu_pid', None), ('qemu_pid', '4321'), ('qemu_pid', 0),
                             ('qemu_pid', -1), ('qemu_pid', True), ('process_identity', {}),
                             ('process_identity', {'created': 123456789}),
                             ('identity', None), ('known_hosts', {}),
                             ('process_identity', {**self.current_process, 'created': True}),
                             ('process_identity', {**self.current_process, 'executable': None})]:
            malformed.append({**self.session, field: value})
        for index, session in enumerate(malformed):
            with self.subTest(case=index):
                self.save_session(session)
                with self.assertRaises(ValueError):
                    studio.load_session(self.session_path)
        self.process.assert_not_called()

    def test_missing_ssh_files_are_rejected_before_process_lookup(self):
        for field in ('identity', 'known_hosts'):
            with self.subTest(field=field):
                self.save_session({**self.session, field: str(self.root / 'missing input')})
                with self.assertRaises(ValueError):
                    studio.load_session(self.session_path)
        self.process.assert_not_called()

    def test_stale_or_reused_pid_and_changed_executable_are_rejected(self):
        identities = [None, {**self.current_process, 'created': 123456790},
                      {**self.current_process, 'executable': 'C:/unrelated.exe'}]
        for current in identities:
            with self.subTest(current=current):
                self.process.return_value = current
                with self.assertRaisesRegex(ValueError, 'no longer running'):
                    studio.load_session(self.session_path)
                self.process.assert_called_with(4321)
        self.run.assert_not_called()
        self.call.assert_not_called()

    def test_advisor_json_preserves_paths_with_spaces_and_non_ascii(self):
        sessions = self.root / 'recordings with spaces/한글'
        python = 'C:/Program Files/Test Runtime/python.exe'
        with patch.object(sys, 'executable', python):
            command = studio.studio_arguments(self.session, http_port=8877, name='manual run',
                                              sessions=sessions, api=True, model='unit-model:1',
                                              observe=False)
        self.assertEqual(command[0], str(self.executable))
        self.assertEqual(self.argument(command, '--identity'), str(self.identity))
        self.assertEqual(self.argument(command, '--known-hosts'), str(self.known_hosts))
        self.assertEqual(self.argument(command, '--sessions'), str(sessions))
        self.assertEqual(self.argument(command, '--http'), '127.0.0.1:8877')
        advisor = json.loads(self.argument(command, '--advisor-command'))
        self.assertEqual(advisor, [python, str(self.root / 'host/studio_openai_advisor.py'),
                                   '--out', str(sessions / 'manual run-api'),
                                   '--model', 'unit-model:1', '--timeout', '25'])
        self.assertEqual(self.argument(command, '--advisor-deadline-ms'), '30000')
        self.assertNotIn('--no-optimizer', command)
        self.assertNotIn(self.secret, json.dumps(command))

    def test_observe_and_duration_flags_do_not_enable_external_advisor(self):
        command = studio.studio_arguments(self.session, http_port=8765, name='observe',
                                          sessions=self.root, api=False, model='unused',
                                          observe=True, duration=12.5)
        self.assertIn('--no-optimizer', command)
        self.assertEqual(self.argument(command, '--duration'), '12.5')
        self.assertNotIn('--advisor-command', command)
        self.assertNotIn('--advisor-deadline-ms', command)

    def test_no_api_launch_strips_key_and_keeps_solver_available(self):
        for flags, key in [((), None), (('--no-api',), self.secret), ((), ' \t')]:
            with self.subTest(flags=flags, key=key):
                self.ready_probe()
                self.run.reset_mock()
                self.call.reset_mock()
                environment = dict(self.environment)
                if key is not None:
                    environment['OPENAI_API_KEY'] = key
                result, output = self.main('--no-browser', *flags, env=environment)
                self.assertEqual(result, 17)
                self.run.assert_called_once()
                self.call.assert_called_once()
                command = self.call.call_args.args[0]
                self.assertNotEqual(command[0], str(self.executable))
                self.assertEqual(Path(command[0]).read_bytes(), self.executable.read_bytes())
                self.assertTrue(Path(command[0]).is_relative_to(self.root / '.build/manual-studio'))
                self.assertNotIn('--advisor-command', command)
                self.assertNotIn('--no-optimizer', command)
                self.assertNotIn('--open', command)
                self.assertEqual(self.call.call_args.kwargs['env'], self.environment)
                self.assertEqual(self.run.call_args.kwargs['env'], self.environment)
                self.assertNotIn(self.secret, output)
                self.assertIn('Real OpenAI: off', output)
        self.Popen.assert_not_called()

    def test_api_launch_only_configures_advisor_and_opens_studio(self):
        self.ready_probe()
        result, output = self.main(env={**self.environment, 'OPENAI_API_KEY': self.secret})
        self.assertEqual(result, 17)
        self.run.assert_called_once()
        self.call.assert_called_once()
        command = self.call.call_args.args[0]
        self.assertNotEqual(command[0], str(self.executable))
        self.assertEqual(Path(command[0]).read_bytes(), self.executable.read_bytes())
        self.assertIn('--open', command)
        self.assertIn('--advisor-command', command)
        self.assertIsNone(self.call.call_args.kwargs['env'])
        self.assertEqual(self.run.call_args.kwargs['env'], self.environment)
        self.assertNotIn(self.secret, json.dumps(command))
        self.assertNotIn(self.secret, output)
        self.assertIn('only Ask AI once sends one request', output)
        self.Popen.assert_not_called()

    def test_readiness_probe_uses_pinned_identity_and_bounded_timeout(self):
        self.ready_probe()
        self.main('--no-browser')
        command = self.run.call_args.args[0]
        self.assertEqual(command[0], 'ssh')
        self.assertIn('StrictHostKeyChecking=yes', command)
        self.assertIn('IdentitiesOnly=yes', command)
        self.assertIn('BatchMode=yes', command)
        self.assertIn('UserKnownHostsFile=' + str(self.known_hosts), command)
        self.assertEqual(self.argument(command, '-i'), str(self.identity))
        self.assertEqual(self.argument(command, '-p'), '2244')
        self.assertEqual(command[-2:], ['root@127.0.0.1', '/proc/boot/memgovctl status'])
        self.assertEqual(self.run.call_args.kwargs['timeout'], 12)

    def test_running_copy_is_independent_of_future_builds(self):
        before = self.executable.read_bytes()
        first = studio.stage_executable(self.executable, 'first')
        self.executable.write_bytes(b'next build')
        second = studio.stage_executable(self.executable, 'second')
        self.assertEqual(first.read_bytes(), before)
        self.assertEqual(second.read_bytes(), b'next build')
        self.assertNotEqual(first, second)

    def test_shell_uses_pinned_ssh_without_probe_or_studio(self):
        self.call.side_effect = None
        self.call.return_value = 17
        result, output = self.main('--shell', env={**self.environment, 'OPENAI_API_KEY': self.secret})
        self.assertEqual(result, 17)
        self.call.assert_called_once()
        command = self.call.call_args.args[0]
        self.assertEqual(command[0], 'ssh')
        self.assertEqual(command[-1], 'root@127.0.0.1')
        self.assertIn('StrictHostKeyChecking=yes', command)
        self.assertIn('UserKnownHostsFile=' + str(self.known_hosts), command)
        self.assertEqual(self.call.call_args.kwargs['env'], self.environment)
        self.assertNotIn(self.secret, output)
        self.run.assert_not_called()
        self.Popen.assert_not_called()

    def test_unready_governor_or_timeout_prevents_studio_launch(self):
        self.run.side_effect = None
        responses = [(1, b'{"type":"hello","version":4}'), (0, b'not a status'),
                     (0, b'{"type":"status","version":4}'),
                     (0, b'{"type":"hello","version":3}'), (0, b'{"type":"hello"}'),
                     (0, b'[]'), (0, b'null'), (0, b'\xff')]
        for code, stdout in responses:
            with self.subTest(code=code, stdout=stdout):
                self.run.return_value = subprocess.CompletedProcess([], code, stdout, b'')
                with self.assertRaisesRegex(ValueError, 'governor is not ready'):
                    self.main('--no-browser')
        self.run.side_effect = subprocess.TimeoutExpired('mock ssh', 12)
        with self.assertRaises(subprocess.TimeoutExpired):
            self.main('--no-browser')
        self.call.assert_not_called()

    def test_missing_studio_executable_prevents_launch(self):
        self.ready_probe()
        self.executable.unlink()
        with self.assertRaisesRegex(ValueError, 'executable is missing'):
            self.main('--no-browser')
        self.call.assert_not_called()

    def test_invalid_cli_bounds_fail_before_session_or_process_access(self):
        arguments = [('--http-port', '1023'), ('--http-port', '65536'),
                     ('--duration', '0'), ('--duration', '-1'), ('--duration', '86401'),
                     ('--duration', 'nan'), ('--duration', 'inf')]
        for flags in arguments:
            with self.subTest(flags=flags), redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as stopped:
                    self.main(*flags)
                self.assertEqual(stopped.exception.code, 2)
        self.process.assert_not_called()
        self.run.assert_not_called()
        self.call.assert_not_called()


if __name__ == '__main__':
    unittest.main(verbosity=2)
