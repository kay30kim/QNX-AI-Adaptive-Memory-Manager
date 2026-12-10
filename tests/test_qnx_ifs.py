from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/'host'))
import qnx_ifs


class IfsTests(unittest.TestCase):
    def test_shared_manifest_preserves_modes_and_isolates_experiment_startup(self):
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary)
            entry = out/'case.sh'
            entry.write_text('#!/bin/sh\n')
            base = '/proc/boot/hello\n    /proc/boot/startup.sh\n'
            files = {'case.sh':(entry, '0444')}
            text = qnx_ifs.image_text(base, files, entry='case.sh')
            self.assertIn('/proc/boot/sh /proc/boot/case.sh\n', text)
            self.assertIn('perms=0444', text)
            self.assertNotIn('    /proc/boot/startup.sh', text)
            manual = qnx_ifs.image_text(base, files, interactive=True)
            self.assertIn('    /proc/boot/startup.sh', manual)
            self.assertEqual(base, '/proc/boot/hello\n    /proc/boot/startup.sh\n')

    def test_build_does_not_pass_api_credentials_to_sdk(self):
        with tempfile.TemporaryDirectory() as temporary:
            out = Path(temporary)
            source = out/'case.sh'
            source.write_text('#!/bin/sh\n')
            with patch.object(qnx_ifs, 'VM', out), \
                 patch.dict(qnx_ifs.os.environ, {'OPENAI_API_KEY':'test-only-secret'}), \
                 patch.object(qnx_ifs.subprocess, 'run') as run:
                image = qnx_ifs.build(out, 'test', {'case.sh':source}, entry='case.sh',
                    base='/proc/boot/hello\n', sdk=out/'qnxsdp-env.bat')
            self.assertEqual(image, out/'test.bin')
            self.assertNotIn('OPENAI_API_KEY', run.call_args.kwargs['env'])
            self.assertNotIn('test-only-secret', (out/'build.cmd').read_text())
            self.assertIn('mkifs', (out/'build.cmd').read_text())

    def test_missing_binary_fails_before_build_and_guest_paths_cannot_escape(self):
        with tempfile.TemporaryDirectory() as temporary:
            missing = Path(temporary)/'missing'
            with self.assertRaises(FileNotFoundError):
                qnx_ifs.image_text('', {'program':missing})
            with self.assertRaises(ValueError):
                qnx_ifs.image_text('', {'../program':missing})


if __name__ == '__main__':
    unittest.main()
