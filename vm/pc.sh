#!/usr/bin/env bash
# pc.sh - the standard PC command/file entry point from the Muse VM to the PC.
# The active transport comes from lib/muselink-transport.sh; business scripts
# and the bridge service/release pipeline all call this entry point.
# Legacy command wrappers in vm/compat/ forward here.
#   pc.sh ssh "<remote command>"          run a remote command
#   pc.sh ps  "<PowerShell code>"         run PowerShell code
#   pc.sh scp-to   <local> <remote path>  remote path with FORWARD slashes
#   pc.sh scp-from <remote path> <local>
# Transport options live in lib/muselink-common.sh and
# lib/muselink-transport.sh.
set -u
. "$(dirname "$0")/lib/muselink-common.sh" || exit 2
case "${1:-}" in
  ssh)      shift; ml_ssh "$@" ;;
  ps)       shift; ml_ps "${1:-}" ;;
  scp-to)   ml_scp_to "$2" "$3" ;;
  scp-from) ml_scp_from "$2" "$3" ;;
  *) echo "usage: pc.sh ssh|ps|scp-to|scp-from ..." >&2; exit 2 ;;
esac
