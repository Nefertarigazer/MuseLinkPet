#!/usr/bin/env bash
# muse-bridge-reply.sh - deliver one reply to the local agent that asked.
#   muse-bridge-reply.sh <req_id> <ok|error|needs-user|info> <text-file> [--interim|--final]
#
# Reply protocol v2 (docs/protocol.en.md section 2): every reply is its
# own numbered message. "info" is interim by default (the ACK, progress);
# ok / error / needs-user are final. The local ledger keeps EVERY reply as
# replies/<req_id>.<seq>.reply.json. On the PC the file is
# outbox\<req_id>.<seq>.reply.json when the request declared
# "reply_protocol": 2, else the v1 name outbox\<req_id>.reply.json (old
# clients only know that name). Shipping: scp to a .tmp name, then an atomic
# rename, so a waiting client only ever sees complete replies.
#
# Identity protocol v3 (implemented 2026-11-12) (docs/protocol.en.md section 3):
# when the request's reply_protocol is 3, build the inner reply exactly as
# below plus "agent_id" (from verdicts/<id>.json), with "reply_protocol": 3,
# then run `muselink-id.sh sign-reply <inner.json> <envelope.json>` and ship
# the ENVELOPE (same v2 file name <req_id>.<seq3>.reply.json). sign-reply
# exit 20 (request not verified) -> ship the unsigned v2 reply as today. Any
# other failure -> do not ship an unsigned reply to a v3 client (its client
# would quarantine it anyway); exit non-zero so the caller retries. The
# ledger keeps the shipped bytes. The seq lock must cover signing too (the
# seq is inside the signature).
#
# Guard mode (new-request fence enabled by $ML_BRIDGE_HOME/guard/enabled):
# replies are checked against the durable request state, the ledger write is
# fsynced atomically under a per-request lock, and the reply is recorded as a
# durable receipt before PC delivery is attempted. A failed delivery keeps the
# receipt pending for the independent sync service and prints REPLY_RECORDED
# (not REPLY_SENT). Without the enabled marker the historical path is intact.
set -euo pipefail
DIR="$(cd "$(dirname "$0")/.." && pwd)"
. "$DIR/lib/muselink-common.sh" || exit 2

REQ_ID="${1:-}"; STATUS="${2:-}"; TEXTFILE="${3:-}"; MODE="${4:-}"
ml_valid_id "$REQ_ID" || { echo "bad req_id: $REQ_ID" >&2; exit 2; }
case "$STATUS" in ok|error|needs-user|info) ;; *) echo "bad status: $STATUS" >&2; exit 2 ;; esac
[ -f "$TEXTFILE" ] || { echo "reply text file not found: $TEXTFILE" >&2; exit 2; }
FINAL=true
[ "$STATUS" = "info" ] && FINAL=false
case "$MODE" in --interim) FINAL=false ;; --final) FINAL=true ;; "") ;; *) echo "bad flag: $MODE" >&2; exit 2 ;; esac
GUARDED=0
[ -f "$ML_BRIDGE_HOME/guard/enabled" ] && GUARDED=1

ARCH="$ML_BRIDGE_HOME/replies"
mkdir -p "$ARCH"
TMPD="$(mktemp -d)"; trap 'rm -rf "$TMPD"' EXIT

PROTO=1
# Where the request lives decides its shape (review 2026-11-12: only the
# worker shape was understood, so replies to rejected v3 requests and to
# enrollments - pending/processed hold {"inner","envelope"}, rejected/ and
# envelopes/ hold the raw envelope - went out as unsigned v1 files that a
# v3 client quarantines):
#   worker request          reply_protocol field
#   {"inner", "envelope"}   inner.reply_protocol
#   raw v3 envelope         "v": 3  -> 3
for d in inbox working processed pending rejected envelopes; do
  f="$ML_BRIDGE_HOME/$d/$REQ_ID.json"
  if [ -f "$f" ]; then
    PROTO="$(python3 -c 'import json,sys
