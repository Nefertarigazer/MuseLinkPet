"""Independent PC observer. No writes to the transport, identities, or archive.

Watches new request ids (baseline ids are never tracked/alerted) and gives
every request a local bounded deadline and visible review notice even if the
VM patrol, the alert chain or the event worker is down. It never sends or
re-executes a request and never turns an unknown outcome into ok/error.
"""
import argparse
import copy
import ctypes
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time
import uuid

ID = re.compile(r'[A-Za-z0-9][A-Za-z0-9_-]{2,95}')
HERE = Path(__file__).resolve().parent
DIRS = ('sent', 'inbox', 'claimed', 'pending', 'rejected', 'done')
SAFE = re.compile(r'[A-Za-z0-9_]{1,60}')
INTAKE_SECS = 300          # covers hook poll + 180s worker intake + transfer
INFO_SECS = 390
PUBLISH_SECS = 4 * 3600 + 360  # hours-scale release pipeline cap, aligned with the guard
JOB_SECS = 720             # fixed endurance probe only
JOB_BEAT_SECS = 75
LONG_BEAT_SECS = 900       # long tasks: visible warning only, never popup/kill
LONG_JOB_SECS = 7 * 24 * 3600
OBSERVER_STALE_SECS = 45
# Popup is reserved for a proven, confirmed input-review block that needs Ao.
# Routine timeouts, slow starts, long work, probe progress and observer health
# failures stay as visible state/notice only and must never pop up Ao.
POPUP_REASONS = {'blocked_review_required'}
TERMINAL_VISIBLE_REASONS = {'retry_limit_reached', 'retry_exhausted_unconfirmed'}
PUBLISH_TYPES = {'publish-release', 'publish-voicebridge'}


def write(path, obj):
    tmp = path.with_suffix('.' + uuid.uuid4().hex)
    with tmp.open('x', encoding='utf-8') as f:
        json.dump(obj, f, sort_keys=True, ensure_ascii=True)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def read(path, default=None):
    try:
        return json.loads(path.read_bytes())
    except FileNotFoundError:
        return default


def inventory(root):
    for folder in DIRS + ('archive', 'outbox', 'quarantine', 'ack', 'trash', 'read'):
        folder_path = root / folder
        if not folder_path.is_dir():
            continue
        for f in folder_path.glob('*'):
            rid = f.name.split('.')[0]
            if ID.fullmatch(rid):
                yield rid


