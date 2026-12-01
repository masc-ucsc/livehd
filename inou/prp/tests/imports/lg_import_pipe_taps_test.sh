#!/usr/bin/env bash
# 3f-fluid finish round review: a conditionally called `pipe[N]` takes the
# token valid of its inner stages on the hidden inputs `__valid_v1` ..
# `__valid_v<N-1>`. An instance of such a pipe imported as an lg: black box
# (no callee LNAST) must get them driven from the caller's token chain, as a
# Pyrope callee does: they are not arguments of the call, and left undriven
# they would freeze the pipe's inner stages.
set -u

if   [ -x ./bazel-bin/lhd/lhd ]; then LHD=./bazel-bin/lhd/lhd
elif [ -x ./lhd/lhd ];           then LHD=./lhd/lhd
else echo "FAIL: lhd binary not found"; exit 3; fi

W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/lgtaps.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*"; exit 1; }

# The pipe is called under an `if` in its own compile, so its lg: interface
# carries `__valid` and the taps.
cat > "$W/plib.prp" <<'EOF'
pub pipe[3] pmul::[lg="pmul"](a:U8, b:U8) -> (c:U16) { c = a * b }
pub mod drv(go:Bool, a:U8, b:U8) -> (o:U16@[3]) {
  mut r:U16 = nil
  if go { r = pmul(a, b) }
  o = if r.[valid] { r } else { 0 }
}
EOF
# The importer: an lg: black box has no declared latency, so the result is
# untimed (`@[]`); `cnt` gives the unit the clock the box needs.
cat > "$W/use.prp" <<'EOF'
const pmul = import("lg:plib.pmul")
pub mod use_top(go:Bool, a:U8, b:U8) -> (o:U16@[], k:U8@[0]) {
  reg cnt:U8 = 0
  wrap cnt += 1
  k = cnt
  mut r:U16 = 0
  if go { r = pmul(a=a, b=b) }
  o = r
}
EOF

$LHD compile "$W/plib.prp" --emit-dir "lg:$W/lgdb/" --workdir "$W/w1" -q >"$W/plib.log" 2>&1 ||
  { cat "$W/plib.log"; fail "the pipe library did not compile"; }
$LHD compile "$W/use.prp" "lg:$W/lgdb/" --emit-dir "verilog:$W/out/" --workdir "$W/w2" -q >"$W/use.log" 2>&1 ||
  { cat "$W/use.log"; fail "importing the lg: pipe under a condition did not compile"; }
V="$W/out/use.use_top.v"
grep -q "pmul r" "$V" || fail "use_top does not instantiate the imported pmul: $(cat "$V")"
grep -q "\.__valid(go)" "$V" || fail "the activation is not bound: $(cat "$V")"
grep -q "\.__valid_v1(go_v1)" "$V" || fail "tap __valid_v1 is not driven from the caller's chain: $(cat "$V")"
grep -q "\.__valid_v2(go_v2)" "$V" || fail "tap __valid_v2 is not driven from the caller's chain: $(cat "$V")"
echo "PASS: an lg: pipe's stage valid taps are driven from the caller's chain"