try:
    d = json.load(open(sys.argv[1], encoding="utf-8-sig"))
    if isinstance(d.get("inner"), dict):
        p = d["inner"].get("reply_protocol", 1)
    elif d.get("v") == 3:
        p = 3
    else:
        p = d.get("reply_protocol", 1)
    print(int(p) if isinstance(p, int) and not isinstance(p, bool) else 1)
except Exception:
    print(1)' "$f")"
    break
  fi
done
if [ "$GUARDED" = "1" ]; then
  GP="$(ML_BRIDGE_HOME="$ML_BRIDGE_HOME" python3 "$DIR/bridge/guard.py" proto "$REQ_ID" 2>/dev/null || true)"
  case "$GP" in 1|2|3) PROTO="$GP" ;; esac
fi

# Allocate the next sequence number under a lock. Guard mode uses a
# per-request lock; legacy mode keeps the historical global lock. An id that
# predates guard enablement (no guard row, e.g. baseline/held or an in-flight
# legacy request) passes check-reply and keeps the historical delivery path.
TRACKED=0
if [ "$GUARDED" = "1" ]; then
  if { [ "$STATUS" = info ] && [ "$FINAL" = true ]; } ||
     { [ "$STATUS" != info ] && [ "$FINAL" = false ]; }; then
    echo "inconsistent reply status and final flag" >&2
    exit 2
  fi
  exec 9>"$ARCH/.$REQ_ID.seq.lock"
  flock -w 12 9 || { echo "reply lock busy: $REQ_ID" >&2; exit 4; }
  if ! ML_BRIDGE_HOME="$ML_BRIDGE_HOME" python3 "$DIR/bridge/guard.py" check-reply "$REQ_ID" "$STATUS"; then
    echo "reply rejected by guard: $REQ_ID status=$STATUS" >&2
    flock -u 9
    exit 4
  fi
  if ML_BRIDGE_HOME="$ML_BRIDGE_HOME" python3 "$DIR/bridge/guard.py" tracked "$REQ_ID" >/dev/null 2>&1; then
    TRACKED=1
  fi
else
  exec 9>"$ARCH/.seq.lock"
  flock 9
