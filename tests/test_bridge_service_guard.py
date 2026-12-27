"""bridge-service guarded publish crash / no-final handling (no worker re-run)."""
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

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


def load_service(tmp):
    env = {
        'ML_VM_DIR': str(ROOT / 'vm'),
        'ML_BRIDGE_HOME': str(Path(tmp) / 'bridge'),
        'PC_BRIDGE_DIR': str(Path(tmp) / 'pc'),
    }
    old = {k: os.environ.get(k) for k in env}
    os.environ.update(env)
    try:
        spec = importlib.util.spec_from_file_location(
            'bridge_service_under_test_' + str(id(tmp)), BRIDGE / 'bridge-service.py')
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        return mod
    finally:
        for k, v in old.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


class ServiceGuardTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix='ml-svc-')
        self.root = Path(self.tmp) / 'bridge'
        for d in ('inbox', 'working', 'processed', 'rejected', 'alerts', 'replies',
                  'pending'):
            (self.root / d).mkdir(parents=True, exist_ok=True)
        self.bs = load_service(self.tmp)
        self.clock = guard.time.time
        g = guard.Guard(self.root)
        try:
            g.init([])
        finally:
            g.close()

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def make_pipeline_request(self, rid):
        raw = json.dumps({'req_id': rid, 'type': 'publish-release', 'reply_protocol': 2}).encode()
        (self.root / 'inbox' / (rid + '.json')).write_bytes(raw)
        g = guard.Guard(self.root)
        try:
            self.assertTrue(g.reserve(rid, raw))
            self.assertTrue(g.claim(rid, 'pipeline'))
        finally:
            g.close()
        return raw

    def test_watchdog_pc_scan_uses_longlink_path_and_legion_target(self):
        self.assertTrue(self.bs.LONGLINK.endswith('workspace/tools/bin/longlink'))
        self.bs.PC_BRIDGE_DIR = 'C:/Users/example/es-tool/muse-bridge'
        done = subprocess.CompletedProcess([], 0, '', '')
        with mock.patch.object(self.bs, 'run', return_value=done) as run:
            self.bs.watchdog()
        cmd = run.call_args.args[0]
        self.assertEqual(cmd[0], self.bs.LONGLINK)
        self.assertEqual(cmd[1:4], ['run', 'legion', '--'])
        self.assertIn("'claimed'", cmd[4])
        self.assertNotIn('pc.sh', ' '.join(cmd))

    def test_held_publish_must_stay_untouched(self):
        rid = 'old_publish'
        path = self.root/'inbox'/(rid+'.json')
        path.write_text('{}')
        with mock.patch.object(self.bs, 'run') as run:
            self.bs.process_publish(str(path), path.name, rid)
            run.assert_not_called()
        self.assertTrue(path.exists())

    def test_round_robin_sync_reaches_later_requests(self):
        g = guard.Guard(self.root)
        try:
            ids = {'queued_%03d' % i for i in range(50)}
            for rid in ids:
                self.assertTrue(g.reserve(rid, b'{}'))
            cursor = ''
            visited = set()
            for _ in range(5):
                batch = self.bs.pending_batch(g, cursor, {})
                visited.update(batch)
                cursor = batch[-1]
            self.assertEqual(ids, visited)
        finally:
            g.close()

    def test_thread_heartbeat_uses_own_connection(self):
        import threading
        rid = 'publish_beat'
        self.make_pipeline_request(rid)
        g = guard.Guard(self.root)
        try:
            self.assertTrue(g.pipeline(rid, self.root / 'inbox' / (rid+'.json')))
            stop = mock.Mock()
            stop.wait.side_effect = [False, True]
            t = threading.Thread(target=self.bs._pipeline_heartbeat, args=(g, rid, stop))
            t.start()
            t.join(5)
            self.assertFalse(t.is_alive())
            self.assertEqual(g.db.execute("SELECT count(*) FROM events WHERE kind='heartbeat'").fetchone()[0], 1)
        finally:
            g.close()

    def test_pipeline_crash_alerts_unknown_and_keeps_request(self):
        rid = 'pub_req_001'
        raw = self.make_pipeline_request(rid)
        with mock.patch.object(self.bs, 'send_reply', return_value=True), \
             mock.patch.object(self.bs, 'run', side_effect=RuntimeError('boom')):
            self.bs.process_publish(str(self.root / 'inbox' / (rid + '.json')),
                                    rid + '.json', rid)
        self.assertTrue((self.root / 'working' / (rid + '.json')).exists())
        self.assertFalse((self.root / 'processed' / (rid + '.json')).exists())
        self.assertEqual(list((self.root / 'replies').glob('*')), [])
        g = guard.Guard(self.root)
        try:
            row = g.get(rid)
            self.assertIsNone(row['terminal'])
            self.assertEqual(row['reason'], 'pipeline_crashed')
            self.assertIn('pipeline_crashed', (self.root / 'alerts' / (rid + '.txt')).read_text())
        finally:
            g.close()

    def test_pipeline_without_final_alert_and_with_final_moves_processed(self):
        rid = 'pub_req_002'
        raw = self.make_pipeline_request(rid)

        def no_final(cmd, **kwargs):
            return subprocess.CompletedProcess(cmd, 0, '{"ok": true}\n', '')

        with mock.patch.object(self.bs, 'send_reply', return_value=True), \
             mock.patch.object(self.bs, 'run', side_effect=no_final):
            self.bs.process_publish(str(self.root / 'inbox' / (rid + '.json')),
                                    rid + '.json', rid)
        self.assertTrue((self.root / 'working' / (rid + '.json')).exists())
        g = guard.Guard(self.root)
        try:
            self.assertEqual(g.get(rid)['reason'], 'pipeline_no_final')
        finally:
            g.close()
        rid2 = 'pub_req_003'
        self.make_pipeline_request(rid2)

        def with_final(cmd, **kwargs):
            g2 = guard.Guard(self.root)
            try:
                reply = json.dumps({'req_id': rid2, 'seq': 1, 'status': 'ok', 'final': True,
                                    'reply_protocol': 2, 'text': 'released'}).encode()
                (self.root / 'replies' / (rid2 + '.001.reply.json')).write_bytes(reply)
                g2.record(rid2, reply)
            finally:
                g2.close()
            return subprocess.CompletedProcess(cmd, 0, '{"ok": true}\n', '')

        with mock.patch.object(self.bs, 'send_reply', return_value=True), \
             mock.patch.object(self.bs, 'run', side_effect=with_final):
            self.bs.process_publish(str(self.root / 'inbox' / (rid2 + '.json')),
                                    rid2 + '.json', rid2)
        self.assertTrue((self.root / 'processed' / (rid2 + '.json')).exists())
        self.assertFalse((self.root / 'working' / (rid2 + '.json')).exists())


if __name__ == '__main__':
    unittest.main()
