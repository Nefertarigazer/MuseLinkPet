"""Durable new-request fence, state machine and deterministic patrol.

Only the postman may reserve/claim work. A request id is bound to the digest
of the request body it was first seen with; old ids (held baseline) are never
routed, replied, executed or closed by this module. Times are local wall-clock
Unix seconds and are stored with every transition; file mtimes are never used
to reconstruct a start or a lifetime.

The resident bridge service calls tick() periodically and sync_guard delivers
durable receipts separately from the event worker, so a rejected, crashed,
stuck or slow worker cannot leave a new request without a bounded, visible
disposition.
"""
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import subprocess
import sys
import tempfile
import time
import uuid

from probe_job import write

HERE = Path(__file__).resolve().parent
ID = re.compile(r'[A-Za-z0-9][A-Za-z0-9_-]{2,95}')
REPLIES = {'ok', 'error', 'needs-user', 'info'}
PHASES = {'routing', 'wake', 'pipeline', 'rejected', 'duplicate', 'pending',
          'executing', 'publishing', 'external', 'refused', 'terminal'}
WAKE_BUDGET = 120        # PC inbox -> early receipt or independent alert
SHORT_BUDGET = 390       # worker start -> final reply / safe handoff (<420s)
PIPELINE_BUDGET = 900    # publish-release total deadline under guard
JOB_BUDGET = 720         # supervised external job total deadline
JOB_STALE = 60           # external heartbeat older than this is overdue
WORKER_STALE = 120       # executing/publishing without a pulse this long
DELIVERY_GRACE = 45      # final ledger entry not confirmed on PC by then
MAX_SEQ = 999
PROBE_TEXT = 'MuseLink endurance probe 610'
HIST_DIRS = ('inbox', 'claimed', 'sent', 'working', 'pending', 'processed', 'done',
             'envelopes', 'rejected', 'verdicts', 'replies', 'archive', 'outbox',
             'alerts')


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def _id(value):
    return isinstance(value, str) and bool(ID.fullmatch(value))


def reply_doc(raw):
    """Parse a v2 reply or the signed inner document of a v3 reply."""
    outer = json.loads(raw)
    if not isinstance(outer, dict):
        raise ValueError('bad reply')
    obj = json.loads(outer['signed']) if outer.get('v') == 3 else outer
    if not isinstance(obj, dict):
        raise ValueError('bad reply')
    if obj.get('status') not in REPLIES:
        raise ValueError('bad reply')
    final = obj.get('final', obj['status'] != 'info')
    if final is not (obj['status'] != 'info'):
        raise ValueError('bad reply')
    seq = obj.get('seq', 0)
    if type(seq) is not int or not 0 <= seq <= MAX_SEQ:
        raise ValueError('bad reply seq')
    return obj


def request_proto(raw):
    try:
        d = json.loads(raw)
    except (ValueError, AttributeError):
        return 1
    if not isinstance(d, dict):
        return 1
    if d.get('v') == 3:
        return 3
    inner = d.get('inner') if isinstance(d.get('inner'), dict) else d
    p = inner.get('reply_protocol', 1)
    return p if type(p) is int and p in (1, 2, 3) else 1


def request_source(raw):
    try:
        d = json.loads(raw)
        if not isinstance(d, dict):
            return 'unparseable'
        v = d.get('agent_id') or d.get('from') or ''
        if not isinstance(v, str):
            return 'unverified'
        v = v[:96]
        return v if _id(v) else 'unverified'
    except (ValueError, AttributeError):
        return 'unparseable'


def history(root):
    for name in HIST_DIRS:
        folder = root / name
        if not folder.is_dir():
            continue
        for path in folder.glob('*'):
            rid = path.name.split('.')[0]
            if _id(rid):
                yield rid


