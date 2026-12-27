"""Public tree: transport adapter is separate, SSH-only, and has no private transport text."""
from pathlib import Path
import subprocess
import unittest

ROOT = Path(__file__).resolve().parents[1]
COMMON = ROOT / 'vm' / 'lib' / 'muselink-common.sh'
TRANSPORT = ROOT / 'vm' / 'lib' / 'muselink-transport.sh'
EXECUTOR = ROOT / 'vm' / 'executor.sh'
PC_SH = ROOT / 'vm' / 'pc.sh'
SERVICE = ROOT / 'vm' / 'bridge' / 'bridge-service.py'
PIPELINE = ROOT / 'vm' / 'bridge' / 'pipelines' / 'publish-release.py'

FORBIDDEN = (
    ('long' + 'link').encode(),
    ('muse_' + 'long' + 'link').encode(),
    ('workspace/tools/bin/' + 'long' + 'link').encode(),
)


def tracked_files():
    try:
        out = subprocess.check_output(
            ['git', 'ls-files', '--cached', '--others', '--exclude-standard'],
            cwd=ROOT, stderr=subprocess.DEVNULL)
        paths = [ROOT / p for p in out.decode('utf-8').splitlines() if p]
    except Exception:
        paths = [p for p in ROOT.rglob('*') if p.is_file()]
    return [p for p in paths if p.is_file() and '.git' not in p.parts]


class TransportSplitTests(unittest.TestCase):
    def test_public_tree_contains_no_private_transport_token(self):
        hits = []
        for path in tracked_files():
            data = path.read_bytes().lower()
            for token in FORBIDDEN:
                if token in data:
                    hits.append(f'{path.relative_to(ROOT)} -> {token.decode()}')
        self.assertEqual(hits, [])

    def test_common_loads_separate_transport_adapter(self):
        src = COMMON.read_text(encoding='utf-8')
        self.assertIn('muselink-transport.sh', src)
        self.assertIn('. "$ML_TRANSPORT_FILE"', src)
        self.assertNotIn('ML_SSH_OPTS=(', src)
        self.assertNotIn('ml_ssh()', src)
        self.assertNotIn('ml_scp_to()', src)
        self.assertIn('ml_ps_file wait-popup.ps1', src)

    def test_public_adapter_is_ssh_scp(self):
        src = TRANSPORT.read_text(encoding='utf-8')
        for fn in ('ml_transport_name', 'ml_transport_prepare', 'ml_ssh',
                   'ml_scp_to', 'ml_scp_from', 'ml_ps', 'ml_ps_file'):
            self.assertIn(fn + '()', src)
        self.assertIn("ml_transport_name() { printf 'ssh'; }", src)
        self.assertIn('ssh "${ML_SSH_OPTS[@]}"', src)
        self.assertIn('scp -q "${ML_SSH_OPTS[@]}"', src)
        self.assertIn('ControlMaster=auto', src)
        self.assertNotIn('long' + 'link', src.lower())

    def test_executor_does_not_depend_on_optional_master_helper(self):
        src = EXECUTOR.read_text(encoding='utf-8')
        self.assertNotIn('pc-master.sh', src)
        self.assertIn('ml_transport_prepare', src)
        self.assertIn('"$ML_VM_DIR/pc.sh" ssh', src)

    def test_python_business_code_uses_pc_sh_transport_entry(self):
        bs = SERVICE.read_text(encoding='utf-8')
        pr = PIPELINE.read_text(encoding='utf-8')
        self.assertIn('PC_SH = f"{VM_DIR}/pc.sh"', bs)
        self.assertIn('run([PC_SH, "ps", ps], timeout=90)', bs)
        self.assertNotIn('long' + 'link', bs.lower())
        self.assertIn('PC_SH = f"{VM_DIR}/pc.sh"', pr)
        self.assertIn('run([PC_SH, "ps", code], timeout=timeout)', pr)
        self.assertIn('run([PC_SH, "scp-to", local, fwd], timeout=120)', pr)
        self.assertIn('run([PC_SH, "ssh", "schtasks /Run /TN bridge-publish-upload"], timeout=60)', pr)
        self.assertNotIn('long' + 'link', pr.lower())
        self.assertIn('ml_ps', PC_SH.read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main()
