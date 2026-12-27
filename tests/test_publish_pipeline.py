"""publish-release pipeline: frozen manifest contract, decoding and shared PC transport."""
import importlib.util
import os
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
PIPELINE = ROOT / 'vm' / 'bridge' / 'pipelines' / 'publish-release.py'


class PublishPipelineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        home = Path(cls.tmp.name)
        cfg = home / 'publish.env'
        cfg.write_text('\n'.join([
            'RELEASE_SSH=user@example.com',
            'RELEASE_WEB_DIR=/srv/example',
            'RELEASE_BASE_URL=https://example.test/dl',
            'RELEASE_ZIP_NAME=App-V{version}-win-x64.zip',
            'RELEASE_PAGE_URL=https://example.test/download',
        ]) + '\n', encoding='utf-8')
        cls.env = mock.patch.dict(os.environ, {
            'ML_VM_HOME': str(home),
            'ML_BRIDGE_HOME': str(home / 'bridge'),
            'PC_TOOL_DIR': r'D:\tool',
            'MUSELINK_PUBLISH_CONFIG': str(cfg),
        }, clear=False)
        cls.env.start()
        cls.path_before = list(sys.path)
        sys.path.insert(0, str(ROOT / 'vm'))
        spec = importlib.util.spec_from_file_location('publish_release_under_test', PIPELINE)
        cls.mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(cls.mod)

    @classmethod
    def tearDownClass(cls):
        sys.path[:] = cls.path_before
        sys.modules.pop('publish_release_under_test', None)
        cls.env.stop()
        cls.tmp.cleanup()

    def test_frozen_manifest_requires_exact_six_keys(self):
        base = {
            'version': '1.2.3',
            'publishedAt': '2026-01-01T00:00:00Z',
            'url': 'https://example.test/dl/App-V1.2.3-win-x64.zip',
            'sha256': 'a' * 64,
            'size': 123,
            'notes': 'notes',
        }
        self.assertIsNone(self.mod.manifest_key_error(base))
        self.assertEqual(self.mod.PAGE_URL, 'https://example.test/download')
        err = self.mod.manifest_key_error(dict(base, setup={'url': 'https://example.test/setup.exe'}))
        self.assertIn('frozen six', err)
        missing = dict(base)
        missing.pop('notes')
        self.assertIn('frozen six', self.mod.manifest_key_error(missing))

    def test_decode_output_mixed_utf8_and_gb18030(self):
        raw = b'ok\n' + '中文'.encode('gb18030') + b'\n' + '完成'.encode('utf-8') + b'\n'
        self.assertEqual(self.mod.decode_output(raw), 'ok\n中文\n完成\n')
        self.assertEqual(self.mod.decode_output('already text'), 'already text')
        self.assertEqual(self.mod.decode_output(b''), '')

    def test_run_uses_binary_capture_and_utf8_input(self):
        done = SimpleNamespace(returncode=0, stdout=b'out\n', stderr=b'err\n')
        with mock.patch.object(self.mod.subprocess, 'run', return_value=done) as run:
            rc, out, err = self.mod.run(['cmd'], input_text='中文', timeout=5)
        self.assertEqual((rc, out, err), (0, 'out\n', 'err\n'))
        argv, kwargs = run.call_args
        self.assertEqual(argv[0], ['cmd'])
        self.assertEqual(kwargs['input'], '中文'.encode('utf-8'))
        self.assertNotIn('text', kwargs)
        self.assertEqual(kwargs['timeout'], 5)

    def test_pc_transport_uses_pc_sh_entry_point(self):
        self.assertTrue(self.mod.PC_SH.endswith('pc.sh'))
        with mock.patch.object(self.mod, 'run', return_value=(0, 'ok', '')) as run:
            rc, out, err = self.mod.pc_ps('Get-Date')
        self.assertEqual((rc, out, err), (0, 'ok', ''))
        run.assert_called_once_with([self.mod.PC_SH, 'ps', 'Get-Date'], timeout=120)
        with mock.patch.object(self.mod, 'run', return_value=(0, '', '')) as run:
            path = self.mod.pc_put_json({'paths': ['x']}, 'publish-facts-args.json')
        cmd = run.call_args.args[0]
        self.assertEqual(cmd[:2], [self.mod.PC_SH, 'scp-to'])
        self.assertTrue(cmd[3].endswith('D:/tool/publish-facts-args.json'))
        self.assertEqual(path, r'D:\tool\publish-facts-args.json')

    def test_source_enforces_contract_and_uses_pc_sh(self):
        src = PIPELINE.read_text(encoding='utf-8')
        self.assertIn('manifest_key_error(manifest)', src)
        self.assertIn('manifest_key_error(live)', src)
        self.assertNotIn('manifest["setup"]', src)
        self.assertIn('PC_SH', src)
        self.assertIn('pc.sh', src)
        self.assertIn('[PC_SH, "ssh", "schtasks /Run /TN bridge-publish-upload"]', src)
        self.assertNotIn('long' + 'link', src.lower())
        self.assertNotIn('wechatSupport', src)


if __name__ == '__main__':
    unittest.main()