class Guard:
    def __init__(self, root, clock=time.time):
        self.root = Path(root)
        self.path = self.root / 'guard'
        self.path.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.clock = clock
        self.db = sqlite3.connect(str(self.path / 'state.db'), timeout=10)
        self.db.row_factory = sqlite3.Row
        self.db.execute('PRAGMA busy_timeout=10000')
        self.db.execute('PRAGMA journal_mode=WAL')
        self.db.execute('PRAGMA synchronous=FULL')
        self.db.executescript('''
        CREATE TABLE IF NOT EXISTS requests(
            id TEXT PRIMARY KEY COLLATE NOCASE, digest TEXT NOT NULL, proto INTEGER DEFAULT 1,
            source TEXT, received REAL, claimed REAL, started REAL, heartbeat REAL,
            deadline REAL, phase TEXT, job TEXT UNIQUE, invocation TEXT UNIQUE,
            run TEXT UNIQUE, worker TEXT, terminal TEXT, seq INTEGER, reason TEXT,
            delivered REAL, archived REAL, ack REAL, visible REAL, worker_digest TEXT);
        CREATE TABLE IF NOT EXISTS events(
            n INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT, at REAL, kind TEXT, detail TEXT);
        CREATE TABLE IF NOT EXISTS held(id TEXT PRIMARY KEY COLLATE NOCASE);
        CREATE TABLE IF NOT EXISTS notices(id TEXT, reason TEXT, at REAL, PRIMARY KEY(id, reason));
        CREATE TABLE IF NOT EXISTS receipts(id TEXT, seq INTEGER, digest TEXT, status TEXT,
            at REAL, destination TEXT, arrived REAL, PRIMARY KEY(id, seq));
        CREATE TABLE IF NOT EXISTS actions(id TEXT, kind TEXT, at REAL, state TEXT,
            PRIMARY KEY(id, kind));
        ''')

    def close(self):
        try:
            self.db.close()
        except Exception:
            pass

    # ---------- baseline / queries ----------
    def init(self, pc_ids):
        if (self.path / 'enabled').exists():
            raise ValueError('already enabled')
        ids = set(history(self.root)) | set(pc_ids)
        for i in ids:
            if not _id(i):
                raise ValueError('bad baseline id')
        with self.db:
            self.db.executemany('INSERT OR IGNORE INTO held VALUES(?)', [(i,) for i in ids])
        write(self.path / 'enabled', dict(at=self.clock(), count=len(ids)))

    def enabled(self):
        return (self.path / 'enabled').is_file()

    def get(self, rid):
        return self.db.execute('SELECT * FROM requests WHERE id=?', (rid,)).fetchone()

    def event(self, rid, kind, detail=''):
        self.db.execute('INSERT INTO events(id,at,kind,detail) VALUES(?,?,?,?)',
                        (rid, self.clock(), kind, str(detail)[:600]))

    def alert(self, rid, reason):
        """Record a review notice and surface it through the alert directory.

        The alert file is only an input to bridge-alert-watch; PC visibility is
        carried independently by the observer snapshot and the PC popup.
        """
        reason = re.sub(r'[^A-Za-z0-9_]', '_', str(reason))[:60] or 'unknown'
        inserted = 0
        with self.db:
            inserted = self.db.execute('INSERT OR IGNORE INTO notices VALUES(?,?,?)',
                                       (rid, reason, self.clock())).rowcount
            if inserted:
                self.db.execute('UPDATE requests SET reason=? WHERE id=?', (reason, rid))
                self.event(rid, 'alert_queued', reason)
        if inserted:
            self._alert_file(rid, reason)

    def _alert_file(self, rid, reason):
        try:
            alerts = self.root / 'alerts'
            alerts.mkdir(parents=True, exist_ok=True)
            target = alerts / (rid + '.txt')
            line = ('%s guard needs review: reason=%s; outcome unknown. Do not resend; '
                    'check with bridge-reply-status.sh %s and guard.py status %s'
                    % (rid, reason, rid, rid))
            old = ''
            try:
                old = target.read_text(encoding='utf-8')
            except OSError:
                pass
            if line in old.splitlines():
                return
            text = (old.rstrip('\n') + '\n' if old.strip() else '') + line + '\n'
            tmp = alerts / ('.' + rid + '.' + uuid.uuid4().hex + '.tmp')
            with tmp.open('w', encoding='utf-8') as f:
                f.write(text)
                f.flush()
                os.fsync(f.fileno())
            os.replace(tmp, target)
        except OSError:
            pass

    # ---------- intake fence ----------
    def reserve(self, rid, raw):
        if not _id(rid) or not self.enabled():
            return False
        sha = digest(raw)
        source = request_source(raw)
        proto = request_proto(raw)
        conflict = False
        result = False
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            if self.db.execute('SELECT 1 FROM held WHERE id=?', (rid,)).fetchone():
                result = False
            else:
                row = self.get(rid)
                now = self.clock()
                if row:
                    if row['digest'] != sha:
                        conflict = True
                    # A crash between reserve and claim leaves phase 'routing';
                    # nothing was executed or moved on the PC yet, so the same
                    # bytes may continue until the routing deadline.
                    elif (row['phase'] == 'routing' and not row['terminal']
                          and not row['reason'] and row['started'] is None
                          and row['deadline'] is not None and now < row['deadline']):
                        self.event(rid, 'route_retry')
                        result = True
                else:
                    self.db.execute(
                        '''INSERT INTO requests(id,digest,proto,source,received,deadline,phase)
                           VALUES(?,?,?,?,?,?,'routing')''',
                        (rid, sha, proto, source, now, now + WAKE_BUDGET))
                    self.event(rid, 'route_intent', sha)
                    result = True
        if conflict:
            self.alert(rid, 'digest_conflict')
        return result

    def claim(self, rid, phase):
        if phase not in ('wake', 'pipeline', 'rejected', 'duplicate', 'pending'):
            return False
        f = self.root / 'inbox' / (rid + '.json')
        sha = digest(f.read_bytes()) if f.is_file() else None
        if phase in ('wake', 'pipeline') and sha is None:
            return False
        now = self.clock()
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            n = self.db.execute('''UPDATE requests SET phase=?,claimed=?,worker_digest=?
                WHERE id=? AND phase='routing' AND terminal IS NULL AND reason IS NULL
                AND deadline>=?''', (phase, now, sha, rid, now)).rowcount
            if not n:
                return False
            self.event(rid, 'claim', phase)
            return True

    # ---------- worker / pipeline lifecycle ----------
    def pipeline(self, rid, path):
        raw = Path(path).read_bytes()
        now = self.clock()
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            row = self.get(rid)
            if not row or row['terminal'] or row['reason']:
                return False
            if row['phase'] != 'pipeline' or row['started'] is not None:
                return False
            if row['deadline'] is None or now > row['deadline']:
                return False
            if row['claimed'] is None or row['claimed'] > now or row['worker_digest'] != digest(raw):
                return False
            self.db.execute('''UPDATE requests SET phase='publishing',started=?,heartbeat=?,
                               deadline=? WHERE id=?''',
                            (now, now, now + PIPELINE_BUDGET, rid))
            self.event(rid, 'pipeline_intent')
            return True

    def begin(self, rid):
        """Called by the approved execute worker after input review passed."""
        try:
            raw = (self.root / 'inbox' / (rid + '.json')).read_bytes()
            req = json.loads(raw)
        except (OSError, ValueError):
            return False
        if not isinstance(req, dict) or req.get('req_id') != rid:
            return False
        now = self.clock()
        sha = digest(raw)
        # begin grants permission to execute. A successful earlier ACK never
        # authorizes a second caller, even after a restart.
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            if not self.db.execute("""UPDATE requests SET started=?,heartbeat=?,deadline=?,
                phase='executing' WHERE id=? AND phase='wake' AND started IS NULL
                AND terminal IS NULL AND reason IS NULL AND claimed<=? AND deadline>?
                AND worker_digest=?""", (now, now, now + SHORT_BUDGET, rid, now, now, sha)).rowcount:
                return False
            self.event(rid, 'begin_intent')
        if not self.send(rid, 'info', 'Received. Check with the original request ID.', 'ack'):
            self.alert(rid, 'ack_unconfirmed')
            return False
        if not self.pulse(rid):
            # pulse only fails on a backwards clock; keep the phase but alert.
            self.alert(rid, 'clock_changed')
            return False
        return True

    def pulse(self, rid):
        now = self.clock()
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            row = self.get(rid)
            if not row or row['terminal'] or row['reason']:
                return False
            if row['phase'] not in ('executing', 'publishing') or row['started'] is None:
                return False
            if now < row['started'] or now >= row['deadline']:
                return False
            prev = row['heartbeat']
            beat = now if prev is None or now > prev else prev
            if self.db.execute('''UPDATE requests SET heartbeat=? WHERE id=? AND terminal IS NULL
                                  AND phase IN ('executing','publishing')''',
                               (beat, rid)).rowcount:
                self.event(rid, 'heartbeat')
                return True
            return False

    def handoff(self, rid):
        """Transfer only the fixed, locally enabled harmless endurance probe."""
        try:
            raw = (self.root / 'inbox' / (rid + '.json')).read_bytes()
            req = json.loads(raw)
        except (OSError, ValueError):
            return False
        if (not (self.path / 'allow-probe').exists() or req.get('type') != 'question'
                or req.get('text') != PROBE_TEXT or req.get('payload')):
            return False
        job = uuid.uuid4().hex
        now = self.clock()
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            row = self.get(rid)
            if not row or row['phase'] != 'executing' or row['terminal'] or row['reason']:
                return False
            if (row['started'] is None or row['started'] > now or row['deadline'] is None
                    or now > row['deadline'] or row['worker_digest'] != digest(raw)):
                return False
            self.db.execute('''UPDATE requests SET phase='external',job=?,heartbeat=?,deadline=?
                               WHERE id=?''', (job, now, now + JOB_BUDGET, rid))
            self.event(rid, 'job_intent', job)
        path = self.path / job
        path.mkdir(mode=0o700)
        write(path / 'intent.json', dict(job=job, req_id=rid, digest=row['digest'],
                                         worker_digest=digest(raw), deadline=now + JOB_BUDGET))
        # The worker only commits the handoff. The resident service, outside
        # the worker lifetime, owns the fixed subprocess and its hard timeout.
        if not self.send(rid, 'info', 'Job ' + job + '; query the original request ID.', 'handoff'):
            self.alert(rid, 'send_unknown')
            return False
        return True

    def dispatch_probes(self, submit):
        """Only called by the supervised resident. Never retry an uncertain launch."""
        rows = self.db.execute("""
            SELECT r.* FROM requests r JOIN actions a ON r.id=a.id
            WHERE r.phase='external' AND r.terminal IS NULL AND r.reason IS NULL
            AND a.kind='handoff' AND a.state='done'
            AND NOT EXISTS (SELECT 1 FROM actions b WHERE b.id=r.id AND b.kind='launch')
        """).fetchall()
        for row in rows:
            rid, job = row['id'], row['job']
            if not job or not re.fullmatch('[0-9a-f]{32}', job):
                self.alert(rid, 'job_mismatch')
                continue
            path = self.path / job
            try:
                intent = json.loads((path / 'intent.json').read_bytes())
                if (intent != dict(job=job, req_id=rid, digest=row['digest'],
                                   worker_digest=row['worker_digest'], deadline=row['deadline'])
                        or not (self.path / 'allow-probe').is_file()
                        or path.is_symlink() or (path/'cancel').exists()
                        or (path/'started').exists() or (path/'progress.json').exists()):
                    self.alert(rid, 'job_unavailable')
                    continue
                now = self.clock()
                with self.db:
                    if not self.db.execute("""
                        INSERT OR IGNORE INTO actions
                        SELECT id,'launch',?,'intent' FROM requests WHERE id=?
                        AND phase='external' AND terminal IS NULL AND reason IS NULL
                        AND deadline>? AND heartbeat BETWEEN ? AND ?
                    """, (now, rid, now+610, now-JOB_STALE, now)).rowcount:
                        continue
                    self.event(rid, 'launch_intent', job)
                submit(rid, path, row['deadline'])
            except (OSError, ValueError, RuntimeError):
                self.alert(rid, 'job_launch_unknown')

    # ---------- replies / ledger ----------
    def send(self, rid, status, text, kind):
        if status not in REPLIES:
            return False
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            row = self.get(rid)
            if not row:
                return False
            if row['terminal']:
                return kind == 'final' and row['terminal'] == status
            act = self.db.execute('SELECT state,at FROM actions WHERE id=? AND kind=?',
                                  (rid, kind)).fetchone()
            if act and act['state'] == 'done':
                return True
            if act:
                # A previous attempt has an unknown outcome. Reconcile against
                # the durable ledger, never blindly repeat the call.
                if kind == 'final' and row['terminal'] == status:
                    self.db.execute("UPDATE actions SET state='done' WHERE id=? AND kind=?",
                                    (rid, kind))
                    return True
                self.event(rid, 'send_reconcile_unknown', kind)
                return False
            self.db.execute('INSERT INTO actions VALUES(?,?,?,?)',
                            (rid, kind, self.clock(), 'intent'))
            self.event(rid, 'send_intent', kind)
        tmp = None
        try:
            with tempfile.TemporaryDirectory(dir=str(self.path)) as directory:
                f = Path(directory) / 'message'
                f.write_text(text, encoding='utf-8')
                p = subprocess.run(['bash', str(HERE / 'muse-bridge-reply.sh'), rid,
                                    status, str(f)], capture_output=True, timeout=40)
            if p.returncode == 0:
                with self.db:
                    self.db.execute("UPDATE actions SET state='done' WHERE id=? AND kind=?",
                                    (rid, kind))
                    self.event(rid, 'send_returned', kind)
                return True
            with self.db:
                self.db.execute("UPDATE actions SET state='failed' WHERE id=? AND kind=?",
                                (rid, kind))
                self.event(rid, 'send_failed', '%s rc=%s' % (kind, p.returncode))
        except (OSError, subprocess.SubprocessError) as exc:
            with self.db:
                self.event(rid, 'send_timeout', '%s %s' % (kind, type(exc).__name__))
        self.alert(rid, 'send_unknown')
        return False

    def record(self, rid, raw):
        d = reply_doc(raw)
        seq = d.get('seq', 0)
        if d.get('req_id') != rid:
            raise ValueError('unbound reply')
        sha = digest(raw)
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            row = self.get(rid)
            if not row:
                raise ValueError('unknown request')
            old = self.db.execute('SELECT digest FROM receipts WHERE id=? AND seq=?',
                                  (rid, seq)).fetchone()
            if old:
                if old[0] != sha:
                    raise ValueError('changed receipt')
                return
            if row['terminal']:
                raise ValueError('after terminal')
            self.db.execute('INSERT INTO receipts VALUES(?,?,?,?,?,NULL,NULL)',
                            (rid, seq, sha, d['status'], self.clock()))
            self.event(rid, 'reply_saved', str(seq))
            if d['status'] != 'info':
                self.db.execute("""UPDATE requests SET terminal=?,seq=?,phase='terminal',
                                   reason=NULL WHERE id=?""", (d['status'], seq, rid))

    def check_reply(self, rid, status):
        row = self.get(rid)
        if not row:
            # An explicitly held ID is read-only even for a delayed worker.
            return not self.db.execute('SELECT 1 FROM held WHERE id=?', (rid,)).fetchone()
        if row['terminal']:
            return False
        if row['phase'] == 'refused' and status != 'error':
            return False
        for f in sorted((self.root / 'replies').glob(rid + '.*.reply.json')):
            try:
                self.record(rid, f.read_bytes())
            except ValueError:
                # Duplicate/corrupt ledger: keep the request blocked, alert.
                self.alert(rid, 'ledger_conflict')
                return False
        row = self.get(rid)
        return bool(row and not row['terminal'])

    # ---------- refusal proof / independent patrol ----------
    def observe_run(self, rid, proof):
        if not isinstance(proof, dict):
            raise ValueError('proof')
        now = self.clock()
        with self.db:
            self.db.execute('BEGIN IMMEDIATE')
            row = self.get(rid)
            if not row:
                return False
            if row['terminal']:
                return True
            inv = proof.get('invocation_id')
            worker = proof.get('worker_id')
            run = proof.get('execute_resolve_run_id')
            flags = ('execute_started', 'handoff', 'other_run', 'effects', 'prior_final')
            valid = (
                proof.get('req_id') == rid
                and isinstance(proof.get('digest'), str)
                and row['worker_digest'] is not None
                and proof.get('digest') == row['worker_digest']
                and _id(inv) and _id(worker) and run == 'event-hook:' + inv
                and type(proof.get('matches')) is int and proof.get('matches') == 1
                and proof.get('unique') is True
            )
            if valid:
                for k in flags:
                    if k not in proof or proof.get(k) is not False:
                        valid = False
                        break
            known = row['invocation'], row['run'], row['worker']
            if valid and known != (None, None, None):
                if known != (inv, run, worker):
                    valid = False
            if not valid:
                # Bind only when the proof itself names one concrete run; any
                # ambiguity stays unknown and alerts both sides.
                self.alert(rid, 'ambiguous_run')
                return False
            inv_row = self.db.execute(
                'SELECT id FROM requests WHERE invocation IS NOT NULL AND invocation=? AND id<>?',
                (inv, rid)).fetchone()
            run_row = self.db.execute(
                'SELECT id FROM requests WHERE run IS NOT NULL AND run=? AND id<>?',
                (run, rid)).fetchone()
            if inv_row or run_row:
                self.alert(rid, 'ambiguous_run')
                return False
            if known == (None, None, None):
                self.db.execute('UPDATE requests SET invocation=?,run=?,worker=? WHERE id=?',
                                (inv, run, worker, rid))
            self.event(rid, 'run_observed', run)
            if proof.get('status') != 'failed':
                return True
            refused = (
                proof.get('last_error_stage') == 'event_hook_input_refused'
                and proof.get('terminated') is True
                and row['started'] is None and row['job'] is None and row['seq'] is None
                and row['phase'] == 'wake'
                and row['deadline'] is not None and now <= row['deadline'] + WAKE_BUDGET
            )
            if not refused:
                self.alert(rid, 'failed_outcome_unknown')
                return False
            self.db.execute("UPDATE requests SET phase='refused' WHERE id=?", (rid,))
            self.event(rid, 'refusal_proven', run)
        ok = self.send(rid, 'error',
                       'event_hook_input_refused: input rejected before execution. ' + run,
                       'final')
        if not ok:
            self.alert(rid, 'send_unknown')
        return ok

    def _sync_ledger(self, rid):
        try:
            files = sorted((self.root / 'replies').glob(rid + '.*.reply.json'))
        except OSError:
            return
        for f in files:
            try:
                self.record(rid, f.read_bytes())
            except ValueError:
                row = self.get(rid)
                if row and row['terminal'] and row['seq'] is not None:
                    # A second final / changed file is a real conflict.
                    receipt = self.db.execute('SELECT digest FROM receipts WHERE id=? AND seq=?',
                                              (rid, 0)).fetchone()
                self.alert(rid, 'ledger_conflict')
                return

    def inspect(self, rid):
        row = self.get(rid)
        if not row:
            return
        self._sync_ledger(rid)
        row = self.get(rid)
        now = self.clock()
        if row['terminal']:
            if row['delivered'] is None and row['seq'] is not None:
                r = self.db.execute('SELECT at FROM receipts WHERE id=? AND seq=?',
                                    (rid, row['seq'])).fetchone()
                if r is not None and now - r['at'] > DELIVERY_GRACE:
                    self.alert(rid, 'delivery_unconfirmed')
            return
        if now < (row['received'] or 0) or (row['heartbeat'] is not None
                                             and now < row['heartbeat']):
            self.alert(rid, 'clock_changed')
            return
        deadline = row['deadline']
        if row['phase'] == 'external' and row['job']:
            path = self.path / row['job']
            f = path / 'progress.json'
            try:
                data = json.loads(f.read_bytes()) if f.is_file() else {}
            except (OSError, ValueError):
                data = {}
            if data:
                if (data.get('job'), data.get('req_id'), data.get('digest'),
                        data.get('deadline')) != (row['job'], rid, row['digest'],
                                                  row['deadline']):
                    self.alert(rid, 'job_mismatch')
                    return
            beat = data.get('heartbeat', row['heartbeat'])
            if deadline is None or now >= deadline or not isinstance(beat, (int, float)) \
                    or isinstance(beat, bool) or not 0 <= now - beat <= JOB_STALE:
                try:
                    (path / 'cancel').touch()
                except OSError:
                    pass
                self.alert(rid, 'job_overdue')
                return
            if beat > (row['heartbeat'] or 0):
                with self.db:
                    self.db.execute('UPDATE requests SET heartbeat=? WHERE id=?', (beat, rid))
            if data.get('result') and not row['reason']:
                started = data.get('started')
                if (data['result'] == 'ok' and isinstance(started, (int, float))
                        and not isinstance(started, bool) and beat - started >= 610):
                    if not self.send(rid, 'ok', 'Endurance probe completed: ' + row['job'],
                                     'final'):
                        self.alert(rid, 'send_unknown')
                else:
                    self.alert(rid, 'job_stopped')
            return
        if deadline is not None and now >= deadline:
            self.alert(rid, 'deadline_unknown')
            return
        if row['started'] is not None:
            if row['heartbeat'] is None or now - row['heartbeat'] >= WORKER_STALE:
                self.alert(rid, 'worker_missing')
            return

    def tick(self):
        rows = self.db.execute(
            'SELECT id FROM requests WHERE terminal IS NULL OR delivered IS NULL').fetchall()
        for r in rows:
            rid = r['id']
            try:
                self.inspect(rid)
            except Exception as exc:  # patrol must keep running on bad input
                try:
                    self.alert(rid, 'inspect_' + type(exc).__name__)
                except Exception:
                    pass
        write(self.path / 'heartbeat.json',
              {'at': self.clock(), 'pid': os.getpid(), 'tracked': len(rows)})

    def status(self, rid):
        row = self.get(rid)
        if not row:
            return None
        out = dict(row)
        out['receipts'] = [dict(x) for x in self.db.execute(
            'SELECT seq,status,at,destination,arrived FROM receipts WHERE id=? ORDER BY seq',
            (rid,)).fetchall()]
        out['notices'] = [dict(x) for x in self.db.execute(
            'SELECT reason,at FROM notices WHERE id=? ORDER BY at', (rid,)).fetchall()]
        out['actions'] = {x['kind']: x['state'] for x in self.db.execute(
            'SELECT kind,state FROM actions WHERE id=?', (rid,)).fetchall()}
        return out


