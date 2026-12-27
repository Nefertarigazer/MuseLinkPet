"""Transport-only queue. Never invoke a worker, execute a request or sign again.

Each receipt is immutable in the ledger and is reconciled against the PC
outbox/archive/quarantine by hash before any transfer. A reply is recorded as
delivered only after the exact bytes are read back from the PC.
"""
from concurrent.futures import ThreadPoolExecutor
import fcntl
import json
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time

from guard import Guard, HERE, digest


def transfer(mode, rid, name, path):
    p = subprocess.Popen(['bash', str(HERE / 'transport.sh'), mode, rid, name, str(path)],
                         stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                         start_new_session=True)
    try:
        result = p.communicate(timeout=22)[0].strip()
    except subprocess.TimeoutExpired:
        os.killpg(p.pid, signal.SIGKILL)
        p.wait()
        return None
    if p.returncode == 0 and result in (b'outbox', b'archive', b'SYNCED', b'quarantine'):
        return result.decode()
    if p.returncode == 3:
        return 'CONFLICT'
    return None


def sync(root, rid, send=transfer):
    g = Guard(root)
    try:
        _sync(g, root, rid, send)
    finally:
        g.close()


def _sync(g, root, rid, send=transfer):
    row = g.get(rid)
    if not row:
        return
    # The observer may receive metadata, never a request body or run error text.
    fd, snap_path = tempfile.mkstemp(dir=str(g.path), prefix='.snap.')
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as f:
            json.dump({k: row[k] for k in (
                'id', 'digest', 'phase', 'job', 'job_kind', 'heartbeat',
                'deadline', 'reason', 'run', 'note', 'retry_root',
                'retry_no', 'blocked_kind')}, f)
            f.flush()
        # Snapshot failure must not block durable receipt reconciliation; the
        # PC observer keeps its own timeout fallback in that case.
        send('snapshot', rid, rid + '.vm', snap_path)
    finally:
        try:
            os.unlink(snap_path)
        except OSError:
            pass
    with (g.root / 'replies' / ('.' + rid + '.seq.lock')).open('a') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            return
        bindir = g.root / 'replies'
        bindir.mkdir(parents=True, exist_ok=True)
        entries = g.db.execute(
            'SELECT * FROM receipts WHERE id=? AND arrived IS NULL ORDER BY seq',
            (rid,)).fetchall()
        for r in entries:
            path = bindir / ('%s.%03d.reply.json' % (rid, r['seq']))
            try:
                if digest(path.read_bytes()) != r['digest']:
                    g.alert(rid, 'ledger_changed')
                    return
            except OSError:
                g.alert(rid, 'ledger_changed')
                return
            proto = row['proto'] or 1
            if proto == 1 and r['status'] == 'info':
                with g.db:
                    g.db.execute('''UPDATE receipts SET destination='skipped',
                                    arrived=? WHERE id=? AND seq=?''',
                                 (time.time(), rid, r['seq']))
                continue
            name = rid + '.reply.json' if proto == 1 else (
                '%s.%03d.reply.json' % (rid, r['seq']))
            dest = send('receipt', rid, name, path)
            if dest == 'CONFLICT':
                g.alert(rid, 'receipt_conflict')
                return
            if dest == 'quarantine':
                g.alert(rid, 'receipt_quarantined')
                return
            if dest not in ('outbox', 'archive'):
                return
            now = time.time()
            with g.db:
                g.db.execute('UPDATE receipts SET destination=?,arrived=? WHERE id=? AND seq=?',
                             (dest, now, rid, r['seq']))
                if r['status'] != 'info':
                    g.db.execute('UPDATE requests SET delivered=?,archived=? WHERE id=?',
                                 (now, now if dest == 'archive' else None, rid))
                g.event(rid, 'arrival_verified', str(r['seq']) + ':' + dest)
            if dest == 'archive':
                break
        # Reconcile a final that reached the PC before delivered was persisted.
        row = g.get(rid)
        if row and row['terminal'] and row['delivered'] is None and row['seq'] is not None:
            r = g.db.execute('SELECT arrived,destination FROM receipts WHERE id=? AND seq=?',
                             (rid, row['seq'])).fetchone()
            if r and r['arrived'] is not None:
                with g.db:
                    g.db.execute('UPDATE requests SET delivered=?,archived=? WHERE id=?',
                                 (r['arrived'],
                                  r['arrived'] if r['destination'] == 'archive' else None, rid))


def sync_pending(root, pool=None, max_ids=64):
    """One non-blocking pass used by the resident bridge service."""
    g = Guard(root)
    ids = [r[0] for r in g.db.execute(
        'SELECT id FROM requests WHERE terminal IS NULL OR delivered IS NULL '
        'ORDER BY received LIMIT ?', (max_ids,)).fetchall()]
    if pool is None:
        for rid in ids:
            try:
                sync(root, rid)
            except Exception:
                g.alert(rid, 'sync_failed')
        return
    futures = {rid: pool.submit(sync, root, rid) for rid in ids}
    for rid, fut in futures.items():
        try:
            fut.result()
        except Exception:
            g.alert(rid, 'sync_failed')


def main():
    root = Path(os.environ['ML_BRIDGE_HOME'])
    pending = {}
    with ThreadPoolExecutor(max_workers=4) as pool:
        while True:
            for rid, future in list(pending.items()):
                if future.done():
                    if future.exception():
                        Guard(root).alert(rid, 'sync_failed')
                    pending.pop(rid)
            g = Guard(root)
            for row in g.db.execute(
                    'SELECT id FROM requests WHERE terminal IS NULL OR delivered IS NULL'):
                rid = row[0]
                if rid not in pending:
                    pending[rid] = pool.submit(sync, root, rid)
            time.sleep(15)


if __name__ == '__main__':
    main()
