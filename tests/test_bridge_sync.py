import json
from pathlib import Path
import sys
import tempfile
import types
import unittest

ROOT = Path(__file__).resolve().parents[1]
BRIDGE = ROOT / 'vm' / 'bridge'
if str(BRIDGE) not in sys.path:
    sys.path.insert(0, str(BRIDGE))
if 'fcntl' not in sys.modules:
    fake = types.ModuleType('fcntl')
    fake.LOCK_EX = 1
    fake.LOCK_NB = 2
    fake.flock = lambda *a, **k: None
    sys.modules['fcntl'] = fake

import guard  # noqa: E402
import sync_guard  # noqa: E402


class FakeClock:
    def __init__(self, now=1000000.0):
        self.now = now

    def __call__(self):
        return self.now


class SyncTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        for name in ('inbox', 'replies', 'alerts'):
            (self.root / name).mkdir(parents=True, exist_ok=True)
        self.clock = FakeClock()
        self.g = guard.Guard(self.root, clock=self.clock)
        self.g.init([])

    def tearDown(self):
        try:
            self.g.close()
        except Exception:
            pass
        self.tmp.cleanup()

    def setup_request(self, rid, proto=2):
        doc = {'req_id': rid, 'type': 'question', 'text': 'body-data-must-not-leak',
               'reply_protocol': proto}
        raw = json.dumps(doc).encode()
        (self.root / 'inbox' / (rid + '.json')).write_bytes(raw)
        self.assertTrue(self.g.reserve(rid, raw))
        self.assertTrue(self.g.claim(rid, 'wake'))
        return raw

    def record_reply(self, rid, seq, status, text='ok'):
        final = status != 'info'
        raw = json.dumps({'req_id': rid, 'seq': seq, 'status': status, 'final': final,
                          'reply_protocol': 2, 'text': text}).encode()
        (self.root / 'replies' / ('%s.%03d.reply.json' % (rid, seq))).write_bytes(raw)
        self.g.record(rid, raw)
        return raw

    def test_v2_snapshot_and_receipts(self):
        raw = self.setup_request('sync_req_001')
        self.record_reply('sync_req_001', 0, 'info', 'received')
        self.record_reply('sync_req_001', 1, 'ok', 'done')
        calls = []

        def send(mode, rid, name, path):
            calls.append((mode, rid, name, Path(path).read_text(encoding='utf-8')))
            return 'SYNCED' if mode == 'snapshot' else 'outbox'

        sync_guard.sync(self.root, 'sync_req_001', send=send)
        snap = [c for c in calls if c[0] == 'snapshot']
        self.assertEqual(len(snap), 1)
        meta = json.loads(snap[0][3])
        self.assertEqual(set(meta), {'id', 'digest', 'phase', 'job', 'job_kind',
                                     'heartbeat', 'deadline', 'reason', 'run', 'note',
                                     'retry_root', 'retry_no', 'blocked_kind'})
        self.assertNotIn('body-data', snap[0][3])
        receipts = [c for c in calls if c[0] == 'receipt']
        self.assertEqual([c[2] for c in receipts],
                         ['sync_req_001.000.reply.json', 'sync_req_001.001.reply.json'])
        g2 = guard.Guard(self.root)
        try:
            row = g2.get('sync_req_001')
            self.assertEqual(row['terminal'], 'ok')
            self.assertIsNotNone(row['delivered'])
            self.assertEqual(g2.db.execute(
                "SELECT COUNT(*) FROM receipts WHERE id=? AND arrived IS NOT NULL",
                ('sync_req_001',)).fetchone()[0], 2)
        finally:
            g2.close()

    def test_v1_skips_interim_and_uses_v1_final_name(self):
        self.setup_request('sync_v1_001', proto=1)
        self.record_reply('sync_v1_001', 0, 'info')
        self.record_reply('sync_v1_001', 1, 'ok')
        calls = []

        def send(mode, rid, name, path):
            calls.append((mode, name, Path(path).read_text(encoding='utf-8')))
            return 'SYNCED' if mode == 'snapshot' else 'outbox'

        sync_guard.sync(self.root, 'sync_v1_001', send=send)
        receipts = [c for c in calls if c[0] == 'receipt']
        self.assertEqual([c[1] for c in receipts], ['sync_v1_001.reply.json'])
        g2 = guard.Guard(self.root)
        try:
            self.assertEqual(g2.db.execute(
                "SELECT destination FROM receipts WHERE id=? AND seq=0",
                ('sync_v1_001',)).fetchone()[0], 'skipped')
            self.assertIsNotNone(g2.get('sync_v1_001')['delivered'])
        finally:
            g2.close()

    def test_conflict_quarantine_and_changed_ledger_alert_without_finalizing(self):
        for rid, mode in (('sync_conf_001', 'CONFLICT'), ('sync_quar_001', 'quarantine'),
                          ('sync_ledg_001', 'outbox')):
            self.setup_request(rid)
            self.record_reply(rid, 0, 'ok')
            if mode == 'outbox':
                p = self.root / 'replies' / (rid + '.000.reply.json')
                p.write_bytes(p.read_bytes().replace(b'"ok"', b'"needs-user"'))

            def send(m, r, name, path, _mode=mode):
                if m == 'snapshot':
                    return 'SYNCED'
                return None if _mode == 'outbox' else _mode

            sync_guard.sync(self.root, rid, send=send)
        g2 = guard.Guard(self.root)
        try:
            expected = {'sync_conf_001': 'receipt_conflict',
                        'sync_quar_001': 'receipt_quarantined',
                        'sync_ledg_001': 'ledger_changed'}
            for rid, reason in expected.items():
                row = g2.get(rid)
                self.assertEqual(row['terminal'], 'ok')
                self.assertIsNone(row['delivered'])
                notices = [n['reason'] for n in g2.status(rid)['notices']]
                self.assertIn(reason, notices)
        finally:
            g2.close()


if __name__ == '__main__':
    unittest.main()