fi
SEQ=1
for f in "$ARCH/$REQ_ID".[0-9][0-9][0-9].reply.json; do
  [ -e "$f" ] || continue
  n="${f##*/$REQ_ID.}"; n="${n%%.reply.json}"; n=$((10#$n))
  [ "$n" -ge "$SEQ" ] && SEQ=$((n + 1))
done
if [ "$SEQ" -gt 999 ]; then
  echo "reply sequence exhausted: $REQ_ID" >&2
  flock -u 9
  exit 4
fi
SEQ3="$(printf '%03d' "$SEQ")"

REQ_ID="$REQ_ID" STATUS="$STATUS" TEXTFILE="$TEXTFILE" SEQ="$SEQ" FINAL="$FINAL" PROTO="$PROTO" \
VERDICT="$ML_BRIDGE_HOME/verdicts/$REQ_ID.json" \
python3 - "$TMPD/reply.json" <<'PYEOF'
import json, os, sys, datetime
out = sys.argv[1]
text = open(os.environ["TEXTFILE"], encoding="utf-8").read().strip()
proto = int(os.environ.get("PROTO", "1"))
reply = {
    "req_id": os.environ["REQ_ID"],
    "seq": int(os.environ["SEQ"]),
    "final": os.environ["FINAL"] == "true",
    "status": os.environ["STATUS"],
    "replied_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
    "from": "muse",
    "reply_protocol": 3 if proto >= 3 else 2,
    "text": text,
}
if proto >= 3:
    try:
        with open(os.environ["VERDICT"], encoding="utf-8") as f:
            reply["agent_id"] = str(json.load(f).get("agent_id", ""))
    except Exception:
        reply["agent_id"] = ""
with open(out, "w", encoding="utf-8") as f:
    json.dump(reply, f, ensure_ascii=False, indent=2)
PYEOF
SHIP="$TMPD/reply.json"
if [ "$PROTO" -ge 3 ]; then
  if bash "$DIR/muselink-id.sh" sign-reply "$TMPD/reply.json" "$TMPD/envelope.json" >/dev/null 2>&1; then
    SHIP="$TMPD/envelope.json"
  else
    rc=$?
    if [ "$rc" -ne 20 ]; then
      echo "sign-reply failed rc=$rc; not shipping an unsigned reply to a v3 client" >&2
      flock -u 9
      exit 1
    fi
  fi
fi
if [ "$GUARDED" = "1" ] && [ "$TRACKED" = "1" ]; then
  python3 - "$SHIP" "$ARCH/$REQ_ID.$SEQ3.reply.json" <<'PYEOF'
import os, sys
raw = open(sys.argv[1], 'rb').read()
dst = sys.argv[2]
tmp = dst + '.tmp.' + str(os.getpid())
fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
try:
    with os.fdopen(fd, 'wb', closefd=False) as f:
        f.write(raw)
        f.flush()
        os.fsync(fd)
finally:
    os.close(fd)
os.replace(tmp, dst)
if os.name == 'posix':
    parent = os.open(os.path.dirname(dst), os.O_RDONLY)
    try:
        os.fsync(parent)
    finally:
        os.close(parent)
PYEOF
  ml_fix_owner "$ARCH/$REQ_ID.$SEQ3.reply.json"
  # Hold the same per-ID lock through recording and first transfer. The
  # reconciler must not race us for a temporary name or a consumed reply.
  if ! ML_BRIDGE_HOME="$ML_BRIDGE_HOME" python3 "$DIR/bridge/guard.py" record "$REQ_ID" "$ARCH/$REQ_ID.$SEQ3.reply.json"; then
    echo "guard record failed: $REQ_ID" >&2
    exit 4
  fi
else
  cp "$SHIP" "$ARCH/$REQ_ID.$SEQ3.reply.json"
  ml_fix_owner "$ARCH/$REQ_ID.$SEQ3.reply.json"
  flock -u 9
fi

if [ "$PROTO" -ge 2 ]; then NAME="$REQ_ID.$SEQ3.reply.json"; else NAME="$REQ_ID.reply.json"; fi
if [ "$GUARDED" = "1" ] && [ "$TRACKED" = "1" ]; then
  if [ "$PROTO" = 1 ] && [ "$STATUS" = info ]; then
    echo "REPLY_RECORDED req=$REQ_ID seq=$SEQ status=info delivery=ledger_only"
    exit 0
  fi
  OUT="$(timeout 15 bash "$DIR/bridge/transport.sh" receipt "$REQ_ID" "$NAME" "$SHIP" 2>/dev/null | tr -d '\r' || true)"
  case "$OUT" in
    outbox|archive)
      echo "REPLY_SENT req=$REQ_ID seq=$SEQ status=$STATUS final=$FINAL name=$NAME delivery=$OUT" ;;
    *)
      echo "REPLY_RECORDED req=$REQ_ID seq=$SEQ status=$STATUS final=$FINAL name=$NAME delivery=${OUT:-pending}" ;;
  esac
  exit 0
fi
ml_scp_to "$SHIP" "$ML_PC_BRIDGE_FWD/outbox/$NAME.tmp"
ml_ps "Move-Item -LiteralPath $(ml_psq "$PC_BRIDGE_DIR\\outbox\\$NAME.tmp") -Destination $(ml_psq "$PC_BRIDGE_DIR\\outbox\\$NAME") -Force" >/dev/null
echo "REPLY_SENT req=$REQ_ID seq=$SEQ status=$STATUS final=$FINAL name=$NAME"
