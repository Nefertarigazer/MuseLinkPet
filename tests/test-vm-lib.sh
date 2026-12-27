#!/usr/bin/env bash
# test-vm-lib.sh - unit checks for vm/lib/muselink-common.sh helpers (pure
# bash, no network). Run with bash on Linux or Git Bash on Windows.
set -u
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T="$(mktemp -d)"; trap 'rm -rf "$T"' EXIT
mkdir -p "$T/.config/muselink"
cat > "$T/.config/muselink/muselink.env" <<'EOF'
PC_HOST=100.64.0.9
PC_USER=winuser
PC_TOOL_DIR='C:\Users\winuser\muselink'
EOF
export MUSELINK_HOME="$T"
# shellcheck disable=SC1091
. "$ROOT/vm/lib/muselink-common.sh" || { echo "FAIL: lib did not load"; exit 1; }
fail=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; else echo "FAIL $1: got [$2] want [$3]"; fail=$((fail+1)); fi; }

check "home"            "$ML_VM_HOME" "$T"
check "fwd path"        "$ML_PC_FWD" "C:/Users/winuser/muselink"
check "bridge dir"      "$PC_BRIDGE_DIR" 'C:\Users\winuser\muselink\muse-bridge'
check "pc path"         "$(ml_pc_path wait-popup.ps1)" 'C:\Users\winuser\muselink\wait-popup.ps1'
check "psq plain"       "$(ml_psq 'abc')" "'abc'"
check "psq quote"       "$(ml_psq "it's")" "'it''s'"
check "psq injection"   "$(ml_psq "x'; calc; '")" "'x''; calc; '''"
ml_valid_id "codex_20261112_101500_ab12cd" && r=ok || r=bad; check "id ok" "$r" ok
ml_valid_id "x'; calc" && r=ok || r=bad;                       check "id quote" "$r" bad
ml_valid_id "../etc" && r=ok || r=bad;                         check "id traversal" "$r" bad
ml_valid_id "a" && r=ok || r=bad;                              check "id too short" "$r" bad
check "safe text"       "$(ml_safe_text 'a$(rm -rf ~) `b` "c"; d|e')" 'a(rm -rf ~) b c de'
# Use a separate shell: an if/|| around the function would suppress errexit.
bash -e -s -- "$ROOT" "$T" >"$T/fix-owner.out" 2>"$T/fix-owner.err" <<'EOF'
. "$1/vm/lib/muselink-common.sh"
regression_dir="$2"
id() { if [ "$1" = "-u" ]; then echo 0; else command id "$@"; fi; }
chown() {
  printf '%s\n' "$@" > "$regression_dir/chown.args"
  echo 'chown: Operation not permitted' >&2
  return 1
}
ml_fix_owner "$regression_dir/owner target" "$regression_dir/second target"
printf 'status=%s\n' "$?"
echo continued
EOF
r=$?
check "fix owner errexit exit" "$r" 0
check "fix owner status and continuation" "$(cat "$T/fix-owner.out")" $'status=0\ncontinued'
check "fix owner chown arguments" "$(cat "$T/chown.args" 2>/dev/null)" \
  "$(printf '%s\n' "--reference=$ML_VM_HOME" "$T/owner target" "$T/second target")"
check "fix owner silent failure" "$(cat "$T/fix-owner.err")" ""
ml_inflight_write "REQ_ID=req_1_2" "SUMMARY=hello world" "MODE=info"
check "inflight get"    "$(ml_inflight_get SUMMARY)" "hello world"
check "inflight mode"   "$(ml_inflight_get MODE)" "info"
check "inflight absent" "$(ml_inflight_get NOPE)" ""
case " ${ML_SSH_OPTS[*]} " in *"StrictHostKeyChecking=yes"*) r=ok ;; *) r=bad ;; esac; check "host key pinned" "$r" ok
case " ${ML_SSH_OPTS[*]} " in *"ControlMaster=auto"*) r=ok ;; *) r=bad ;; esac;     check "mux on" "$r" ok
case " ${ML_SSH_BASE[*]} " in *"ControlMaster"*) r=bad ;; *) r=ok ;; esac;          check "base has no mux" "$r" ok
check "public transport name" "$(ml_transport_name)" "ssh"

# Public tree: generic SSH/scp path works with no private transport binary
# present, and never looks for one.
mkdir -p "$T/bin"
cat > "$T/bin/ssh" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$FAKE_SSH_LOG"
printf '%s\n' "${@: -1}" >> "$FAKE_SSH_LAST_LOG"
exit 0
EOF
cat > "$T/bin/scp" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$FAKE_SCP_LOG"
exit 0
EOF
fake_ll='long''link'
cat > "$T/bin/$fake_ll" <<'EOF'
#!/usr/bin/env bash
printf 'called\n' >> "$FAKE_LL_LOG"
exit 99
EOF
chmod +x "$T/bin/ssh" "$T/bin/scp" "$T/bin/$fake_ll"
: > "$T/ssh.log"; : > "$T/ssh.last"; : > "$T/scp.log"; rm -f "$T/ll.log"
(
  export PATH="$T/bin:$PATH"
  export FAKE_SSH_LOG="$T/ssh.log" FAKE_SSH_LAST_LOG="$T/ssh.last"
  export FAKE_SCP_LOG="$T/scp.log" FAKE_LL_LOG="$T/ll.log"
  ml_transport_prepare >/dev/null 2>&1 || exit 10
  ml_ssh "echo hi" || exit 11
  ml_ps "Get-Date" || exit 12
  ml_scp_to "$T/local.txt" "C:/Users/winuser/muselink/x.txt" || exit 13
  ml_scp_from "C:/Users/winuser/muselink/x.txt" "$T/back.txt" || exit 14
  ml_ps_file wait-popup.ps1 -ReqId req_1 -TimeoutSeconds 25 || exit 15
)
r=$?
check "public transport calls" "$r" 0
grep -q "$PC_USER@$PC_HOST" "$T/ssh.log" && r=ok || r=bad; check "ssh target" "$r" ok
grep -q 'powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand ' "$T/ssh.log" && r=ok || r=bad; check "ps encoded" "$r" ok
dec="$(python - "$T/ssh.last" <<'EOF'
import base64, sys
lines = open(sys.argv[1], encoding='utf-8').read().splitlines()
s = [x for x in lines if 'EncodedCommand' in x][-1]
print(base64.b64decode(s.rsplit(' ', 1)[-1]).decode('utf-16-le'))
EOF
)"
check "ps code roundtrip" "$dec" "Get-Date"
check "ps_file command" "$(tail -n 1 "$T/ssh.last")" 'powershell -NoProfile -ExecutionPolicy Bypass -File "C:\Users\winuser\muselink\wait-popup.ps1" -ReqId req_1 -TimeoutSeconds 25'
case "$(cat "$T/scp.log")" in *"$PC_USER@$PC_HOST:C:/Users/winuser/muselink/x.txt"*) r=ok ;; *) r=bad ;; esac
check "scp uses ssh target" "$r" ok
[ ! -e "$T/ll.log" ] && r=ok || r=bad; check "public path never invokes private transport" "$r" ok
[ "$fail" -eq 0 ] && echo "ALL PASS" || { echo "FAILED $fail"; exit 1; }
