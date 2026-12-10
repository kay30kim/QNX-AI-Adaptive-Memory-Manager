import importlib.util
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('manual_qnx', ROOT / 'scripts/manual/manual_qnx.py')
manual = importlib.util.module_from_spec(spec)
spec.loader.exec_module(manual)


class ManualTests(unittest.TestCase):
    def test_built_guest_scripts_have_unix_shebangs_and_complete_manual_inputs(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / 'repo'
            vm = root.parent / 'qnx-hello-vm/output/build'
            vm.mkdir(parents=True)
            (root / '.build/qnx').mkdir(parents=True)
            (root / 'config').mkdir()
            out = root / 'out'
            out.mkdir()
            sdk = root / 'sdk-env.bat'
            sdk.write_text('fake SDK; subprocess is mocked')
            (root / 'qnx.local.json').write_text(json.dumps({'SdkEnv': str(sdk)}))
            (vm / 'ifs.build').write_text('[image=20m]\n/proc/boot/hello\nstartup.sh=output/build/startup.sh\n')
            (vm / 'startup.sh').write_text('on  -d -t /dev/ser1 ksh -l\n /system/bin/sshd -f /system/etc/ssh/sshd_config\n')
            names = ('memgov', 'memgovctl', 'memgov-guard', 'memgov_policy_test', 'memory_workload',
                     'memload', 'cluster', 'nav-cache', 'mem-hog', 'tile-service', 'ota-verify')
            for name in names:
                (root / '.build/qnx' / name).write_bytes(b'fake ELF')
            for name in ('multi', 'cockpit', 'battery', 'static', 'elastic'):
                (root / 'config' / f'memgov-{name}.conf').write_text('rule=example:normal')
            key = root / 'key'
            key.write_text('fake private key')
            Path(str(key) + '.pub').write_text('ssh-ed25519 fake-public-key')
            with patch.object(manual, 'ROOT', root), patch.object(manual.subprocess, 'run'):
                manual.build_image(out, key, key)
            for name in ('startup.sh', 'manual-setup.sh', 'run-safety', 'run-nav', 'run-media',
                         'run-pressure', 'reset-manual-apps'):
                data = (out / name).read_bytes()
                self.assertNotIn(b'\r', data, name)
                if name != 'startup.sh':
                    self.assertTrue(data.startswith(b'#!/bin/sh\n'), name)
            build = (out / 'manual.build').read_text()
            self.assertIn('/proc/boot/cockpit-nav-cache=', build)
            self.assertIn('/proc/boot/nav-cache=', build)
            self.assertNotIn('[type=link] /proc/boot/nav-cache', build)
            self.assertEqual((out / 'ota-fixture.bin').stat().st_size, 8388645)
            self.assertIn('SetEnv PATH=/proc/boot:', (out / 'sshd.conf').read_text())

    @unittest.skipUnless(os.name == 'nt', 'Windows process lifetime check')
    def test_process_identity_does_not_reuse_an_exited_child(self):
        process = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)'])
        try:
            self.assertIsNotNone(manual.process_identity(process.pid))
        finally:
            process.terminate()
            process.wait(timeout=5)
        self.assertIsNone(manual.process_identity(process.pid))

    def test_vm_is_snapshot_and_ssh_exposes_only_loopback(self):
        args = manual.qemu_arguments(Path('output'), Path('original.vmdk'), 2244, 1024, False)
        self.assertIn('-snapshot', args)
        self.assertIn('file=original.vmdk,if=ide', args)
        self.assertIn('user,id=manual,hostfwd=tcp:127.0.0.1:2244-:22', args)
        self.assertIn('virtio-net-pci,netdev=manual', args)
        self.assertIn('-nographic', args)
        self.assertNotIn('-daemonize', args)

    def test_headless_console_is_a_log_not_stdio(self):
        args = manual.qemu_arguments(Path('output'), Path('disk.vmdk'), 2244, 512, True)
        self.assertNotIn('-nographic', args)
        self.assertEqual(args[args.index('-monitor') + 1], 'none')
        self.assertTrue(args[args.index('-serial') + 1].startswith('file:'))

    def test_startup_retains_mounts_and_network_but_replaces_shell_and_sshd(self):
        original = '#!/bin/sh\non  -d -t /dev/ser1 ksh -l\nmount_fs.sh\nstart_net.sh\n /system/bin/sshd -f /system/etc/ssh/sshd_config\n'
        updated = manual.transform_startup(original)
        self.assertIn('mount_fs.sh', updated)
        self.assertIn('start_net.sh', updated)
        self.assertNotIn('on  -d -t', updated)
        self.assertNotIn('sshd -f /system/etc', updated)
        self.assertEqual(updated.count('/proc/boot/sh /proc/boot/manual-setup.sh'), 1)
        with self.assertRaises(ValueError):
            manual.transform_startup('different image')

    def test_boot_starts_only_service_not_workloads(self):
        script = manual.setup_script()
        self.assertIn('/proc/boot/memgov-guard -- /proc/boot/memgov', script)
        commands = [line for line in script.splitlines() if not line.startswith('echo')]
        self.assertFalse(any('run-safety' in line or 'memory_workload' in line or 'run-pressure' in line for line in commands))
        self.assertIn('on -d -t /dev/ser1 ksh -l', commands)

    def test_ssh_auth_pins_host_key_and_identity(self):
        session = {'host':'127.0.0.1', 'port':2244, 'user':'root',
                   'identity':'private-key', 'known_hosts':'pinned-hosts'}
        args = manual.ssh_arguments(session, 'pidin info')
        self.assertIn('StrictHostKeyChecking=yes', args)
        self.assertIn('UserKnownHostsFile=pinned-hosts', args)
        self.assertIn('IdentitiesOnly=yes', args)
        self.assertEqual(args[-2:], ['root@127.0.0.1', 'pidin info'])

    def test_stop_refuses_pid_reuse(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'session.json'
            value = {'owner':'manual_qnx.py', 'qemu_pid':123,
                     'process_identity':{'created':10, 'executable':'qemu.exe'}}
            path.write_text(json.dumps(value))
            with patch.object(manual, 'process_identity', return_value={'created':11, 'executable':'qemu.exe'}), \
                    patch.object(manual.subprocess, 'run') as run:
                with self.assertRaises(ValueError):
                    manual.stop_session(path)
                run.assert_not_called()
                self.assertEqual(json.loads(path.read_text()), value)

    def test_stop_targets_only_verified_pid(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / 'session.json'
            identity = {'created':10, 'executable':'qemu.exe'}
            path.write_text(json.dumps({'owner':'manual_qnx.py', 'qemu_pid':123, 'process_identity':identity}))
            with patch.object(manual, 'process_identity', return_value=identity), patch.object(manual.subprocess, 'run') as run:
                manual.stop_session(path)
                run.assert_called_once_with(['taskkill', '/PID', '123', '/F'], check=True)
                self.assertEqual(json.loads(path.read_text())['status'], 'stopped')


if __name__ == '__main__':
    unittest.main()
