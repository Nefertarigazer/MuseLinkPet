"""Shell-level guard paths: guarded postman intake and guarded reply script."""
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


def _bash():
    for p in (shutil.which('bash'), r'C:\Program Files\Git\bin\bash.exe'):
        if p and os.path.exists(p):
            return p
    return None


BASH = _bash()


@unittest.skipUnless(BASH, 'bash is not available')
class GuardedBridgeShell(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.t = Path(self.tmp.name)
        self.vm = self.t / 'vm'
        (self.vm / 'lib').mkdir(parents=True)
        (self.vm / 'hooks').mkdir(parents=True)
        (self.vm / 'bridge').mkdir(parents=True)
        self.bridge = self.t / 'bridge'
        for d in ('inbox', 'replies', 'alerts', 'processed', 'rejected'):
            (self.bridge / d).mkdir(parents=True, exist_ok=True)
        self.pc = self.t / 'pc'
        for d in ('inbox', 'sent', 'claimed', 'rejected', 'pending', 'outbox', 'archive',
                  'quarantine'):
            (self.pc / d).mkdir(parents=True, exist_ok=True)
        self.bin = self.t / 'bin'
        self.bin.mkdir()
        shim = self.bin / 'python3'
        shim.write_text('#!/usr/bin/env bash\nexec "%s" "$@"\n' % sys.executable.replace('\\', '/'),
                        encoding='utf-8', newline='\n')
        # Git Bash lacks flock/timeout on Windows; the VM test uses the real
        # util-linux tools. Only shim what is missing locally.
        if not shutil.which('flock'):
            (self.bin / 'flock').write_text('#!/usr/bin/env bash\nexit 0\n',
                                            encoding='utf-8', newline='\n')
        if not shutil.which('timeout'):
            (self.bin / 'timeout').write_text(
                '#!/usr/bin/env bash\nshift\nexec "$@"\n', encoding='utf-8', newline='\n')
        for name in ('guard.py', 'probe_job.py', 'muse-bridge-reply.sh'):
            shutil.copy(ROOT / 'vm' / 'bridge' / name, self.vm / 'bridge' / name)
        shutil.copy(ROOT / 'vm' / 'hooks' / 'bridge-postman.sh', self.vm / 'hooks' / 'bridge-postman.sh')
        shutil.copy(ROOT / 'vm' / 'hooks' / 'hook-lib.sh', self.vm / 'hooks' / 'hook-lib.sh')
        self.rid = 'fixture_active_002'
        self.old = 'fixture_prior_001'
        common = '''#!/usr/bin/env bash
ML_VM_DIR="__VM__"
ML_BRIDGE_HOME="__BRIDGE__"
PC_BRIDGE_DIR="__PC__"
ML_PC_BRIDGE_FWD="__PC__"
ML_STATE_DIR="__STATE__"
ml_fix_owner() { :; }
ml_valid_id() { [[ "${1:-}" =~ ^[A-Za-z0-9][A-Za-z0-9_-]{2,95}$ ]]; }
ml_psq() { printf "'%s'" "$1"; }
ml_ps() {
  case "$1" in
    *Get-ChildItem*)
      ls "__PC__/inbox" 2>/dev/null
      echo LIST_OK ;;
    *Move-Item*)
      if [[ "$1" == *"'claimed'"* ]]; then
        mkdir -p "__PC__/claimed"
        mv "__PC__/inbox/__RID__.json" "__PC__/claimed/__RID__.json" 2>/dev/null
      fi
      if [[ "$1" == *"'rejected'"* ]]; then
        mkdir -p "__PC__/rejected"
        mv "__PC__/inbox/__RID__.json" "__PC__/rejected/__RID__.json" 2>/dev/null
      fi
      ;;
    *) : ;;
  esac
}
ml_scp_from() { cp "__PC__/inbox/$(basename "$1")" "$2"; }
ml_scp_to() { cp "$1" "$2"; }
'''
        common = (common.replace('__VM__', str(self.vm).replace('\\', '/'))
                  .replace('__BRIDGE__', str(self.bridge).replace('\\', '/'))
                  .replace('__PC__', str(self.pc).replace('\\', '/'))
                  .replace('__STATE__', str(self.t / 'state').replace('\\', '/'))
                  .replace('__RID__', self.rid))
        (self.vm / 'lib' / 'muselink-common.sh').write_text(common, encoding='utf-8', newline='\n')
        # Guarded reply script calls transport.sh; this harness stub records delivery.
        (self.vm / 'bridge' / 'transport.sh').write_text(
            '#!/usr/bin/env bash\n'
            'set -e\n'
            '. "$(dirname "$0")/../lib/muselink-common.sh"\n'
            '[ "$1" = receipt ] || exit 2\n'
            'cp "$4" "$ML_PC_BRIDGE_FWD/outbox/$3"\n'
            'echo outbox\n', encoding='utf-8', newline='\n')
        self.env = dict(os.environ)
        self.env.update(MUSELINK_VM_DIR=str(self.vm), MUSELINK_HOOK_DRY_RUN='0',
                        MUSELINK_HOOK_ADAPTER=str(self.t / 'none.sh'),
                        ML_BRIDGE_HOME=str(self.bridge), PATH=str(self.bin) + os.pathsep +
                        os.environ.get('PATH', ''))

    def tearDown(self):
        self.tmp.cleanup()

    def run_guard(self, *args):
        return subprocess.run([sys.executable, str(self.vm / 'bridge' / 'guard.py'),
                               *args], env=self.env, capture_output=True, text=True, timeout=30)

    def init_guard(self, ids):
        f = self.t / 'pcids.json'
        f.write_text(json.dumps(ids), encoding='utf-8')
        r = self.run_guard('init', str(f))
        self.assertEqual(r.returncode, 0, r.stderr)
        # the shell shim uses python3; guard CLI env ML_BRIDGE_HOME is set
        if not (self.bridge / 'guard' / 'enabled').exists():
            # init path in guard.py reads ML_BRIDGE_HOME from env; shim keeps env
            raise AssertionError('guard not enabled')

    def test_guarded_fetch_failure_does_not_block_next(self):
        common = self.vm / 'lib' / 'muselink-common.sh'
        s = common.read_text()
        common.write_text(s.replace('ml_scp_from() { cp', 'ml_scp_from() { [[ "$1" = */bad_head.json ]] && return 1; cp'), newline='\n')
        (self.pc / 'inbox' / 'bad_head.json').write_text('{}')
        self.init_guard([])
        doc = dict(req_id=self.rid, type='question', text='safe', reply_protocol=2)
        (self.pc / 'inbox' / (self.rid + '.json')).write_text(json.dumps(doc))
        p = subprocess.run([BASH, str(self.vm / 'hooks' / 'bridge-postman.sh')], env=self.env,
                           capture_output=True, text=True, timeout=60)
        self.assertIn('WAKE: codex_message', p.stdout, p.stdout+p.stderr)
        self.assertTrue((self.pc / 'inbox' / 'bad_head.json').exists())

    def test_guarded_postman_claims_wake_payload_and_holds_old(self):
        self.init_guard([self.old])
        long_prose = 'LONG_IMPERATIVE_PROSE ' * 80
        doc = {'req_id': self.rid, 'created_at': '2000-01-01T00:00:00Z',
               'from': 'test-agent', 'type': 'question', 'text': long_prose,
               'payload': {'script': 'SECRET_SCRIPT_BODY ' * 50,
                           'muselink': {'format': 2,
                                        'summary': 'short structured summary',
                                        'files': [{'path': '/tmp/report.md',
                                                   'sha256': 'a' * 64,
                                                   'size': 12,
                                                   'role': 'detail'}],
                                        'retry_of': 'old_req_001'}},
               'reply_protocol': 2}
        (self.pc / 'inbox' / (self.rid + '.json')).write_text(json.dumps(doc), encoding='utf-8')
        p = subprocess.run([BASH, str(self.vm / 'hooks' / 'bridge-postman.sh')], env=self.env,
                           capture_output=True, text=True, encoding='utf-8', errors='replace',
                           timeout=60)
        self.assertIn('WAKE: codex_message', p.stdout, p.stdout + p.stderr)
        self.assertIn('"guard_enabled": true', p.stdout)
        self.assertIn('"guard_worker_budget_secs": 390', p.stdout)
        self.assertIn('"guard_job_budget_secs": 720', p.stdout)
        self.assertIn('"guard_long_job_budget_secs": 604800', p.stdout)
        self.assertIn('"guard_progress_secs": 180', p.stdout)
        self.assertIn('"text": "short structured summary"', p.stdout)
        self.assertIn('"summary": "short structured summary"', p.stdout)
        self.assertIn('"payload_keys": ["script"]', p.stdout)
        self.assertIn('"path": "/tmp/report.md"', p.stdout)
        self.assertIn('"retry_of": "old_req_001"', p.stdout)
        self.assertIn('"envelope_format": 2', p.stdout)
        self.assertNotIn('SECRET_SCRIPT_BODY', p.stdout)
        self.assertNotIn('LONG_IMPERATIVE_PROSE', p.stdout)
        self.assertIn(self.rid, p.stdout)
        self.assertTrue((self.bridge / 'inbox' / (self.rid + '.json')).exists())
        self.assertTrue((self.pc / 'claimed' / (self.rid + '.json')).exists())
        db = sqlite3.connect(str(self.bridge / 'guard' / 'state.db'))
        try:
            row = db.execute('SELECT phase, deadline-received, digest FROM requests WHERE id=?',
                             (self.rid,)).fetchone()
            self.assertEqual(row[0], 'wake')
            self.assertAlmostEqual(row[1], 180, delta=2)
            self.assertEqual(len(row[2]), 64)
            self.assertEqual(db.execute('SELECT COUNT(*) FROM requests WHERE id=?',
                                        (self.old,)).fetchone()[0], 0)
        finally:
            db.close()
        # an old baseline id in the PC inbox is held: no route, no wake, no row
        old_doc = dict(doc, req_id=self.old)
        (self.pc / 'inbox' / (self.old + '.json')).write_text(json.dumps(old_doc), encoding='utf-8')
        p2 = subprocess.run([BASH, str(self.vm / 'hooks' / 'bridge-postman.sh')], env=self.env,
                            capture_output=True, text=True, encoding='utf-8', errors='replace',
                            timeout=60)
        self.assertNotIn('WAKE:', p2.stdout, p2.stdout + p2.stderr)
        self.assertTrue((self.pc / 'inbox' / (self.old + '.json')).exists())
        self.assertFalse((self.bridge / 'inbox' / (self.old + '.json')).exists())
        db = sqlite3.connect(str(self.bridge / 'guard' / 'state.db'))
        try:
            self.assertEqual(db.execute('SELECT COUNT(*) FROM requests WHERE id=?',
                                        (self.old,)).fetchone()[0], 0)
            self.assertEqual(db.execute('SELECT COUNT(*) FROM held WHERE id=?',
                                        (self.old,)).fetchone()[0], 1)
        finally:
            db.close()

    def test_guarded_reply_ledger_record_and_single_final(self):
        self.init_guard([])
        raw = json.dumps({'req_id': self.rid, 'type': 'question', 'text': 'hi',
                          'reply_protocol': 2}).encode()
        (self.bridge / 'inbox' / (self.rid + '.json')).write_bytes(raw)
        src = self.t / 'src.json'
        src.write_bytes(raw)
        for args in (('reserve', self.rid, str(src)), ('claim', self.rid, 'wake')):
            r = self.run_guard(*args)
            self.assertEqual(r.returncode, 0, r.stderr)
        info = self.t / 'info.txt'
        info.write_text('received', encoding='utf-8')
        r = subprocess.run([BASH, str(self.vm / 'bridge' / 'muse-bridge-reply.sh'),
                            self.rid, 'info', str(info)], env=self.env,
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('REPLY_', r.stdout)
        self.assertIn('seq=1', r.stdout)
        final = self.t / 'final.txt'
        final.write_text('done', encoding='utf-8')
        r = subprocess.run([BASH, str(self.vm / 'bridge' / 'muse-bridge-reply.sh'),
                            self.rid, 'ok', str(final)], env=self.env,
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('seq=2', r.stdout)
        self.assertIn('status=ok', r.stdout)
        self.assertTrue((self.bridge / 'replies' / (self.rid + '.001.reply.json')).exists())
        self.assertTrue((self.bridge / 'replies' / (self.rid + '.002.reply.json')).exists())
        self.assertTrue((self.pc / 'outbox' / (self.rid + '.002.reply.json')).exists())
        # a second final is rejected by guard check-reply before any ledger write
        r = subprocess.run([BASH, str(self.vm / 'bridge' / 'muse-bridge-reply.sh'),
                            self.rid, 'error', str(final)], env=self.env,
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 4, r.stdout + r.stderr)
        self.assertEqual(len(list((self.bridge / 'replies').glob(self.rid + '.*.reply.json'))), 2)
        r = self.run_guard('check-reply', self.rid, 'error')
        self.assertNotEqual(r.returncode, 0)
        # terminal state is recorded once
        db = sqlite3.connect(str(self.bridge / 'guard' / 'state.db'))
        try:
            row = db.execute('SELECT terminal, seq FROM requests WHERE id=?', (self.rid,)).fetchone()
            self.assertEqual(row, ('ok', 2))
            self.assertEqual(db.execute('SELECT COUNT(*) FROM receipts WHERE id=?',
                                        (self.rid,)).fetchone()[0], 2)
        finally:
            db.close()

    def test_v1_reserves_single_destination_for_final(self):
        self.init_guard([])
        src = self.bridge / 'inbox' / (self.rid + '.json')
        src.write_text(json.dumps(dict(req_id=self.rid, type='question')))
        self.assertEqual(self.run_guard('reserve', self.rid, str(src)).returncode, 0)
        self.assertEqual(self.run_guard('claim', self.rid, 'wake').returncode, 0)
        text = self.t / 'message.txt'
        text.write_text('test')
        target = self.pc / 'outbox' / (self.rid + '.reply.json')
        for status in ('info', 'ok'):
            result = subprocess.run([BASH, str(self.vm / 'bridge' / 'muse-bridge-reply.sh'),
                                     self.rid, status, str(text)], env=self.env,
                                    capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(target.exists(), status == 'ok')
        self.assertTrue(json.loads(target.read_bytes())['final'])

    def test_held_legacy_id_is_read_only(self):
        self.init_guard([self.old])
        raw = json.dumps({'req_id': self.old, 'type': 'task', 'text': 'in flight before guard',
                          'reply_protocol': 2}).encode()
        (self.bridge / 'inbox' / (self.old + '.json')).write_bytes(raw)
        final = self.t / 'legacy.txt'
        final.write_text('legacy done', encoding='utf-8')
        r = subprocess.run([BASH, str(self.vm / 'bridge' / 'muse-bridge-reply.sh'),
                            self.old, 'ok', str(final)], env=self.env,
                           capture_output=True, text=True, timeout=30)
        self.assertEqual(r.returncode, 4, r.stdout + r.stderr)
        self.assertNotIn('REPLY_SENT', r.stdout)
        self.assertFalse((self.bridge / 'replies' / (self.old + '.001.reply.json')).exists())
        db = sqlite3.connect(str(self.bridge / 'guard' / 'state.db'))
        try:
            self.assertEqual(db.execute('SELECT COUNT(*) FROM requests WHERE id=?',
                                        (self.old,)).fetchone()[0], 0)
            self.assertEqual(db.execute('SELECT COUNT(*) FROM receipts WHERE id=?',
                                        (self.old,)).fetchone()[0], 0)
            self.assertEqual(db.execute('SELECT COUNT(*) FROM held WHERE id=?',
                                        (self.old,)).fetchone()[0], 1)
        finally:
            db.close()


if __name__ == '__main__':
    unittest.main()
