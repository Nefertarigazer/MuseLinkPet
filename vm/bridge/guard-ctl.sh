#!/usr/bin/env bash
# guard-ctl.sh - enable/disable/health for the new-request guard fence.
#   guard-ctl.sh status
#   guard-ctl.sh enable <pc_ids.json>   (baseline: PC ids + VM history)
#   guard-ctl.sh disable                (rollback marker; keeps state.db)
#   guard-ctl.sh health
# Enabling is quiescent-migration only: resolve in-flight new requests first.
# Disabling restores the legacy postman/reply/service paths immediately; the
# state DB and audit events are kept for review.
set -euo pipefail
DIR="$(cd "$(dirname "$0")/.." && pwd)"
. "$DIR/lib/muselink-common.sh" || exit 2
G="$ML_BRIDGE_HOME/guard"
cmd="${1:-status}"
guard() { ML_BRIDGE_HOME="$ML_BRIDGE_HOME" python3 "$DIR/bridge/guard.py" "$@"; }
case "$cmd" in
  status)
    if [ -f "$G/enabled" ]; then echo "guard=enabled marker=$G/enabled"; else echo "guard=disabled"; fi
    if [ -f "$G/heartbeat.json" ]; then
      python3 - "$G/heartbeat.json" <<'PY'
import json, sys, time
d = json.load(open(sys.argv[1], encoding='utf-8'))
age = time.time() - float(d.get('at', 0))
print('guard_heartbeat age_s=%.1f pid=%s tracked=%s' % (age, d.get('pid'), d.get('tracked')))
PY
    else
      echo "guard_heartbeat missing"
    fi
    if [ -f "$G/state.db" ]; then
      python3 - "$G/state.db" <<'PY'
import sqlite3, sys
db = sqlite3.connect(sys.argv[1]); db.row_factory = sqlite3.Row
for r in db.execute('SELECT phase, terminal, COUNT(*) n FROM requests GROUP BY phase, terminal ORDER BY phase'):
    print('phase=%s terminal=%s n=%d' % (r['phase'], r['terminal'], r['n']))
for r in db.execute("SELECT id, phase, terminal, reason FROM requests WHERE reason IS NOT NULL OR (terminal IS NULL AND phase<>'routing') ORDER BY received"):
    print('review id=%s phase=%s terminal=%s reason=%s' % (r['id'], r['phase'], r['terminal'], r['reason']))
print('held=%d' % db.execute('SELECT COUNT(*) FROM held').fetchone()[0])
PY
    fi
    ;;
  enable)
    [ $# -eq 2 ] || { echo "usage: guard-ctl.sh enable <pc_ids.json>" >&2; exit 2; }
    [ -f "$G/enabled" ] && { echo "already enabled"; exit 1; }
    guard init "$2"
    echo "guard enabled; baseline includes PC ids and VM history"
    # The first heartbeat is written by the resident service's guard thread on
    # its next 10 s tick. Wait for it instead of reporting a false failure on
    # a just-enabled fence; health still fails if the service is not running it.
    for _ in $(seq 1 15); do
      [ -f "$G/heartbeat.json" ] && break
      sleep 1
    done
    guard health
    ;;
  disable)
    if [ -f "$G/enabled" ]; then
      mv "$G/enabled" "$G/enabled.disabled.$(date +%s)"
      echo "guard disabled (marker kept for audit); legacy paths restored"
    else
      echo "guard already disabled"
    fi
    ;;
  health)
    [ -f "$G/enabled" ] || { echo "guard disabled"; exit 0; }
    guard health
    ;;
  *)
    echo "usage: guard-ctl.sh status|enable <pc_ids.json>|disable|health" >&2
    exit 2
    ;;
esac
