#!/usr/bin/env bash
# Reconcile immutable reply bytes against PC locations before transfer.
# Outcomes: outbox | archive | quarantine | MISSING -> written; exit 3 on a
# same-name different-bytes conflict; any other failure is unknown to caller.
set -euo pipefail
dir="$(cd "$(dirname "$0")/.." && pwd)"
. "$dir/lib/muselink-common.sh"
mode=$1 id=$2 name=$3 file=${4:-}
ml_valid_id "$id" || exit 2
root="$(ml_psq "$PC_BRIDGE_DIR")"
if [ "$mode" = snapshot ]; then
  [ "$name" = "$id.vm" ] || exit 2
  ml_scp_to "$file" "$ML_PC_BRIDGE_FWD/observer/$name.tmp"
  ml_ps "\$ErrorActionPreference='Stop'; \$d=Join-Path $root 'observer'; Move-Item -LiteralPath (Join-Path \$d '$name.tmp') -Destination (Join-Path \$d '$name') -Force; 'SYNCED'" >/dev/null
  exit
fi
if [ "$mode" = where ] || [ "$mode" = receipt ]; then
  if [ "$mode" = receipt ]; then
    [[ "$name" =~ ^$id(\.[0-9]{3})?\.reply\.json$ ]] || exit 2
    [ -f "$file" ] || exit 2
    sha="$(sha256sum "$file" | cut -d' ' -f1)"
  else
    [ "$name" = "$id.vm" ] || exit 2
    sha=""
  fi
else
  exit 2
fi
probe="
\$ErrorActionPreference='Stop'; \$root=$root
function Check-Bytes(\$p){
  \$h=[Security.Cryptography.SHA256]::Create()
  try { if([BitConverter]::ToString(\$h.ComputeHash([IO.File]::ReadAllBytes(\$p))).Replace('-','') -ne '$sha'){throw 'receipt conflict'} }
  finally { \$h.Dispose() }
}
foreach(\$d in 'outbox','archive','quarantine'){
  \$dir=Join-Path \$root \$d
  if(!(Test-Path -LiteralPath \$dir)){continue}
  \$p=Join-Path \$dir '$name'
  if(Test-Path -LiteralPath \$p){
    if('$sha'){ Check-Bytes \$p }
    Write-Output \$d; exit 0
  }
}"
if [ "$mode" = where ]; then
  where="$(ml_ps "$probe; 'MISSING'" | tr -d '\r')"
  echo "$where"
  exit 0
fi
where="$(ml_ps "$probe; 'MISSING'" | tr -d '\r')"
case "$where" in
  outbox|archive) echo "$where"; exit ;;
  quarantine) echo "quarantine"; exit ;;
  MISSING) ;;
  *) exit 3 ;;
esac
ml_scp_to "$file" "$ML_PC_BRIDGE_FWD/outbox/$name.guard-tmp"
ml_ps "$probe
\$dst=Join-Path (Join-Path \$root 'outbox') '$name'
Check-Bytes (\$dst+'.guard-tmp')
[IO.File]::Move((\$dst+'.guard-tmp'),\$dst)
Check-Bytes \$dst
'outbox'" | tr -d '\r'
