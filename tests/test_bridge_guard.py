import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
BRIDGE = ROOT / 'vm' / 'bridge'
if str(BRIDGE) not in sys.path:
    sys.path.insert(0, str(BRIDGE))

import guard  # noqa: E402
import probe_job  # noqa: E402


class FakeClock:
    def __init__(self, now=1000000.0):
        self.now = float(now)

    def __call__(self):
        return self.now

    def advance(self, seconds):
        self.now += seconds


class GuardTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        for name in ('inbox', 'replies', 'alerts'):
            (self.root / name).mkdir(parents=True, exist_ok=True)
        self.clock = FakeClock()
        self.calls = []
        self.guards = []

    def tearDown(self):
        for g in self.guards:
            g.close()
        self.tmp.cleanup()

    def new_guard(self, clock=None):
        g = guard.Guard(self.root, clock or self.clock)
        self.guards.append(g)
        return g

    def request(self, rid, text='hello', typ='question', extra=None):
        doc = {'req_id': rid, 'type': typ, 'text': text, 'reply_protocol': 2}
        if extra:
            doc.update(extra)
        raw = json.dumps(doc).encode()
        (self.root / 'inbox' / (rid + '.json')).write_bytes(raw)
        return raw

    def fake_reply(self, g, fail=(), write=True):
        """Simulate muse-bridge-reply.sh against the real Guard.record."""
        def run(cmd, **kwargs):
            self.calls.append(list(cmd))
            if cmd[0] == 'systemd-run':
                if 'systemd-run' in fail:
                    return subprocess.CompletedProcess(cmd, 1, b'', b'launch failed')
                return subprocess.CompletedProcess(cmd, 0, b'', b'')
            rid, status, textpath = cmd[2], cmd[3], cmd[4]
            if status in fail or 'reply' in fail:
                return subprocess.CompletedProcess(cmd, 1, b'', b'failed')
            if write:
                seq = 0
                for f in (self.root / 'replies').glob(rid + '.*.reply.json'):
                    n = int(f.name.split('.')[1])
                    seq = max(seq, n + 1)
                doc = {'req_id': rid, 'seq': seq, 'final': status != 'info',
                       'status': status, 'reply_protocol': 2,
                       'text': Path(textpath).read_text(encoding='utf-8')}
                raw = json.dumps(doc).encode()
                (self.root / 'replies' / ('%s.%03d.reply.json' % (rid, seq))).write_bytes(raw)
                g.record(rid, raw)
            return subprocess.CompletedProcess(cmd, 0, b'', b'')
        return run

    def test_crash_after_begin_does_not_authorize_another_worker(self):
        g = self.new_guard()
        g.init([])
        rid = 'restart_001'
        self.assertTrue(g.reserve(rid, self.request(rid)))
        self.assertTrue(g.claim(rid, 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            allowed = [g.begin(rid), self.new_guard().begin(rid)]
        self.assertEqual(sum(allowed), 1)
        self.assertEqual(len(self.calls), 1)
        self.assertIsNone(g.get(rid)['terminal'])

    def test_concurrent_claim_and_one_final(self):
        from concurrent.futures import ThreadPoolExecutor
        g = self.new_guard()
        g.init([])
        rid = 'concurrent_001'
        self.assertTrue(g.reserve(rid, self.request(rid)))

        def attempt(i):
            other = guard.Guard(self.root, self.clock)
            try:
                if i < 10:
                    return other.claim(rid, 'wake')
                try:
                    other.record(rid, json.dumps(dict(req_id=rid, seq=i, final=True,
                                                      status='ok')).encode())
                    return True
                except ValueError:
                    return False
            finally:
                other.close()

        with ThreadPoolExecutor(max_workers=6) as pool:
            self.assertEqual(sum(pool.map(attempt, range(6))), 1)
            self.assertEqual(sum(pool.map(attempt, range(10,16))), 1)
        self.assertEqual(g.status(rid)['terminal'], 'ok')

    def test_baseline_held_history_and_digest_conflict(self):
        g = self.new_guard()
        g.init(['old_diag_001'])
        self.assertTrue(g.enabled())
        raw = self.request('new_req_001')
        self.assertFalse(g.reserve('old_diag_001', raw))
        self.assertTrue(g.reserve('new_req_001', raw))
        self.assertTrue(g.claim('new_req_001', 'wake'))
        # digest conflict on the same id must not change the bound digest
        self.assertFalse(g.reserve('new_req_001', b'{"req_id":"new_req_001"}'))
        row = g.get('new_req_001')
        self.assertEqual(row['digest'], guard.digest(raw))
        self.assertEqual(row['reason'], 'digest_conflict')
        self.assertTrue((self.root / 'alerts' / 'new_req_001.txt').exists())

    def test_reserve_crash_retry_then_claim_once(self):
        g = self.new_guard()
        g.init([])
        raw = self.request('retry_req_001')
        self.assertTrue(g.reserve('retry_req_001', raw))
        # crash before claim: same bytes may be retried while routing
        self.assertTrue(g.reserve('retry_req_001', raw))
        self.assertTrue(g.claim('retry_req_001', 'wake'))
        self.assertFalse(g.claim('retry_req_001', 'wake'))
        self.assertFalse(g.reserve('retry_req_001', raw))
        self.clock.advance(181)
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            g.tick()
        row = g.get('retry_req_001')
        self.assertEqual(row['terminal'], 'error')
        self.assertEqual(row['blocked_kind'], 'not_started_unconfirmed')
        self.assertIsNone(row['reason'])  # no false popup marker
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE id=? AND reason=?',
            ('retry_req_001', guard.BLOCKED_REASON)).fetchone()[0], 0)
        reply = (self.root / 'replies' / 'retry_req_001.000.reply.json').read_text()
        self.assertIn('CAUSE: unconfirmed', reply)
        self.assertIn('RETRYABLE: yes', reply)

    def test_begin_pulse_single_final_and_delivery_alert(self):
        g = self.new_guard()
        g.init([])
        raw = self.request('short_req_001')
        self.assertTrue(g.reserve('short_req_001', raw))
        self.assertTrue(g.claim('short_req_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.begin('short_req_001'))
            replies = list((self.root / 'replies').glob('short_req_001.*.reply.json'))
            self.assertEqual(len(replies), 1)
            # Only the first worker may pass the execution gate.
            self.assertFalse(g.begin('short_req_001'))
            self.assertEqual(len(list((self.root / 'replies').glob('short_req_001.*.reply.json'))), 1)
            self.assertTrue(g.pulse('short_req_001'))
            # worker sends final through real reply script semantics
            self.assertTrue(g.send('short_req_001', 'ok', 'done', 'final'))
            self.assertFalse(g.send('short_req_001', 'error', 'second', 'final'))
            self.assertEqual(g.get('short_req_001')['terminal'], 'ok')
            final_raw = (self.root / 'replies' / 'short_req_001.001.reply.json').read_bytes()
            with self.assertRaises(ValueError):
                g.record('short_req_001', final_raw.replace(b'done', b'changed'))
            with self.assertRaises(ValueError):
                g.record('short_req_001', json.dumps(dict(json.loads(final_raw), seq=2)).encode())
        self.clock.advance(46)
        g.tick()
        self.assertTrue(any(n['reason'] == 'delivery_unconfirmed'
                            for n in g.status('short_req_001')['notices']))

    def test_begin_ack_failure_alerts_and_blocks_execution(self):
        g = self.new_guard()
        g.init([])
        raw = self.request('ackfail_001')
        self.assertTrue(g.reserve('ackfail_001', raw))
        self.assertTrue(g.claim('ackfail_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g, fail={'info'})):
            self.assertFalse(g.begin('ackfail_001'))
        row = g.get('ackfail_001')
        self.assertEqual(row['reason'], 'ack_unconfirmed')
        self.assertEqual(row['phase'], 'executing')
        self.assertIsNone(row['terminal'])
        self.assertTrue((self.root / 'alerts' / 'ackfail_001.txt').exists())

    def test_worker_missing_and_deadline(self):
        g = self.new_guard()
        g.init([])
        raw = self.request('slow_req_001')
        self.assertTrue(g.reserve('slow_req_001', raw))
        self.assertTrue(g.claim('slow_req_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.begin('slow_req_001'))
        self.clock.advance(121)
        g.tick()
        self.assertEqual(g.get('slow_req_001')['reason'], 'worker_missing')
        self.assertIsNone(g.get('slow_req_001')['terminal'])
        self.clock.advance(271)
        g.tick()
        notices = [n['reason'] for n in g.status('slow_req_001')['notices']]
        self.assertIn('deadline_unknown', notices)

    def test_refusal_proof_only_writes_error_when_unique_and_clean(self):
        g = self.new_guard()
        g.init([])
        raw = self.request('refuse_req_001')
        self.assertTrue(g.reserve('refuse_req_001', raw))
        self.assertTrue(g.claim('refuse_req_001', 'wake'))
        row = g.get('refuse_req_001')
        proof = {
            'req_id': 'refuse_req_001', 'digest': row['worker_digest'],
            'invocation_id': 'event-hook-11111111', 'worker_id': 'worker_22222222',
            'execute_resolve_run_id': 'event-hook:event-hook-11111111',
            'status': 'failed', 'last_error_stage': 'event_hook_input_refused',
            'terminated': True, 'execute_started': False, 'handoff': False,
            'other_run': False, 'effects': False, 'prior_final': False,
            'matches': 1, 'unique': True,
        }
        bad = dict(proof, execute_started=True)
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertFalse(g.observe_run('refuse_req_001', bad))
            self.assertIsNone(g.get('refuse_req_001')['terminal'])
            self.assertEqual(g.get('refuse_req_001')['reason'], 'ambiguous_run')
            self.assertTrue(g.observe_run('refuse_req_001', proof))
        row = g.get('refuse_req_001')
        self.assertEqual(row['terminal'], 'error')
        self.assertEqual(row['blocked_kind'], 'confirmed_refusal')
        self.assertIsNone(row['reason'])
        self.assertNotIn(guard.BLOCKED_REASON, [n['reason'] for n in g.status('refuse_req_001')['notices']])
        self.assertIn('event_hook_input_refused', (self.root / 'replies' / 'refuse_req_001.000.reply.json').read_text())
        self.assertIn('RETRYABLE: yes', (self.root / 'replies' / 'refuse_req_001.000.reply.json').read_text())
        # a second final or changed ledger file is refused
        self.assertTrue(g.observe_run('refuse_req_001', proof))
        final_raw = (self.root / 'replies' / 'refuse_req_001.000.reply.json').read_bytes()
        second = dict(json.loads(final_raw), seq=1)
        with self.assertRaises(ValueError):
            g.record('refuse_req_001', json.dumps(second).encode())
        with self.assertRaises(ValueError):
            g.record('refuse_req_001', final_raw.replace(b'event_hook_input_refused', b'other'))

    def test_record_binding_and_check_reply_states(self):
        g = self.new_guard()
        g.init([])
        raw = self.request('reject_req_001')
        self.assertTrue(g.reserve('reject_req_001', raw))
        self.assertTrue(g.claim('reject_req_001', 'rejected'))
        doc = {'req_id': 'other_req_001', 'seq': 1, 'status': 'error', 'final': True,
               'reply_protocol': 2}
        with self.assertRaises(ValueError):
            g.record('reject_req_001', json.dumps(doc).encode())
        self.assertTrue(g.check_reply('reject_req_001', 'error'))
        # unknown/held legacy ids pass check-reply but are never created in guard
        self.assertTrue(g.check_reply('legacy_untracked_001', 'ok'))
        self.assertIsNone(g.get('legacy_untracked_001'))
        g.record('reject_req_001', json.dumps(dict(doc, req_id='reject_req_001')).encode())
        self.assertFalse(g.check_reply('reject_req_001', 'error'))
        self.assertEqual(g.get('reject_req_001')['terminal'], 'error')

    def test_external_probe_handoff_and_late_or_stale_results(self):
        g = self.new_guard()
        g.init([])
        (self.root / 'guard' / 'allow-probe').write_text('1')
        raw = self.request('probe_req_001', text=guard.PROBE_TEXT)
        self.assertTrue(g.reserve('probe_req_001', raw))
        self.assertTrue(g.claim('probe_req_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.begin('probe_req_001'))
            self.assertTrue(g.handoff('probe_req_001'))
            row = g.get('probe_req_001')
            self.assertEqual(row['phase'], 'external')
            self.assertIsNotNone(row['job'])
            intent = json.loads((self.root / 'guard' / row['job'] / 'intent.json').read_text())
            self.assertEqual(intent['req_id'], 'probe_req_001')
            self.assertEqual(intent['deadline'], row['deadline'])
            # heartbeat stall -> overdue + cancel marker, unknown kept
            self.clock.advance(70)
            g.tick()
            self.assertEqual(g.get('probe_req_001')['reason'], 'job_overdue')
            self.assertTrue((self.root / 'guard' / row['job'] / 'cancel').exists())
            self.assertIsNone(g.get('probe_req_001')['terminal'])
        # a clean job with a late result after the deadline is not finalized
        g2 = self.new_guard()
        self.assertEqual(g2.get('probe_req_001')['reason'], 'job_overdue')

    def test_service_launch_only_once_across_restarts(self):
        g = self.new_guard()
        g.init([])
        (g.path / 'allow-probe').touch()
        rid = 'probe_once'
        self.assertTrue(g.reserve(rid, self.request(rid, text=guard.PROBE_TEXT)))
        self.assertTrue(g.claim(rid, 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.begin(rid))
            self.assertTrue(g.handoff(rid))
        self.assertEqual(len(self.calls), 2)
        submit = mock.Mock()
        g.dispatch_probes(submit)
        self.new_guard().dispatch_probes(submit)
        submit.assert_called_once()
        self.assertEqual(submit.call_args.args[0], rid)
        self.clock.advance(70)
        g.tick()
        self.assertEqual(g.get(rid)['reason'], 'job_overdue')
        self.assertIsNone(g.get(rid)['terminal'])

    def test_external_probe_ok_result_finalized_once(self):
        g = self.new_guard()
        g.init([])
        (self.root / 'guard' / 'allow-probe').write_text('1')
        raw = self.request('probe_ok_001', text=guard.PROBE_TEXT)
        self.assertTrue(g.reserve('probe_ok_001', raw))
        self.assertTrue(g.claim('probe_ok_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.begin('probe_ok_001'))
            self.assertTrue(g.handoff('probe_ok_001'))
        row = g.get('probe_ok_001')
        jobdir = self.root / 'guard' / row['job']
        intent = json.loads((jobdir / 'intent.json').read_text())
        started = self.clock.now + 5
        beat = started + 612
        probe_job.write(jobdir / 'progress.json', dict(
            intent, started=started, heartbeat=beat, result='ok', pid=1))
        self.clock.now = beat
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            g.tick()
        row = g.get('probe_ok_001')
        self.assertEqual(row['terminal'], 'ok')
        self.assertEqual(g.db.execute('SELECT COUNT(*) FROM receipts WHERE id=?',
                                      ('probe_ok_001',)).fetchone()[0], 3)

    def proof_for(self, rid, inv='event-hook-aaaa1111', worker='worker-bbbb2222'):
        row = self.new_guard().get(rid)
        return {
            'req_id': rid, 'digest': row['worker_digest'],
            'invocation_id': inv, 'worker_id': worker,
            'execute_resolve_run_id': 'event-hook:' + inv,
            'status': 'failed', 'last_error_stage': 'event_hook_input_refused',
            'terminated': True, 'execute_started': False, 'handoff': False,
            'other_run': False, 'effects': False, 'prior_final': False,
            'matches': 1, 'unique': True,
        }

    def make_retry(self, rid, parent, extra=None):
        raw = self.request(rid, text='short summary', extra=dict(
            payload={'muselink': {'format': 2, 'summary': 'short summary',
                                  'files': [], 'retry_of': parent}}))
        self.assertTrue(self.new_guard().reserve(rid, raw))
        self.assertTrue(self.new_guard().claim(rid, 'wake'))
        return raw

    def test_retry_chain_bounded_popup_once_and_old_id_never_reopens(self):
        g = self.new_guard()
        g.init([])
        self.assertTrue(g.reserve('chain0_001', self.request('chain0_001')))
        self.assertTrue(g.claim('chain0_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.observe_run('chain0_001', self.proof_for('chain0_001')))
            row0 = g.get('chain0_001')
            self.assertEqual(row0['blocked_kind'], 'confirmed_refusal')
            self.assertIsNone(row0['reason'])
            self.assertEqual(g.db.execute(
                'SELECT COUNT(*) FROM notices WHERE reason=?',
                (guard.BLOCKED_REASON,)).fetchone()[0], 0)
            self.assertIn('RETRYABLE: yes', (self.root / 'replies' /
                                             'chain0_001.000.reply.json').read_text())
            self.assertFalse(g.begin('chain0_001'))  # terminal; late worker refused
        self.make_retry('chain1_001', 'chain0_001')
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.observe_run('chain1_001', self.proof_for(
                'chain1_001', 'event-hook-aaaa3333', 'worker-bbbb4444')))
        row1 = g.get('chain1_001')
        self.assertEqual(row1['retry_root'], 'chain0_001')
        self.assertEqual(row1['retry_no'], 1)
        self.assertEqual(row1['terminal'], 'error')
        self.assertEqual(row1['blocked_kind'], 'confirmed_refusal')
        self.assertEqual(row1['reason'], guard.BLOCKED_REASON)
        self.assertIn('RETRYABLE: no', (self.root / 'replies' /
                                        'chain1_001.000.reply.json').read_text())
        # The refused retry notified Ao exactly once for this chain.
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE id=? AND reason=?',
            ('chain1_001', guard.BLOCKED_REASON)).fetchone()[0], 1)
        # A third request is beyond the one-retry budget: begin refuses and
        # writes a final without letting business work run or popping up again.
        self.make_retry('chain2_001', 'chain1_001')
        self.assertEqual(g.get('chain2_001')['retry_no'], 2)
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertFalse(g.begin('chain2_001'))
        self.assertEqual(g.get('chain2_001')['terminal'], 'error')
        self.assertIn('retry_limit_exceeded', (self.root / 'replies' /
                                               'chain2_001.000.reply.json').read_text())
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE reason=?',
            (guard.BLOCKED_REASON,)).fetchone()[0], 1)
        self.assertEqual(g.get('chain0_001')['terminal'], 'error')

    def test_unconfirmed_exhausted_retries_visible_not_popup(self):
        g = self.new_guard()
        g.init([])
        self.assertTrue(g.reserve('unc0_001', self.request('unc0_001')))
        self.assertTrue(g.claim('unc0_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.clock.advance(181)
            g.tick()
            self.assertEqual(g.get('unc0_001')['blocked_kind'], 'not_started_unconfirmed')
            root_reply = (self.root / 'replies' / 'unc0_001.000.reply.json').read_text()
            self.assertIn('RETRYABLE: yes', root_reply)
            self.make_retry('unc1_001', 'unc0_001')
            self.clock.advance(181)
            g.tick()
        row = g.get('unc1_001')
        self.assertEqual(row['retry_no'], 1)
        self.assertEqual(row['terminal'], 'error')
        self.assertEqual(row['blocked_kind'], 'not_started_unconfirmed')
        reply = (self.root / 'replies' / 'unc1_001.000.reply.json').read_text()
        self.assertIn('RETRYABLE: no', reply)
        self.assertIn('NOT a confirmed safety-review block', reply)
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE reason=?', (guard.BLOCKED_REASON,)).fetchone()[0], 0)
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE id=? AND reason=?',
            ('unc1_001', 'retry_exhausted_unconfirmed')).fetchone()[0], 1)
        # Extra attempts beyond the single retry never begin and stay hidden.
        self.make_retry('unc2_001', 'unc1_001')
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertFalse(g.begin('unc2_001'))
        self.assertIn('retry_limit_exceeded', (self.root / 'replies' /
                                               'unc2_001.000.reply.json').read_text())
        self.assertEqual(g.get('unc2_001')['terminal'], 'error')
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE reason=?', (guard.BLOCKED_REASON,)).fetchone()[0], 0)

    def test_late_begin_is_slow_worker_not_review_block(self):
        g = self.new_guard()
        g.init([])
        self.assertTrue(g.reserve('late_001', self.request('late_001')))
        self.assertTrue(g.claim('late_001', 'wake'))
        self.clock.advance(181)
        self.assertFalse(g.begin('late_001'))
        self.assertEqual(g.db.execute(
            "SELECT COUNT(*) FROM events WHERE id=? AND kind='late_begin'",
            ('late_001',)).fetchone()[0], 1)
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            g.tick()
        row = g.get('late_001')
        self.assertEqual(row['terminal'], 'error')
        self.assertEqual(row['blocked_kind'], 'late_worker')
        text = (self.root / 'replies' / 'late_001.000.reply.json').read_text()
        self.assertIn('NOT a confirmed safety-review block', text)
        self.assertIn('RETRYABLE: yes', text)
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE id=? AND reason=?',
            ('late_001', guard.BLOCKED_REASON)).fetchone()[0], 0)

    def test_long_handoff_runs_hours_with_bridge_progress_and_single_final(self):
        g = self.new_guard()
        g.init([])
        self.assertTrue(g.reserve('long_001', self.request('long_001', text='big task')))
        self.assertTrue(g.claim('long_001', 'wake'))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            self.assertTrue(g.begin('long_001'))
            self.assertTrue(g.handoff('long_001', long_mode=True))
            row = g.get('long_001')
            self.assertEqual(row['phase'], 'external')
            self.assertEqual(row['job_kind'], 'long')
            self.assertGreater(row['deadline'] - row['started'], 6 * 24 * 3600)
            self.assertTrue(g.pulse('long_001', 'stage: collecting sources'))
            self.clock.advance(180)
            g.tick()
            reply = (self.root / 'replies' / 'long_001.002.reply.json').read_text()
            self.assertIn('PROGRESS: 1', reply)
            self.assertIn('stage: collecting sources', reply)
            self.assertEqual(g.get('long_001')['terminal'], None)
            # 4 hours later the request is still open, not killed by 600/720s.
            self.clock.advance(4 * 3600)
            jobdir = self.root / 'guard' / g.get('long_001')['job']
            intent = json.loads((jobdir / 'intent.json').read_text())
            probe_job.write(jobdir / 'progress.json', dict(
                intent, heartbeat=self.clock(), stage='stage: 4h checkpoint'))
            g.tick()
            self.assertIsNone(g.get('long_001')['terminal'])
            self.assertGreaterEqual(g.get('long_001')['progress_no'], 2)
            replies = sorted((self.root / 'replies').glob('long_001.*.reply.json'))
            self.assertGreaterEqual(len(replies), 4)
            last_info = json.loads(replies[-1].read_text())
            self.assertEqual(last_info['status'], 'info')
            self.assertGreaterEqual(int(last_info['text'].split('ELAPSED_SECS: ')[1]
                                           .split('\n')[0]), 14400)
            self.assertTrue(g.send('long_001', 'ok', 'hours-long task done', 'final'))
            n_before = len(list((self.root / 'replies').glob('long_001.*.reply.json')))
            self.clock.advance(180)
            g.tick()
            self.assertEqual(len(list((self.root / 'replies').glob('long_001.*.reply.json'))),
                             n_before)
            self.assertEqual(g.get('long_001')['terminal'], 'ok')
            self.assertEqual(g.db.execute(
                "SELECT COUNT(*) FROM receipts WHERE id='long_001' AND status='ok'").fetchone()[0], 1)

    def test_proof_inbox_ingestion_marks_confirmed_block(self):
        g = self.new_guard()
        g.init([])
        self.assertTrue(g.reserve('inboxproof_001', self.request('inboxproof_001')))
        self.assertTrue(g.claim('inboxproof_001', 'wake'))
        proof = self.proof_for('inboxproof_001')
        folder = self.root / 'guard' / 'proofs'
        folder.mkdir()
        (folder / 'inboxproof_001.json').write_text(json.dumps(proof))
        with mock.patch.object(guard.subprocess, 'run', side_effect=self.fake_reply(g)):
            g.tick()
        row = g.get('inboxproof_001')
        self.assertEqual(row['terminal'], 'error')
        self.assertEqual(row['blocked_kind'], 'confirmed_refusal')
        self.assertIsNone(row['reason'])
        self.assertEqual(g.db.execute(
            'SELECT COUNT(*) FROM notices WHERE reason=?',
            (guard.BLOCKED_REASON,)).fetchone()[0], 0)
        self.assertTrue((folder / 'done' / 'inboxproof_001.json').exists())

    def test_probe_job_budget_exclusive_start_and_cancel(self):
        d = Path(tempfile.mkdtemp(dir=self.root))
        probe_job.write(d / 'intent.json', {'job': 'j1', 'req_id': 'r1', 'digest': 'd1',
                                            'worker_digest': 'w1', 'deadline': 1720.0})
        clock = FakeClock(1000.0)
        probe_job.run(d, clock=clock, sleep=lambda s: clock.advance(s))
        data = json.loads((d / 'progress.json').read_text())
        self.assertEqual(data['result'], 'ok')
        self.assertGreaterEqual(data['heartbeat'] - data['started'], 610)
        with self.assertRaises(FileExistsError):
            probe_job.run(d, clock=clock, sleep=lambda _: None)


if __name__ == '__main__':
    unittest.main()
