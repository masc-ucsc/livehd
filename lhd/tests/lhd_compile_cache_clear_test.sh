#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# 3f-fluid D (decision Q2): a `clear` input is minted on a callee only where a
# clear binder reaches it, so the callee's interface depends on its CALLER.
# Adding or removing `clear=` at a call in an edited importer must re-lower the
# unchanged, cached callee: the warm compile emits what a cold compile emits.
# Before the cache tracked it, adding the binder failed with
# `clear-stale-instance`, and removing it kept a stale `clear` port (and a
# constant-specialized `cnt__k…` copy).
set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_compile_cache_clear_$$}/cc_clear"
rm -rf "$W"
mkdir -p "$W/src"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

compile() {  # <emit-name> <workdir>
  (cd "$W/src" && "$OLDPWD/$LHD" compile cnt.prp itop.prp --emit "verilog:$1" --workdir "../$2" 2>&1)
}

cat > "$W/src/cnt.prp" <<'EOF'
pub mod cnt(en:Bool) -> (c:U8@[0]) {
  reg count:U8 = 0
  if en { wrap count += 1 }
  c = count
}
EOF

bind() {
  cat > "$W/src/itop.prp" <<'EOF'
const cnt = import("cnt.cnt")
pub mod itop(en:Bool, flush:Bool) -> (c:U8@[0]) {
  c = cnt(en=en, clear=flush)
}
EOF
}
unbind() {
  cat > "$W/src/itop.prp" <<'EOF'
const cnt = import("cnt.cnt")
pub mod itop(en:Bool, flush:Bool) -> (c:U8@[0]) {
  c = cnt(en=en)
}
EOF
}

# Cold references.
bind
out=$(compile cold_bind.v cold_b) || fail "cold compile with the binder failed: $out"
grep -q "input clear" "$W/src/cold_bind.v" || fail "the binder must mint cnt's clear: $(cat "$W/src/cold_bind.v")"
unbind
out=$(compile cold_unbind.v cold_u) || fail "cold compile without the binder failed: $out"
grep -q "clear" "$W/src/cold_unbind.v" && fail "no binder: cnt keeps its exact port list: $(cat "$W/src/cold_unbind.v")"

# Remove the binder warm.
bind
out=$(compile w1.v warm1) || fail "first compile failed: $out"
unbind
out=$(compile w2.v warm1) || fail "warm compile after removing the binder failed: $out"
diff -q "$W/src/w2.v" "$W/src/cold_unbind.v" >/dev/null \
  || fail "removing the binder: warm differs from cold: $(diff "$W/src/w2.v" "$W/src/cold_unbind.v")"

# Add the binder warm.
unbind
out=$(compile w3.v warm2) || fail "first compile failed: $out"
bind
out=$(compile w4.v warm2) || fail "warm compile after adding the binder failed: $out"
diff -q "$W/src/w4.v" "$W/src/cold_bind.v" >/dev/null \
  || fail "adding the binder: warm differs from cold: $(diff "$W/src/w4.v" "$W/src/cold_bind.v")"

# An edit that keeps the call shape still reuses the cached callee.
cat > "$W/src/itop.prp" <<'EOF'
const cnt = import("cnt.cnt")
// edited: same calls, same binders
pub mod itop(en:Bool, flush:Bool) -> (c:U8@[0]) {
  c = cnt(en=en, clear=flush)
}
EOF
out=$(compile w5.v warm2) || fail "warm compile after a comment edit failed: $out"
diff -q "$W/src/w5.v" "$W/src/cold_bind.v" >/dev/null || fail "a comment edit changed the netlist"
# ... and the cached callee is not re-lowered (a comment edit may re-lower no unit at all).
echo "$out" | grep -o 'pass.formal active:[^"]*' | grep -q 'cnt\.cnt' \
  && fail "a comment edit must reuse the cached callee: $(echo "$out" | grep -o 'pass.formal active:[^"]*')"

echo "PASS: a caller-side clear binder edit re-lowers the cached callee (warm == cold)"
