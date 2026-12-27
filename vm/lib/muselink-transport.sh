#!/usr/bin/env bash
# muselink-transport.sh - public PC transport adapter: generic SSH/scp.
# Loaded by lib/muselink-common.sh. Business scripts call ml_ssh / ml_scp_to /
# ml_scp_from / ml_ps / ml_ps_file; swapping this file changes the transport
# without touching the shared state machine or the public configuration.

ML_SSH_OPTS=(-i "$SSH_KEY"
  -o "UserKnownHostsFile=$KNOWN_HOSTS" -o "StrictHostKeyChecking=$HOST_KEY_CHECK"
  -o ServerAliveInterval=15 -o ServerAliveCountMax=4 -o TCPKeepAlive=yes
  -o ConnectTimeout=20)
[ -f "$SSH_CONFIG" ] && ML_SSH_OPTS=(-F "$SSH_CONFIG" "${ML_SSH_OPTS[@]}")
if [ "$USE_TUNNEL" = "1" ]; then
  ML_SSH_OPTS+=(-o "ProxyCommand=python3 $ML_VM_DIR/ts-connect.py %h %p")
fi
# ssh keeps the FIRST value it sees for an option, so tools that need their
# own ControlMaster setting (pc-master.sh) start from ML_SSH_BASE.
ML_SSH_BASE=("${ML_SSH_OPTS[@]}")
if [ "$MUX" = "1" ]; then
  ML_SSH_OPTS+=(-o ControlMaster=auto -o "ControlPath=$MUX_SOCK" -o "ControlPersist=$MUX_PERSIST")
fi

# Reported by tests/diagnostics; the public tree only has the SSH adapter.
ml_transport_name() { printf 'ssh'; }

# A persistent SSH master is an optimization: ControlMaster=auto creates it on
# demand, so a missing or failing pc-master.sh never blocks a call.
ml_transport_prepare() {
  if [ "$MUX" = "1" ] && [ -x "$ML_VM_DIR/pc-master.sh" ]; then
    "$ML_VM_DIR/pc-master.sh" ensure >/dev/null 2>&1 || true
  fi
  return 0
}

ml_ssh()      { ssh "${ML_SSH_OPTS[@]}" "$ML_TARGET" "$@"; }
ml_scp_to()   { scp -q "${ML_SSH_OPTS[@]}" "$1" "$ML_TARGET:$2"; }   # $2: C:/forward/slash/path
ml_scp_from() { scp -q "${ML_SSH_OPTS[@]}" "$ML_TARGET:$1" "$2"; }

# Run PowerShell code on the PC without any quoting layer in between: the
# script travels as -EncodedCommand (base64 of UTF-16LE). Values inside the
# script must still be PowerShell literals built with ml_psq.
ml_ps() {
  local b64
  b64="$(printf '%s' "$1" | python3 -c 'import sys,base64; print(base64.b64encode(sys.stdin.read().encode("utf-16-le")).decode())')"
  ml_ssh "powershell -NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand $b64" </dev/null
}

# Run a tool-dir script with plain, pre-validated arguments.
ml_ps_file() {
  local script="$1"; shift
  ml_ssh "powershell -NoProfile -ExecutionPolicy Bypass -File \"$(ml_pc_path "$script")\" $*" </dev/null
}
