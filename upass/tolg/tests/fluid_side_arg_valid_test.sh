#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# 3f-fluid cleanup round (item 9): only an argument that binds a DATA port of a
# fluid callee carries a token. A `clear=` (or `clock=`/`reset=`) argument is
# a side signal, so the raw `= nil` register feeding it must stay a plain
# register: before the fix its source joined the valid demand and became an
# empty register with a `k_valid` flop (lhdsuite rocket/pyrope2 carried
# `reset_pin=false` marks to avoid it). The data argument's own demand is kept.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/fluid_side_arg.XXXXXX")
trap 'rm -rf "$W"' EXIT
cat >"$W/side.prp" <<'EOF'
fluid slowinc(req:U8) -> (resp:U9) {
  reg op:U8 = nil
  if op.[valid] {
    resp = op + 1
    op   = nil
  } else {
    op = req
  }
}

pub mod side(have:Bool, d:U8, kill:Bool) -> (v:Bool@[0], busy:Bool@[0]) {
  reg k:Bool = nil              // raw payload register (its valid is never read)
  k = kill
  reg q:U8 = nil                // an empty register: its valid is the request's
  q = d
  fluid mut a:U8 = nil
  if have and q.[valid] { a = q }
  fluid s = slowinc(a, clear=k)
  v    = s.[valid]
  busy = a.[retry]
}
EOF
"$LHD" compile "$W/side.prp" --workdir "$W/w" --emit-dir "verilog:$W/v/" >"$W/log" 2>&1 || { cat "$W/log"; exit 1; }
top=$(ls "$W"/v/*side.side.v)
grep -q 'reg k;' "$top" || { cat "$top"; echo "FAIL: the clear source register k is missing"; exit 1; }
if grep -q 'k_valid' "$top"; then
  cat "$top"; echo "FAIL: a clear= argument joined the valid demand (k_valid)"; exit 1
fi
grep -q 'q_valid' "$top" || { cat "$top"; echo "FAIL: the empty register q lost its valid"; exit 1; }
echo 'PASS: a side-signal argument of a fluid call carries no valid'
