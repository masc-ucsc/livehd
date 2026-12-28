#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Several Pyrope units that each define `pub comb top`. The sim driver keyed
# every DUT by its entity tail, so `imp_p1.top`, `imp_p2.top` and the
# testbench's own `top` collapsed onto ONE map slot: `import("imp_p1.top")` and
# `import("imp_p2.top")` both instantiated the same class, with no warning, and
# a test comparing them compared a module with itself. Each import (and the
# testbench file's own bare `top`) must bind its own class.
set -euo pipefail

LHD="${LHD_BIN:-lhd/lhd}"
case "$LHD" in
  /*) ;;
  *) LHD="$PWD/$LHD" ;;  # the sim runs from the work dir below
esac
W="${TEST_TMPDIR:-/tmp/lhd_sim_import_same_entity_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

cat >"$W/imp_p1.prp" <<'EOF'
pub const stimulus:U4 = 4
pub comb top(x:U4) -> (o:U4) {
  o = x
}
EOF

cat >"$W/imp_p2.prp" <<'EOF'
pub comb top(x:U4) -> (o:U4) {
  o = x ^ 1
}
EOF

cat >"$W/imp_tb.prp" <<'EOF'
import 'imp_p1.top' as imported_r
const r = imported_r
const constants = import("imp_p1")
const imported_t = import("imp_p2.top")
const middle = imported_t
const t = middle

pub comb top(x:U4) -> (o:U4) {
  o = x ^ 2
}

test imp.differ {
  mut ur = r
  mut ut = t
  mut uo = top
  tick 2 {
    ur.x = constants.stimulus
    ut.x = 4
    uo.x = 4
    step
    assert(ur.o == 4, "imp_p1.top is the identity")
    assert(ut.o == constants.stimulus + 1, "imp_p2.top flips bit 0")
    assert(uo.o == 6, "the testbench's own top flips bit 1")
  }
}

test imp.same {
  mut ur = r
  mut ut = t
  tick 2 {
    ur.x = 4
    ut.x = 4
    step
    assert(ur.o == ut.o, "two distinct modules cannot agree here")
  }
}
EOF

rc=0
(cd "$W" && "$LHD" sim imp_p1.prp imp_p2.prp imp_tb.prp --workdir sw --set lhd.incremental=false) >"$W/out.json" 2>&1 || rc=$?
[ "$rc" -ne 0 ] || fail "imp.same compared a module with itself (it must fail); output: $(cat "$W/out.json")"

python3 - "$W/out.json" <<'PY' || fail "per-test verdicts are wrong; output: $(cat "$W/out.json")"
import json, sys
res = None
for line in open(sys.argv[1]):
    line = line.strip()
    if line.startswith('{') and '"tests"' in line:
        res = json.loads(line)
assert res is not None, "no result JSON"
tests = {t["test"]: t for t in res["tests"]}
assert tests["imp.differ"]["status"] == "pass", tests["imp.differ"]
assert tests["imp.same"]["status"] == "fail", tests["imp.same"]
assert tests["imp.same"]["failing_assert"] == "ur.o == ut.o", tests["imp.same"]
PY

# the testbench binds three distinct instances, one per unit (the manifest the setup wrote)
for stem in imp_p1.top imp_p2.top imp_tb.top; do
  grep -q "\"stem\":\"$stem\"" "$W/sw/sim/drv.tb.json" || fail "drv.tb.json never instantiates $stem: $(cat "$W/sw/sim/drv.tb.json" | head -c 600)"
done

echo "PASS: each import of a shared entity name binds its own unit"

# Each wrapper imports its own sibling, even when the two packages use the
# same public names. Use a flat, independent RTL oracle on both generations.
mkdir -p "$W/pkg/a" "$W/pkg/b"
for dir in a b; do
  cat > "$W/pkg/$dir/shell.prp" <<'PRP'
const child = import("leaf.leaf")
pub mod shell(x:U8) -> (y:U8@[0]) { y = child(x=x) }
PRP
done
cat > "$W/pkg/top.prp" <<'PRP'
const left = import("a/shell.shell")
const right = import("b/shell.shell")
pub mod top(x:U8) -> (p:U8@[0], q:U8@[0]) { p = left(x=x); q = right(x=x) }
PRP
echo 'pub comb leaf(x:U8) -> (y:U8) { y = ~x }' > "$W/pkg/b/leaf.prp"
for n in 0 1; do
  echo "pub comb leaf(x:U8) -> (y:U8) { y = (x+$n)#[0..<8] }" > "$W/pkg/a/leaf.prp"
  echo "module top(input [7:0] x, output [7:0] p, q); assign p=x+8'd$n; assign q=~x; endmodule" > "$W/pkg/ref.sv"
  "$LHD" compile "$W/pkg/top.prp" --top top --workdir "$W/pkg/w" --emit-dir "lg:$W/pkg/lg" -q --result-json "$W/pkg/compile$n.json"
  "$LHD" lec --impl "lg:$W/pkg/lg" --ref "$W/pkg/ref.sv" --impl-top top.top --ref-top top --top top \
    --set formal.effort=proof --workdir "$W/pkg/proof$n" > "$W/pkg/proof$n.log"
  grep -q 'PROVEN-full' "$W/pkg/proof$n.log" || fail "incorrect package binding in generation $n"
done
python3 - "$W/pkg/compile1.json" <<'PY'
import json, sys
stats = json.load(open(sys.argv[1]))["incremental"]["compile"]
# Four unchanged source units and both unaffected compiled definitions.
assert stats["misses"] == 1 and stats["hits"] >= 6, stats
PY

# Dot-selector import of a pub comptime config record and cross-file default
# record specialization both resolve without borrowing the caller's scope.
mkdir -p "$W/rec"
cat > "$W/rec/cfg.prp" <<'PRP'
pub comptime const small = (const depth=3, const bias=2)
PRP
cat > "$W/rec/tile.prp" <<'PRP'
comptime const fallback = (const depth=2, const bias=5)
pub mod tile<C=fallback>(x:U8) -> (y:Unsigned(bits=C.depth + 2)@[0]) {
  wrap const sum:U8 = x + C.bias
  y = sum#[0..<(C.depth + 2)]
}
PRP
cat > "$W/rec/top.prp" <<'PRP'
const small = import("cfg.small")
const tile = import("tile.tile")
pub mod top(x:U8) -> (a:U5@[0], b:U4@[0]) {
  a = tile<small>(x=x)
  b = tile(x=x)
}
PRP
"$LHD" compile "$W/rec/top.prp" --top top --workdir "$W/rec/w" -q || fail "imported/default record compile failed"
"$LHD" compile "$W/rec/tile.prp" --top tile --workdir "$W/rec/wt" -q || fail "top default record compile failed"

# A loop outlined from an imported comb uses its defining module's
# helper even when a second import defines a helper of the same name.
mkdir -p "$W/rolled/sub"
cat >"$W/rolled/sub/Math.prp" <<'PRP'
pub comb packed<E, F>(a:U8) -> (y:U8) {
  y = a ^ (E + F)
}
pub comb vector<V>(a:Unsigned(bits=V)) -> (data:Unsigned(bits=V)) {
  data = 0
  for j in 0..<(V/8) {
    const q = packed<E=5, F=10>(a=a#[j*8..+8])
    data#[j*8..+8] = q.y
  }
}
PRP
cat >"$W/rolled/sub/Other.prp" <<'PRP'
comb packed(v:U8) -> (x:U8) {
  x = v ^ 3
}
pub comb outer(v:U8) -> (x:U8) {
  x = packed(v)
}
PRP
cat >"$W/rolled/sub/Inner.prp" <<'PRP'
const other = import("Other")
const vf = import("Math")
pub mod Inner<V=16>(a:U16) -> (y:U16@[]) {
  const r = vf.vector<V=V>(a)
  y = r.data ^ other.outer(v=a#[0..+8]).x
}
PRP
cat >"$W/rolled/Main.prp" <<'PRP'
const inner = import("sub/Inner.Inner")
pub mod Main(a:U16) -> (y:U16@[]) {
  y = inner<V=16>(a).y
}
test Main.both {
  mut d = Main
  d.a = 0x1200
  step
  assert(d.y == 0x1d0c)
}
PRP
for unroll in false true; do
  "$LHD" sim "$W/rolled/Main.prp" --workdir "$W/rolled/$unroll" --set compile.unroll="$unroll" || fail "inline loop helper (unroll=$unroll)"
done
