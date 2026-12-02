#!/usr/bin/env bash
# no_name_gate.sh [DIR]: LiveHD names no downstream simulator repository. LiveHD is upstream of the
# programs built on it; its code, docs, tests and scripts describe its own tools only (a downstream
# repository ports from LiveHD, never the reverse). The names are spelled below in pieces, so this
# file does not match itself. First a control: a file holding one of the names must be caught.
# Then every tracked or untracked, not ignored file of the repository is searched. Prints
# `PASS no_name_gate: ...` and exits 0, or lists each hit and exits 1.
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
R="$(cd "$HERE/../../../.." && pwd)"
D="${1:-$R/generated/no_name_gate}"
mkdir -p "$D"
pats=(-e "arch""sim" -e "arch-""simulator" -e "hdlproof-""arch")
# the control
printf 'a line naming the %s\n' "Arch""Sim" > "$D/control.txt"
grep -q -i "${pats[@]}" "$D/control.txt" || { echo "FAIL no_name_gate: the control file was not caught"; exit 1; }
hits=$(cd "$R" && git grep -n -i --untracked "${pats[@]}" -- . ':!generated' 2>/dev/null)
if [ -n "$hits" ]; then
  echo "$hits"
  echo "FAIL no_name_gate: $(wc -l <<< "$hits") lines name a downstream simulator repository"
  exit 1
fi
echo "PASS no_name_gate: no file names a downstream simulator repository (the control was caught)"
