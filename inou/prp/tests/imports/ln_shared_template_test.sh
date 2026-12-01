#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Separate (parallel) compilation with ln: inputs, the lhdsuite bench
# compile_pyrope_parallel shape: every unit is compiled on its own against the
# ln: emissions of its import CLOSURE. A unit that specializes an imported
# generic template re-exports that template (and its identity specialization)
# in its own ln: emission, so a later unit sees the same `stg.stg` from
# several ln: inputs. Those copies are byte-identical (same manifest content
# hash) and must load as ONE unit, not fail as `import-ambiguous` (the fpu's
# fp_ex saw stage_p2 from ln:ln_stage_p2, ln:ln_fp_add64, ln:ln_fp_denorm, ...).
# Two DIFFERENT units with the same name stay ambiguous.
set -u

if   [ -x ./bazel-bin/lhd/lhd ]; then LHD=./bazel-bin/lhd/lhd
elif [ -x ./lhd/lhd ];           then LHD=./lhd/lhd
else echo "FAIL: lhd binary not found"; exit 3; fi
LHD=$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")

W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*"; [ -n "${2:-}" ] && tail -c 2000 "$2"; exit 1; }
mkdir -p "$W/src" "$W/alt"
cd "$W" || exit 3

cat >src/flop.prp <<'EOF'
pub mod flop<Size=8>::[timecheck=false](din:U8) -> (q:U8@[]) {
  reg r:U8 = 0
  q = r
  r = din
}
EOF
cat >src/stg.prp <<'EOF'
const flop = import("flop.flop")
pub mod stg<Size=8>::[timecheck=false](din:U8) -> (q:U8@[]) {
  mut f = flop::[name=f](din = din)
  q = f.q
}
EOF
cat >src/unit_a.prp <<'EOF'
const stg = import("stg.stg")
pub mod unit_a::[timecheck=false](a:U8) -> (z:U8@[]) {
  mut s = stg::[name=s](din = a)
  z = s.q
}
EOF
cat >src/unit_b.prp <<'EOF'
const stg = import("stg.stg")
pub mod unit_b::[timecheck=false](b:U8) -> (z:U8@[]) {
  mut s = stg::[name=s](din = b ^ 1)
  z = s.q
}
EOF
cat >src/top.prp <<'EOF'
const unit_a = import("unit_a.unit_a")
const unit_b = import("unit_b.unit_b")
pub mod top::[timecheck=false](a:U8) -> (y:U8@[], z:U8@[]) {
  y = unit_a(a = a).z
  z = unit_b(b = a).z
}
EOF

c() { local out=$1; shift; "$LHD" compile "$@" --emit-dir "ln:$out" --workdir "cw_$out" -q >"u_$out.log" 2>&1; }
c ln_flop   src/flop.prp                                           || fail "flop" u_ln_flop.log
c ln_stg    src/stg.prp    ln:ln_flop                              || fail "stg" u_ln_stg.log
c ln_unit_a src/unit_a.prp ln:ln_flop ln:ln_stg                  || fail "unit_a" u_ln_unit_a.log
c ln_unit_b src/unit_b.prp ln:ln_flop ln:ln_stg                  || fail "unit_b" u_ln_unit_b.log
grep -q 'stg.stg' ln_unit_a/forest.txt || fail "precondition: unit_a's ln: no longer re-exports the stage template (rewrite this test)"
"$LHD" compile src/top.prp ln:ln_flop ln:ln_stg ln:ln_unit_a ln:ln_unit_b \
  --emit-dir lg:lg_top --workdir cw_top -q >u_top.log 2>&1 \
  || fail "top: identical re-exported units from several ln: inputs must load once" u_top.log
grep -q 'ambiguous import' u_top.log && fail "top reported import-ambiguous" u_top.log

# The same name with a different body from two ln: inputs is still ambiguous.
cat >alt/lib.prp <<'EOF'
pub comb lib(a:U8) -> (z:U8) { z = a ^ 2 }
EOF
cat >src/lib.prp <<'EOF'
pub comb lib(a:U8) -> (z:U8) { z = a ^ 1 }
EOF
cat >src/use_lib.prp <<'EOF'
const lib = import("lib.lib")
pub comb use_lib(a:U8) -> (z:U8) { z = lib(a = a).z }
EOF
c ln_lib1 src/lib.prp || fail "lib1" u_ln_lib1.log
c ln_lib2 alt/lib.prp || fail "lib2" u_ln_lib2.log
if c ln_use src/use_lib.prp ln:ln_lib1 ln:ln_lib2; then
  fail "two different 'lib' units from two ln: inputs compiled; expected import-ambiguous" u_ln_use.log
fi
grep -q 'ambiguous import' u_ln_use.log || fail "expected import-ambiguous for two different units" u_ln_use.log
# ...and the same lib twice is one unit.
c ln_use2 src/use_lib.prp ln:ln_lib1 ln:ln_lib1 || fail "the same ln: input twice must load once" u_ln_use2.log
echo PASS
