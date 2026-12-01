#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# 3f-fluid VP: with a named top (--top), only the units the top reaches decide
# the hidden `<entry>__valid` ports, so a caller the top never reaches (a dead
# wrapper, or another file) cannot change the top's interface: the emitted
# module is the same with and without it, and has no hidden port.
set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/valid_port_top_$$}/vp_top"
rm -rf "$W"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat > "$W/inner.prp" <<'EOF'
pub mod inner(x:U8) -> (v:Bool@[0], d:U8@[0]) {
  v = x.[valid]
  d = if x.[valid] { x } else { 0 }
}
EOF
cp "$W/inner.prp" "$W/with_dead.prp"
cat >> "$W/with_dead.prp" <<'EOF'
mod dead_wrapper(go:Bool, y:U8) -> (o:Bool@[0]) {
  mut w:U8 = nil
  if go { w = y }
  o = inner(w).v
}
EOF

out=$("$LHD" compile "$W/inner.prp" --top inner --emit "verilog:$W/alone.v" --workdir "$W/w1" 2>&1) || fail "compile alone: $out"
out=$("$LHD" compile "$W/with_dead.prp" --top inner --emit "verilog:$W/dead.v" --workdir "$W/w2" 2>&1) || fail "compile with the dead caller: $out"
extract() {  # the inner module of a Verilog file
  awk '/^module inner\(/{f=1} f{print} /^endmodule/{if (f) exit}' "$1"
}
extract "$W/alone.v" > "$W/alone.inner"
extract "$W/dead.v" > "$W/dead.inner"
[ -s "$W/alone.inner" ] || fail "no inner module emitted: $(cat "$W/alone.v")"
grep -q "__valid" "$W/dead.inner" && fail "the top took a hidden valid port from a dead caller: $(cat "$W/dead.inner")"
diff -q "$W/alone.inner" "$W/dead.inner" >/dev/null || fail "a dead caller changed the top: $(diff "$W/alone.inner" "$W/dead.inner")"

echo "PASS: a dead caller does not change the --top unit's interface"