def main(args):
    if not args:
        return False
    g = Guard(os.environ['ML_BRIDGE_HOME'])
    cmd = args[0]
    if cmd == 'init':
        if len(args) != 2:
            return False
        g.init(json.loads(Path(args[1]).read_text(encoding='utf-8-sig')))
        return True
    if cmd == 'tick':
        g.tick()
        return True
    if cmd == 'health':
        beat = g.path / 'heartbeat.json'
        try:
            age = g.clock() - json.loads(beat.read_text(encoding='utf-8'))['at']
        except (OSError, ValueError, KeyError, TypeError):
            print('health: no heartbeat')
            return False
        ok = 0 <= age <= 45
        print('health: age_s=%.1f tracked=%d' % (
            age, g.db.execute('SELECT COUNT(*) FROM requests').fetchone()[0]))
        return ok
    if cmd == 'observe':
        if len(args) != 3 or not _id(args[1]):
            return False
        proof = json.loads(Path(args[2]).read_text(encoding='utf-8-sig'))
        return g.observe_run(args[1], proof)
    if len(args) < 2 or not _id(args[1]):
        return False
    rid = args[1]
    if cmd == 'status':
        print(json.dumps(g.status(rid), sort_keys=True, ensure_ascii=True))
        return True
    if cmd == 'proto':
        row = g.get(rid)
        if not row:
            return False
        print(row['proto'] or 1)
        return True
    if cmd == 'tracked':
        return bool(g.get(rid))
    if cmd == 'reserve':
        if len(args) != 3:
            return False
        return g.reserve(rid, Path(args[2]).read_bytes())
    if cmd == 'claim':
        if len(args) != 3:
            return False
        return g.claim(rid, args[2])
    if cmd == 'check-reply':
        if len(args) != 3:
            return False
        return g.check_reply(rid, args[2])
    if cmd == 'record':
        if len(args) != 3:
            return False
        try:
            g.record(rid, Path(args[2]).read_bytes())
        except ValueError as exc:
            print('guard record rejected: %s' % exc, file=sys.stderr)
            return False
        return True
    if cmd == 'cancel':
        row = g.get(rid)
        if row and row['job'] and not row['terminal']:
            try:
                (g.path / row['job'] / 'cancel').touch()
            except OSError:
                pass
            g.alert(rid, 'cancel_requested')
            return True
        return False
    if cmd in ('begin', 'pulse', 'probe'):
        if len(args) != 2:
            return False
        return {'begin': g.begin, 'pulse': g.pulse, 'probe': g.handoff}[cmd](rid)
    return False


if __name__ == '__main__':
    sys.exit(0 if main(sys.argv[1:]) else 1)
