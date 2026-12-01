#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# 3f-fluid B/FIN: a callee reached from a call under a runtime `if` arm gets
# the activation ABI (`__valid`, and on a `pipe[N]` the stage valid taps
# `__valid_v1` ..), so its interface depends on its CALLERS. Turning an
# unconditional call into a conditional one (or back) in an edited importer must
# re-lower the unchanged, cached callee and its other importers: the warm
# compile emits what a cold compile emits. Before, the warm build kept the
# callee without `__valid` (whole-callee clock gating, a token in flight froze
# when the condition dropped).
set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_compile_cache_activation_$$}/cc_act"
rm -rf "$W"
mkdir -p "$W/src"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

compile() {  # <emit-name> <workdir>
  (cd "$W/src" && "$OLDPWD/$LHD" compile mx.prp other.prp top.prp --emit "verilog:$1" --workdir "../$2" 2>&1)
}

cat > "$W/src/mx.prp" <<'EOF'
pub pipe[3] mx(a:U8) -> (c:U8) { c = a ^ 5 }
EOF

cat > "$W/src/other.prp" <<'EOF'
const mx = import("mx.mx")
pub mod other(a:U8) -> (o:U8@[3]) {
  o = mx(a)
}
EOF

uncond() {
  cat > "$W/src/top.prp" <<'EOF'
const mx    = import("mx.mx")
const other = import("other.other")
pub mod top(go:Bool, a:U8) -> (o:U8@[3], p:U8@[3]) {
  o = mx(a)
  p = other(a)
}
EOF
}
cond() {
  cat > "$W/src/top.prp" <<'EOF'
const mx    = import("mx.mx")
const other = import("other.other")
pub mod top(go:Bool, a:U8) -> (o:U8@[3], p:U8@[3]) {
  mut r:U8 = nil
  if go { r = mx(a) }
  o = if r.[valid] { r } else { 0 }
  p = other(a)
}
EOF
}

# Cold references.
cond
out=$(compile cold_cond.v cold_c) || fail "cold compile of the conditional call failed: $out"
grep -q "__valid_v2" "$W/src/cold_cond.v" || fail "the conditional call must give mx its stage valid taps: $(cat "$W/src/cold_cond.v")"
uncond
out=$(compile cold_uncond.v cold_u) || fail "cold compile of the unconditional call failed: $out"
grep -q "__valid" "$W/src/cold_uncond.v" && fail "no conditional call: mx keeps its exact port list: $(cat "$W/src/cold_uncond.v")"

# Unconditional -> conditional, warm.
uncond
out=$(compile w1.v warm1) || fail "first compile failed: $out"
cond
out=$(compile w2.v warm1) || fail "warm compile after making the call conditional failed: $out"
diff -q "$W/src/w2.v" "$W/src/cold_cond.v" >/dev/null \
  || fail "uncond -> cond: warm differs from cold: $(diff "$W/src/w2.v" "$W/src/cold_cond.v")"

# Conditional -> unconditional, warm.
cond
out=$(compile w3.v warm2) || fail "first compile failed: $out"
uncond
out=$(compile w4.v warm2) || fail "warm compile after making the call unconditional failed: $out"
diff -q "$W/src/w4.v" "$W/src/cold_uncond.v" >/dev/null \
  || fail "cond -> uncond: warm differs from cold: $(diff "$W/src/w4.v" "$W/src/cold_uncond.v")"

echo "PASS: an importer's conditional-call edit re-lowers the cached callee (warm == cold)"
