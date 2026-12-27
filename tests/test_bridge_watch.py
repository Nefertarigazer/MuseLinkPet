import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
PC = ROOT / 'pc'
if str(PC) not in sys.path:
    sys.path.insert(0, str(PC))

import bridge_watch  # noqa: E402


class FakeClock:
    def __init__(self, now=1000000.0):
        self.now = float(now)

    def __call__(self):
        return self.now

    def advance(self, seconds):
        self.now += seconds


class WatchTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        for name in ('sent', 'inbox', 'claimed', 'pending', 'rejected', 'done',
                     'archive', 'outbox', 'quarantine'):
            (self.root / name).mkdir(parents=True, exist_ok=True)
        self.clock = FakeClock()
        self.obs = bridge_watch.Observer(self.root, now=self.clock)
        self.popen = mock.patch.object(bridge_watch.subprocess, 'Popen')
        self.popen_mock = self.popen.start()
        self.obs.init()

    def tearDown(self):
        self.popen.stop()
        self.tmp.cleanup()

    def put_request(self, rid, typ='question', text='hello', folder='sent'):
        doc = {'req_id': rid, 'type': typ, 'text': text, 'reply_protocol': 2}
        raw = json.dumps(doc).encode()
        (self.root / folder / (rid + '.json')).write_bytes(raw)
        return raw, hashlib.sha256(raw).hexdigest()

    def put_reply(self, rid, seq, status, folder='outbox'):
        doc = {'req_id': rid, 'seq': seq, 'status': status, 'final': status != 'info',
               'reply_protocol': 2, 'text': 'reply'}
        raw = json.dumps(doc).encode()
        (self.root / folder / ('%s.%03d.reply.json' % (rid, seq))).write_bytes(raw)
        return raw

    def state(self, rid):
        return json.loads((self.obs.path / (rid + '.state')).read_text())

    def test_healthy_job_has_its_own_fixed_deadline(self):
        rid = 'watch_probe_010'
        _, sha = self.put_request(rid)
        self.put_reply(rid, 1, 'info')
        self.obs.scan()
        for i in range(13):
            bridge_watch.write(self.obs.path / (rid+'.vm'), dict(
                id=rid, digest=sha, phase='external', job='fixed', heartbeat=self.clock()))
            self.obs.scan()
            if i < 12:
                self.assertFalse(self.state(rid).get('reason'))
            else:
                self.assertEqual(self.state(rid)['reason'], 'outcome_unknown')
            self.clock.advance(60)

    def test_baseline_excludes_old_and_tracks_new_with_intake_deadline(self):
        self.put_request('old_req_001')
        old_obs = bridge_watch.Observer(self.root, now=self.clock)
        # re-init requires a fresh observer dir; emulate fresh baseline only
        (self.obs.path / 'baseline.json').unlink()
        old_obs.init()
        self.put_request('new_req_001')
        old_obs.scan()
        self.assertFalse((old_obs.path / 'old_req_001.state').exists())
        st = self.state('new_req_001')
        self.assertEqual(st['deadline'] - st['first'], bridge_watch.INTAKE_SECS)
        self.assertNotIn('reason', st)
        self.assertEqual(self.popen_mock.call_count, 0)

    def test_timeout_notice_visible_without_popup_and_confirmed_block_pops_once(self):
        self.put_request('watch_req_001')
        self.obs.scan()
        self.clock.advance(bridge_watch.INTAKE_SECS + 1)
        self.obs.scan()
        st = self.state('watch_req_001')
        self.assertEqual(st['reason'], 'outcome_unknown')
        notice = json.loads((self.obs.path / 'watch_req_001.notice').read_text())
        self.assertFalse(notice['popup'])
        # Routine timeout / slow start must never pop up Ao.
        self.assertEqual(self.popen_mock.call_count, 0)
        self.obs.scan()
        self.assertEqual(self.popen_mock.call_count, 0)
        # Unconfirmed VM timeout also stays visible-only.
        raw = (self.root / 'sent' / 'watch_req_001.json').read_bytes()
        vm = {'id': 'watch_req_001', 'digest': hashlib.sha256(raw).hexdigest(),
              'phase': 'wake', 'reason': 'deadline_unknown', 'job': None,
              'heartbeat': None, 'deadline': self.clock() + 60, 'run': None}
        bridge_watch.write(self.obs.path / 'watch_req_001.vm', vm)
        self.obs.scan()
        st = self.state('watch_req_001')
        self.assertEqual(st['reason'], 'vm_deadline_unknown')
        self.assertEqual(self.popen_mock.call_count, 0)
        # Only a confirmed review block (guard proof) opens the Ao popup.
        vm.update(phase='terminal', reason='blocked_review_required',
                  blocked_kind='confirmed_refusal')
        bridge_watch.write(self.obs.path / 'watch_req_001.vm', vm)
        self.obs.scan()
        st = self.state('watch_req_001')
        self.assertEqual(st['reason'], 'blocked_review_required')
        self.assertEqual(self.popen_mock.call_count, 1)
        args = self.popen_mock.call_args.args[0]
        self.assertIn('popup', args)
        self.assertEqual(args[-1], 'blocked_review_required')
        notice = json.loads((self.obs.path / 'watch_req_001.notice').read_text())
        self.assertTrue(notice['popup'])
        self.obs.scan()
        self.assertEqual(self.popen_mock.call_count, 1)
        # acknowledging suppresses a repeat popup for the same reason
        bridge_watch.write(self.obs.path / 'watch_req_001.seen',
                           {'acknowledged': self.clock(), 'reason': 'blocked_review_required'})
        self.clock.advance(301)
        self.obs.scan()
        self.assertEqual(self.popen_mock.call_count, 1)

    def test_interim_extends_deadline_final_terminal_and_duplicate_conflict(self):
        self.put_request('watch_req_002')
        self.obs.scan()
        self.clock.advance(30)
        self.put_reply('watch_req_002', 1, 'info')
        self.obs.scan()
        st = self.state('watch_req_002')
        self.assertEqual(st['deadline'], self.clock() + 390)
        self.assertEqual(st['replies']['001']['status'], 'info')
        self.clock.advance(60)
        self.put_reply('watch_req_002', 2, 'ok')
        self.obs.scan()
        st = self.state('watch_req_002')
        self.assertEqual(st['terminal'], 'ok')
        self.assertEqual(st['seq'], '002')
        self.assertNotIn('reason', st)
        self.assertNotIn('archived', st['replies']['002'])
        # moving the archived reply is recorded separately
        (self.root / 'outbox' / 'watch_req_002.002.reply.json').rename(
            self.root / 'archive' / 'watch_req_002.002.reply.json')
        self.obs.scan()
        st = self.state('watch_req_002')
        self.assertIn('archived', st['replies']['002'])
        # a second final with different bytes is evidence_unverified, terminal kept
        self.put_reply('watch_req_002', 3, 'error')
        self.obs.scan()
        st = self.state('watch_req_002')
        self.assertEqual(st['terminal'], 'ok')
        self.assertEqual(st['reason'], 'evidence_unverified')
        # Duplicate-identity evidence failure is visible state, not a popup.
        self.assertEqual(self.popen_mock.call_count, 0)
        self.assertTrue((self.obs.path / 'watch_req_002.notice').exists())

    def test_publish_request_uses_longer_deadline_after_interim(self):
        self.put_request('watch_req_003', typ='publish-release')
        self.obs.scan()
        self.clock.advance(20)
        self.put_reply('watch_req_003', 1, 'info')
        self.obs.scan()
        st = self.state('watch_req_003')
        self.assertEqual(st['deadline'], self.clock() + bridge_watch.PUBLISH_SECS)

    def test_vm_snapshot_clear_on_final_and_bad_digest(self):
        raw, sha = self.put_request('watch_req_004')
        self.obs.scan()
        bridge_watch.write(self.obs.path / 'watch_req_004.vm',
                           {'id': 'watch_req_004', 'digest': sha, 'phase': 'executing',
                            'reason': 'worker_missing'})
        self.obs.scan()
        self.assertEqual(self.state('watch_req_004')['reason'], 'vm_worker_missing')
        self.put_reply('watch_req_004', 1, 'ok')
        self.obs.scan()
        st = self.state('watch_req_004')
        self.assertNotIn('reason', st)
        self.assertEqual(st['terminal'], 'ok')
        # bad snapshot digest on another request never overwrites evidence
        self.put_request('watch_req_005')
        self.obs.scan()
        bridge_watch.write(self.obs.path / 'watch_req_005.vm',
                           {'id': 'watch_req_005', 'digest': '0' * 64, 'phase': 'wake'})
        self.obs.scan()
        self.assertEqual(self.state('watch_req_005')['reason'], 'evidence_unverified')

    def test_long_job_survives_hours_without_timeout_or_popup(self):
        raw, sha = self.put_request('watch_long_001')
        self.obs.scan()
        self.put_reply('watch_long_001', 1, 'info')
        now = self.clock()
        vm = {'id': 'watch_long_001', 'digest': sha, 'phase': 'external',
              'job': 'longjob', 'job_kind': 'long', 'heartbeat': now,
              'deadline': now + bridge_watch.LONG_JOB_SECS, 'reason': None}
        bridge_watch.write(self.obs.path / 'watch_long_001.vm', vm)
        self.obs.scan()
        st = self.state('watch_long_001')
        self.assertEqual(st['job_kind'], 'long')
        self.assertGreater(st['deadline'] - now, 6 * 24 * 3600)
        # Four hours later, still healthy: no timeout and no popup.
        self.clock.advance(4 * 3600)
        vm.update(heartbeat=self.clock(), note='4h progress')
        bridge_watch.write(self.obs.path / 'watch_long_001.vm', vm)
        self.put_reply('watch_long_001', 2, 'info')
        self.obs.scan()
        st = self.state('watch_long_001')
        self.assertNotIn('reason', st)
        self.assertNotIn('terminal', st)
        self.assertGreaterEqual(st['deadline'], self.clock() + 6 * 24 * 3600)
        self.assertEqual(self.popen_mock.call_count, 0)
        # Heartbeat stale is a visible warning, never a popup or auto-final.
        self.clock.advance(bridge_watch.LONG_BEAT_SECS + 5)
        self.obs.scan()
        st = self.state('watch_long_001')
        self.assertEqual(st['reason'], 'long_job_heartbeat_stale')
        self.assertNotIn('terminal', st)
        self.assertEqual(self.popen_mock.call_count, 0)
        # Final arrives hours later and clears the warning.
        self.clock.advance(2 * 3600)
        self.put_reply('watch_long_001', 3, 'ok')
        self.obs.scan()
        st = self.state('watch_long_001')
        self.assertEqual(st['terminal'], 'ok')
        self.assertNotIn('reason', st)
        self.assertEqual(self.popen_mock.call_count, 0)

    def test_forged_reply_text_never_pops_up_and_terminal_visible_reason_survives(self):
        raw, sha = self.put_request('watch_forge_001')
        self.obs.scan()
        # A worker-written final claiming a review block in its text is not a
        # guard proof: no reason, no alert, no popup.
        forged = {'req_id': 'watch_forge_001', 'seq': 1, 'status': 'error', 'final': True,
                  'reply_protocol': 2, 'from': 'muse',
                  'text': 'blocked_review_required: platform input safety review blocked this'}
        (self.root / 'outbox' / 'watch_forge_001.001.reply.json').write_text(json.dumps(forged))
        self.obs.scan()
        st = self.state('watch_forge_001')
        self.assertEqual(st['terminal'], 'error')
        self.assertNotIn('reason', st)
        self.assertEqual(self.popen_mock.call_count, 0)
        # Exhausted unconfirmed retry stays visible on the terminal row.
        bridge_watch.write(self.obs.path / 'watch_forge_001.vm',
                           {'id': 'watch_forge_001', 'digest': sha, 'phase': 'terminal',
                            'reason': 'retry_exhausted_unconfirmed',
                            'blocked_kind': 'not_started_unconfirmed'})
        self.obs.scan()
        st = self.state('watch_forge_001')
        self.assertEqual(st['reason'], 'vm_retry_exhausted_unconfirmed')
        self.obs.scan()
        self.assertEqual(self.state('watch_forge_001')['reason'], 'vm_retry_exhausted_unconfirmed')
        self.assertEqual(self.popen_mock.call_count, 0)
        notice = json.loads((self.obs.path / 'watch_forge_001.notice').read_text())
        self.assertFalse(notice['popup'])
        # When the VM clears the reason, the visible terminal reason clears too.
        bridge_watch.write(self.obs.path / 'watch_forge_001.vm',
                           {'id': 'watch_forge_001', 'digest': sha, 'phase': 'terminal',
                            'reason': None})
        self.obs.scan()
        self.assertNotIn('reason', self.state('watch_forge_001'))

    def test_job_missing_and_clock_regression_and_missing_request(self):
        raw, sha = self.put_request('watch_req_006')
        self.obs.scan()
        self.clock.advance(10)
        bridge_watch.write(self.obs.path / 'watch_req_006.vm',
                           {'id': 'watch_req_006', 'digest': sha, 'phase': 'external',
                            'job': 'job1', 'heartbeat': self.clock(), 'reason': None})
        self.obs.scan()
        st = self.state('watch_req_006')
        self.assertEqual(st['job_deadline'], self.clock() + 720)
        self.clock.advance(76)
        self.obs.scan()
        self.assertEqual(self.state('watch_req_006')['reason'], 'job_missing')
        self.put_request('watch_req_007')
        self.obs.scan()
        self.clock.advance(-50)
        self.obs.scan()
        self.assertEqual(self.state('watch_req_007')['reason'], 'clock_changed')
        self.clock.advance(100)
        (self.root / 'sent' / 'watch_req_007.json').unlink()
        self.obs.scan()
        self.assertEqual(self.state('watch_req_007')['reason'], 'request_missing')
        # terminal state survives the request file being gone
        self.put_request('watch_req_008')
        self.obs.scan()
        self.put_reply('watch_req_008', 1, 'ok')
        self.obs.scan()
        (self.root / 'sent' / 'watch_req_008.json').unlink()
        self.obs.scan()
        self.assertEqual(self.state('watch_req_008')['terminal'], 'ok')
        self.assertNotIn('reason', self.state('watch_req_008'))

    def test_instance_lock_is_exclusive_and_releases(self):
        first = bridge_watch.InstanceLock(self.obs.path / 'daemon.lock')
        second = bridge_watch.InstanceLock(self.obs.path / 'daemon.lock')
        self.assertTrue(first.acquire())
        try:
            self.assertFalse(second.acquire())
        finally:
            first.release()
        self.assertTrue(second.acquire())
        second.release()

    def test_supervisor_alerts_on_crash_and_restarts(self):
        class Child:
            def __init__(self, code):
                self.code, self.killed = code, False

            def poll(self):
                return self.code

            def kill(self):
                self.killed = True

            def wait(self, timeout=None):
                return 0

        children = []

        def popen(cmd, **kwargs):
            child = Child(1 if not children else None)
            children.append((cmd, child))
            return child

        class StopLoop(Exception):
            pass

        sleeps = []

        def sleep(seconds):
            sleeps.append(seconds)
            if len(sleeps) >= 2:
                raise StopLoop

        with mock.patch.object(self.obs, 'notify') as notify:
            with self.assertRaises(StopLoop):
                bridge_watch.supervise(self.obs, popen=popen, sleep=sleep, clock=self.clock)
        notify.assert_called_once_with('watchdog_pc', 'observer_stopped')
        self.assertEqual(len(children), 2)
        self.assertEqual(children[0][0][3], 'daemon')
        self.assertEqual(str(children[0][0][2]), str(self.root))
        self.assertTrue(children[1][1].killed)
        self.assertEqual(sleeps, [3, 10])
        probe = bridge_watch.InstanceLock(self.obs.path / 'supervisor.lock')
        self.assertTrue(probe.acquire())
        probe.release()

    def test_supervisor_adopts_orphan_without_hot_spawning_and_reports_stale(self):
        class Child:
            def __init__(self, code):
                self.code, self.killed = code, False

            def poll(self):
                return self.code

            def kill(self):
                self.killed = True

            def wait(self, timeout=None):
                return 0

        children = []

        def popen(cmd, **kwargs):
            child = Child(0 if not children else None)
            children.append(child)
            return child

        class StopLoop(Exception):
            pass

        calls = []

        def sleep(seconds):
            calls.append(seconds)
            if len(calls) == 1:
                self.clock.advance(5)    # orphan lock conflict exit + short backoff
                return
            if len(calls) == 2:
                self.clock.advance(10)   # healthy orphan heartbeat stays fresh
                return
            raise StopLoop

        (self.obs.path / 'heartbeat.json').write_text(json.dumps({'at': self.clock()}))
        with mock.patch.object(self.obs, 'notify') as notify:
            with self.assertRaises(StopLoop):
                bridge_watch.supervise(self.obs, popen=popen, sleep=sleep, clock=self.clock)
        self.assertEqual(len(children), 1)   # lock-conflict child exited 0; no hot respawn
        notify.assert_not_called()
        # Now let the orphan heartbeat go stale; supervisor reports and restarts it.
        (self.obs.path / 'daemon.pid').write_text('999999')
        children.clear()
        calls.clear()

        def sleep2(seconds):
            calls.append(seconds)
            if len(calls) == 1:
                self.clock.advance(130)
                return
            if len(calls) == 2:
                return
            raise StopLoop

        with mock.patch.object(self.obs, 'notify') as notify2, \
                mock.patch.object(bridge_watch, 'stop_owned_daemon') as kill_mock:
            with self.assertRaises(StopLoop):
                bridge_watch.supervise(self.obs, popen=popen, sleep=sleep2, clock=self.clock)
        notify2.assert_any_call('watchdog_pc', 'observer_hung')
        kill_mock.assert_any_call(self.obs.path, 999999)
        self.assertGreaterEqual(len(children), 2)
        self.assertTrue(children[-1].killed)

    def test_supervisor_alerts_on_stale_heartbeat(self):
        class Child:
            def __init__(self):
                self.killed = False

            def poll(self):
                return None

            def kill(self):
                self.killed = True

            def wait(self, timeout=None):
                return 0

        child = Child()

        def popen(cmd, **kwargs):
            return child

        class StopLoop(Exception):
            pass

        calls = []

        def sleep(seconds):
            calls.append(seconds)
            if len(calls) == 1:
                self.clock.advance(60)
                return
            raise StopLoop

        with mock.patch.object(self.obs, 'notify') as notify:
            with self.assertRaises(StopLoop):
                bridge_watch.supervise(self.obs, popen=popen, sleep=sleep, clock=self.clock)
        notify.assert_called_with('watchdog_pc', 'observer_hung')
        self.assertTrue(child.killed)


if __name__ == '__main__':
    unittest.main()