def verify(path, rid, agent, seq):
    if not isinstance(agent, str) or not ID.fullmatch(agent):
        raise ValueError
    ps = Path(os.environ.get('SystemRoot', r'C:\Windows')) / 'System32/WindowsPowerShell/v1.0/powershell.exe'
    p = subprocess.run([str(ps), '-NonInteractive', '-NoProfile', '-ExecutionPolicy', 'Bypass',
                        '-File', str(HERE / 'verify-bridge-reply.ps1'), str(path), rid, agent,
                        str(seq)], timeout=15, capture_output=True,
                       creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    if p.returncode:
        raise ValueError('unverified')
    return json.loads(p.stdout)


def popup(directory, rid, reason):
    # Child owns the modal UI; the observer never waits for a click.
    title = 'MuseLink | ' + rid
    user = ctypes.windll.user32
    if user.FindWindowW(None, title):
        return
    if reason in POPUP_REASONS:
        body = (
            '平台输入安全审查已确证拦截此请求（未执行）。\n'
            'Confirmed platform input safety review block before execution.\n'
            '需要 Ao 审核/放行；不会自动重试或自动执行。\n'
            'Requires Ao review/release; no automatic retry or execution.\n'
            'reason=' + reason + '\n'
            'muse-call.cmd -Status ' + rid)
    else:
        body = (
            rid + '\n' + reason + '\n需要核查；这不是已确认的安全审查拦截。\n'
            'Needs review; this is NOT a confirmed safety-review block.\n'
            'muse-call.cmd -Status ' + rid)
    text = ('MuseLink test / 联调测试\n' if rid.startswith('test_') else '') + rid + '\n' + body
    if user.MessageBoxW(None, text, title, 0x40030) == 1:
        write(directory / (rid + '.seen'), {'acknowledged': time.time(), 'reason': reason})


class InstanceLock:
    """Non-blocking single-instance lock held for the life of the process."""
    def __init__(self, path):
        self.path = Path(path)
        self.fd = None

    def acquire(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        f = self.path.open('a+b')
        try:
            f.seek(0, 2)
            if f.tell() == 0:
                f.write(b'\0')
                f.flush()
            f.seek(0)
            if os.name == 'nt':
                import msvcrt
                msvcrt.locking(f.fileno(), msvcrt.LK_NBLCK, 1)
            else:
                import fcntl
                fcntl.flock(f.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            f.close()
            return False
        self.fd = f
        return True

    def release(self):
        if self.fd is None:
            return
        try:
            self.fd.seek(0)
            if os.name == 'nt':
                import msvcrt
                msvcrt.locking(self.fd.fileno(), msvcrt.LK_UNLCK, 1)
            else:
                import fcntl
                fcntl.flock(self.fd.fileno(), fcntl.LOCK_UN)
        except OSError:
            pass
        self.fd.close()
        self.fd = None


class Observer:
    def __init__(self, root, now=time.time):
        self.root = Path(root)
        self.path = self.root / 'observer'
        self.now = now

    def init(self):
        self.path.mkdir(parents=True, exist_ok=True)
        with (self.path / 'baseline.json').open('x') as f:
            json.dump(sorted(set(inventory(self.root))), f)
        write(self.path / 'heartbeat.json', {'at': self.now()})

    def notify(self, rid, reason):
        path = self.path / (rid + '.notice')
        sent = read(path, {})
        if sent.get('reason') == reason and 0 <= self.now() - sent.get('attempt', 0) < 300:
            return
        if read(self.path / (rid + '.seen'), {}).get('reason') == reason:
            return
        eligible = reason in POPUP_REASONS
        if not eligible:
            # Visible notice/state only; never a false popup to Ao.
            write(path, {'attempt': self.now(), 'reason': reason,
                         'already_open': False, 'popup': False})
            return
        title = 'MuseLink | ' + rid
        try:
            shown = bool(ctypes.windll.user32.FindWindowW(None, title))
        except AttributeError:  # non-Windows test environment
            shown = False
        if not shown:
            subprocess.Popen([sys.executable, str(Path(__file__).resolve()), str(self.root),
                              'popup', rid, reason],
                             creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
        write(path, {'attempt': self.now(), 'reason': reason, 'already_open': shown,
                     'popup': True})

    def scan(self, notify=True):
        baseline = read(self.path / 'baseline.json')
        if not isinstance(baseline, list):
            raise RuntimeError('baseline required')
        excluded = {s.lower() for s in baseline}
        live = set(inventory(self.root))
        live.update(f.stem for f in self.path.glob('*.state'))
        for rid in sorted(live):
            if rid.lower() in excluded or not ID.fullmatch(rid):
                continue
            f = self.path / (rid + '.state')
            old = {}
            try:
                old = read(f, {})
                if not isinstance(old, dict):
                    old = {}
                    raise ValueError('bad state')
                data = self.inspect(rid, copy.deepcopy(old))
            except (ValueError, AttributeError, KeyError, TypeError, OSError,
                    subprocess.SubprocessError, json.JSONDecodeError):
                data = dict(old, req_id=rid, reason='evidence_unverified')
            try:
                if data != old:
                    write(f, data)
                if notify and data.get('reason'):
                    self.notify(rid, data['reason'])
            except (OSError, subprocess.SubprocessError) as exc:
                log_line(self, 'observer_io %s %s' % (rid, type(exc).__name__))
                if notify:
                    self.notify('watchdog_pc', 'observer_io')
        write(self.path / 'heartbeat.json', {'at': self.now()})

    def inspect(self, rid, state):
        now = self.now()
        path = next((self.root / d / (rid + '.json') for d in DIRS
                     if (self.root / d / (rid + '.json')).exists()), None)
        if path is None:
            if state.get('terminal'):
                return state
            return dict(state, req_id=rid, reason='request_missing')
        raw = path.read_bytes()
        sha = hashlib.sha256(raw).hexdigest()
        doc = json.loads(raw)
        if not isinstance(doc, dict) or doc.get('req_id') != rid \
                or state.get('digest', sha) != sha:
            raise ValueError
        inner_doc = doc
        if doc.get('v') == 3 and isinstance(doc.get('signed'), str):
            try:
                inner_doc = json.loads(doc['signed'])
            except (ValueError, TypeError):
                inner_doc = doc
        publish = isinstance(inner_doc, dict) and inner_doc.get('type') in PUBLISH_TYPES
        if not state.get('digest'):
            state = dict(req_id=rid, digest=sha, first=now, replies={},
                         deadline=now + INTAKE_SECS,
                         request_type=str(inner_doc.get('type', '') if isinstance(inner_doc, dict)
                                          else '')[:40])
        if (self.root / 'claimed' / path.name).exists():
            state.setdefault('claim_observed', now)
        remote = read(self.path / (rid + '.vm'), {})
        if remote:
            if remote.get('digest') != sha or remote.get('id') != rid:
                raise ValueError
            state['vm'] = {k: remote.get(k) for k in
                           ('phase', 'heartbeat', 'deadline', 'job', 'job_kind',
                            'reason', 'run', 'blocked_kind', 'retry_root',
                            'retry_no', 'note')}
            rr = remote.get('reason')
            if rr in POPUP_REASONS:
                state['reason'] = rr
            elif isinstance(rr, str) and SAFE.fullmatch(rr):
                state['reason'] = 'vm_' + rr
            elif str(state.get('reason', '')).startswith('vm_'):
                state.pop('reason', None)
        for directory in ('outbox', 'archive'):
            folder = self.root / directory
            if not folder.is_dir():
                continue
            for f in folder.glob(rid + '.*json'):
                match = re.fullmatch(re.escape(rid) + r'(?:\.(\d{3}))?\.reply\.json', f.name)
                if not match:
                    continue
                key = match[1] or '000'
                raw = f.read_bytes()
                checksum = hashlib.sha256(raw).hexdigest()
                saved = state['replies'].get(key)
                if saved:
                    if saved['sha'] != checksum:
                        raise ValueError('reply bytes changed')
                    if directory == 'archive':
                        saved.setdefault('archived', now)
                    continue
                d = json.loads(raw)
                if doc.get('v') == 3:
                    d = verify(f, rid, doc.get('agent_id'), int(key))
                if not isinstance(d, dict) or d.get('req_id') != rid \
                        or (key != '000' and d.get('seq') != int(key)):
                    raise ValueError
                status = d.get('status')
                if status not in ('ok', 'info', 'needs-user', 'error') \
                        or d.get('final', status != 'info') != (status != 'info'):
                    raise ValueError
                if status != 'info':
                    if state.get('terminal'):
                        raise ValueError('second final reply')
                    state.update(terminal=status, seq=key, arrival=now)
                    if state.pop('reason', None):
                        state['resolved_at'] = now
                elif len(state['replies']) == 0:
                    state['deadline'] = now + (PUBLISH_SECS if publish else INFO_SECS)
                state['replies'][key] = dict(sha=checksum, status=status, arrival=now)
        if state.get('terminal'):
            rr = remote.get('reason')
            if rr in POPUP_REASONS:
                state['reason'] = rr
            elif rr in TERMINAL_VISIBLE_REASONS:
                # Terminal visible VM state (retry budget exhausted/unconfirmed);
                # never a popup.
                state['reason'] = 'vm_' + rr
            elif state.get('reason', '').startswith('vm_'):
                state.pop('reason', None)
            return state
        if remote.get('job') and remote.get('phase') == 'external':
            if remote.get('job_kind') == 'long' or state.get('job_kind') == 'long':
                # A handed-off long task is bounded by hours/days, not by the
                # 600 s worker or 720 s probe budget. Progress infos and the
                # bridge-side 180 s cadence keep it alive; heartbeat loss is a
                # visible warning only, never a popup or final.
                state['job_kind'] = 'long'
                dl = remote.get('deadline')
                if isinstance(dl, (int, float)) and not isinstance(dl, bool):
                    state['deadline'] = dl
                    state['job_deadline'] = dl
                else:
                    state['deadline'] = max(state.get('deadline', 0),
                                            now + LONG_JOB_SECS)
                if state.get('last_job_beat') != remote.get('heartbeat'):
                    state.update(last_job_beat=remote.get('heartbeat'),
                                 beat_observed=now)
                    if state.get('reason') == 'long_job_heartbeat_stale':
                        state.pop('reason', None)
                if now - state.get('beat_observed', state['first']) > LONG_BEAT_SECS:
                    state.setdefault('reason', 'long_job_heartbeat_stale')
                elif state.get('reason') in ('long_job_heartbeat_stale', 'outcome_unknown'):
                    # A fresh verified long-job heartbeat recovers earlier
                    # visible timeout/stale warnings.
                    state.pop('reason', None)
                if now >= state['deadline']:
                    state.setdefault('reason', 'outcome_unknown')
            else:
                # A verified fixed-probe handoff has its own fixed budget.
                # Never extend that budget on later pulses or after restart.
                state['deadline'] = state.setdefault('job_deadline', now + JOB_SECS)
                if state.get('last_job_beat') != remote.get('heartbeat'):
                    state.update(last_job_beat=remote.get('heartbeat'), beat_observed=now)
                if now - state.get('beat_observed', state['first']) > JOB_BEAT_SECS:
                    state['reason'] = 'job_missing'
                if now >= state['job_deadline']:
                    state.setdefault('reason', 'outcome_unknown')
        if now < state['first']:
            state.setdefault('reason', 'clock_changed')
        elif now >= state['deadline']:
            state.setdefault('reason', 'outcome_unknown')
        return state


def log_line(obs, message):
    try:
        obs.path.mkdir(parents=True, exist_ok=True)
        with (obs.path / 'observer.log').open('a', encoding='utf-8') as f:
            f.write('%f %s\n' % (time.time(), message[:400]))
    except OSError:
        pass


def stop_owned_daemon(directory, pid):
    # Never terminate a PID on the strength of a stale PID file alone.
    # Check the executable and exact daemon command while holding its handle.
    if os.name != 'nt' or not 0 < pid < 2**32:
        return
    import ctypes.wintypes as wt
    kernel = ctypes.windll.kernel32
    kernel.OpenProcess.restype = wt.HANDLE
    handle = wt.HANDLE(kernel.OpenProcess(0x1001, False, pid))
    if not handle:
        return
    try:
        exe = ctypes.create_unicode_buffer(32768)
        length = wt.DWORD(len(exe))
        if not kernel.QueryFullProcessImageNameW(handle, 0, exe, ctypes.byref(length)):
            return
        if Path(exe.value).name.lower() not in ('python.exe', 'pythonw.exe'):
            return
        ps = Path(os.environ['SystemRoot']) / 'System32/WindowsPowerShell/v1.0/powershell.exe'
        result = subprocess.run([str(ps), '-NoProfile', '-NonInteractive', '-Command',
            '[Console]::OutputEncoding=[Text.Encoding]::UTF8;'
            '(Get-CimInstance Win32_Process -Filter "ProcessId=%d").CommandLine' % pid],
            timeout=8, capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW)
        if result.returncode:
            return
        shell = ctypes.windll.shell32
        shell.CommandLineToArgvW.restype = ctypes.POINTER(wt.LPWSTR)
        count = ctypes.c_int()
        argv = shell.CommandLineToArgvW(result.stdout.decode('utf-8-sig').strip(), ctypes.byref(count))
        if argv:
            try:
                if (count.value == 4 and Path(argv[1]) == Path(__file__).resolve()
                        and Path(argv[2]) == directory.parent and argv[3] == 'daemon'):
                    kernel.TerminateProcess(handle, 1)
            finally:
                kernel.LocalFree(argv)
    except (OSError, UnicodeError, subprocess.SubprocessError):
        return
    finally:
        kernel.CloseHandle(handle)


def supervise(obs, popen=None, sleep=time.sleep, clock=time.time):
    """Supervisor for the scheduled task: keeps one daemon alive and raises a
    visible notice when it exits abnormally or stops refreshing its heartbeat.
    The instance lock prevents two scheduled instances from supervising.
    A daemon left behind by a crashed supervisor holds daemon.lock: the new
    supervisor adopts it by heartbeat (instead of hot-spawning lock conflicts)
    and terminates its recorded PID if the heartbeat stays stale past 120 s."""
    popen = popen or subprocess.Popen
    lock = InstanceLock(obs.path / 'supervisor.lock')
    if not lock.acquire():
        print('SUPERVISOR_ALREADY_RUNNING')
        return 0
    child = None

    def start():
        return popen([sys.executable, str(Path(__file__).resolve()), str(obs.root), 'daemon'],
                     creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))

    def heartbeat_age():
        return clock() - read(obs.path / 'heartbeat.json', {}).get('at', 0)

    def stop_child():
        if child is not None and child.poll() is None:
            try:
                child.kill()
                child.wait(timeout=5)
            except (OSError, subprocess.SubprocessError):
                pass

    try:
        child = start()
        while True:
            if child is not None:
                code = child.poll()
                if code is not None:
                    if code != 0:
                        log_line(obs, 'daemon_exit code=%s' % code)
                        obs.notify('watchdog_pc', 'observer_stopped')
                    else:
                        log_line(obs, 'daemon_exit code=0')
                    stop_child()
                    child = None
                    sleep(3)
                    if code != 0:
                        # Real crash: restart immediately after the short backoff.
                        child = start()
            age = heartbeat_age()
            if age > OBSERVER_STALE_SECS:
                log_line(obs, 'daemon_stale age=%.1f' % age)
                obs.notify('watchdog_pc', 'observer_hung')
                if age > 120:
                    log_line(obs, 'daemon_restart after stale age=%.1f' % age)
                    stop_child()
                    child = None
                    try:
                        pid = int((obs.path / 'daemon.pid').read_text().strip())
                        if pid > 0 and pid != os.getpid():
                            stop_owned_daemon(obs.path, pid)
                    except (OSError, ValueError):
                        pass
                    sleep(3)
                    child = start()
                    continue
            if child is None and age > 15:
                # Either the old daemon exited leaving no heartbeat, or a hung
                # orphan is about to be replaced once its PID is terminated.
                child = start()
            sleep(10)
    finally:
        stop_child()
        lock.release()


def main():
    p = argparse.ArgumentParser()
    p.add_argument('root', type=Path)
    p.add_argument('command', choices=['init', 'scan', 'daemon', 'supervise', 'health',
                                       'popup', 'notify', 'ids'])
    p.add_argument('extra', nargs='*')
    a = p.parse_args()
    obs = Observer(a.root)
    if a.command == 'init':
        obs.init()
    elif a.command == 'ids':
        print(json.dumps(sorted(set(inventory(obs.root)))))
    elif a.command == 'health':
        age = time.time() - read(obs.path / 'heartbeat.json', {}).get('at', 0)
        print('observer_age_s', round(age, 1))
        if not 0 <= age <= OBSERVER_STALE_SECS:
            obs.notify('watchdog_pc', 'observer_stopped')
            return 1
    elif a.command == 'popup':
        if len(a.extra) < 2:
            return 2
        rid, reason = a.extra[0], a.extra[1]
        if not ID.fullmatch(rid) or not SAFE.fullmatch(reason):
            raise ValueError
        popup(obs.path, rid, reason)
    elif a.command == 'notify':
        if len(a.extra) < 2:
            return 2
        rid, reason = a.extra[0], a.extra[1]
        if not ID.fullmatch(rid) or not SAFE.fullmatch(reason):
            raise ValueError
        obs.notify(rid, reason)
    elif a.command == 'daemon':
        lock = InstanceLock(obs.path / 'daemon.lock')
        if not lock.acquire():
            print('DAEMON_ALREADY_RUNNING')
            return 0
        pid_path = obs.path / 'daemon.pid'
        try:
            pid_path.write_text(str(os.getpid()))
            while True:
                try:
                    obs.scan()
                except Exception as exc:
                    log_line(obs, 'daemon_error %s: %s' % (type(exc).__name__, str(exc)[:300]))
                time.sleep(10)
        finally:
            try:
                if pid_path.read_text().strip() == str(os.getpid()):
                    pid_path.unlink()
            except OSError:
                pass
            lock.release()
    elif a.command == 'supervise':
        return supervise(obs)
    else:
        obs.scan()
    return 0


if __name__ == '__main__':
    sys.exit(main())
