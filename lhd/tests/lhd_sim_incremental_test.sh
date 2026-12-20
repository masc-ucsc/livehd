#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Incremental compile + `lhd sim`: a default generic specialization (named after its template) survives a partial graph
# restore, and the regenerated simulator executes the edited sibling (checked against an lhd.incremental=false oracle).
# (The generated-C++ rewrite checks this test used to carry went with the C++ driver: `lhd sim` writes no sources now.)

set -u

LHD="${LHD:-lhd/lhd}"
W="${TEST_TMPDIR:-/tmp/lhd_sim_incr_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# ======================== part `identity`: step 8 ==========================
# ---- 8. default generic specialization: partial graph restore + sim regen ----
# The compile-level twin lives in lhd_compile_cache_test.sh (identity block);
# this step adds the `lhd sim` regenerate-and-execute obligation.
# A default generic specialization shares its template's name. A partial
# graph restore must retain both lowered trees, then regenerate and execute
# the root using a freshly changed sibling. This is Minion's one-module edit
# shape, reduced to an observable arithmetic result.
IW="$W/identity"
mkdir -p "$IW/units"
cat > "$IW/units/g.prp" <<'EOF'
pub mod madd<W=8>(a:U8, b:U8) -> (r:U8@[0]) {
  mut result:U8 = 0
  for i in 0..<W { result#[i] = a#[i] ^ b#[i] }
  r = result
}
EOF
cat > "$IW/leaf.prp" <<'EOF'
pub comb bump(a:U8) -> (r:U8) { wrap r = a + 1 }
EOF
cat > "$IW/tb.prp" <<'EOF'
const madd = import("units/g.madd")
const leaf = import("leaf")
pub mod top(x:U8) -> (y:U8@[0]) {
  y = madd(a=leaf.bump(a=x), b=x)
}
test top.identity(expected:U8=3) {
  mut dut = top
  tick 2 {
    dut.x = 1
    step
    assert(dut.y == expected, "default specialization must use the edited sibling")
  }
}
EOF
identity_run() {
  local tag=$1 wd=$2 expected=$3
  shift 3
  "$LHD" sim "$IW/tb.prp" --workdir "$wd" "+expected=$expected" \
    --set lhd.jobs=4 --result-json "$IW/$tag.json" "$@" >"$IW/$tag.log" 2>&1 \
    || { cat "$IW/$tag.log" >&2; fail "default-specialization simulation failed ($tag)"; }
}
identity_run cold "$IW/w" 3
sed 's/a + 1/a + 2/' "$IW/leaf.prp" > "$IW/leaf.new" && mv "$IW/leaf.new" "$IW/leaf.prp"
identity_run edit "$IW/w" 2
python3 - "$IW/edit.json" <<'PY' || fail "default-specialization edit did not exercise partial graph reuse"
import json, sys
cache = json.load(open(sys.argv[1]))['incremental']['compile']
assert cache['hits'] > 0 and cache['misses'] > 0 and cache['refused'] == 0, cache
PY
identity_run oracle "$IW/oracle" 2 --set lhd.incremental=false

echo "PASS (step 8): default specialization uses the edited sibling after partial graph reuse"

# The testbench object's verified content key survives an unchanged setup. A
# damaged object or a testbench-only source change must each force regeneration.
object="$IW/w/sim/drv.tb.o"
touch -t 200001010101 "$object"
identity_run warm "$IW/w" 2 --set sim.dump_bitcode=true --set sim.vcd=true
python3 - "$IW/w/sim" <<'PYBC' || fail "missing or invalid LLVM bitcode"
import pathlib, sys
objects = list(pathlib.Path(sys.argv[1]).glob("*.o"))
assert any(p.name.endswith(".llvm.o") for p in objects)
assert {"drv.tb.o", "drv.tb.trace.o"}.issubset(p.name for p in objects)
for path in objects:
    assert path.with_suffix(".bc").read_bytes()[:4] in (b"BC\xc0\xde", b"\xde\xc0\x17\x0b"), path
PYBC
[ "$object" -ot "$IW/warm.json" ] || fail "unchanged object was republished"
python3 - "$object" <<'PY' || fail "testbench object cache missed"
import os, sys
assert os.stat(sys.argv[1]).st_mtime < 1000000000
PY
cp "$object" "$IW/clean.o"
echo damaged > "$object"
identity_run repair "$IW/w" 2
compgen -G "$IW/w/sim/*.bc" >/dev/null && fail "obsolete bitcode survived setup"
cmp "$object" "$IW/clean.o" || fail "did not restore the correct native object"
sed 's/dut.y == expected/dut.y + 1 == expected/' "$IW/tb.prp" > "$IW/tb.new" && mv "$IW/tb.new" "$IW/tb.prp"
identity_run tbedit "$IW/w" 3
cmp -s "$object" "$IW/clean.o" && fail "testbench-only edit reused stale code"
# A caller-only edit can change a cached callee's hidden validity ports.
# Verify both directions, including another unchanged warm run after retry.
PW="$W/valid_ports"
mkdir -p "$PW"
cat > "$PW/leaf.prp" <<'EOF'
pub mod leaf(go:Bool, x:U8) -> (data:U8@[0], d2:U8@[0]) {
  mut v:U8 = nil
  if go { v = x }
  data = v
  d2 = x
}
EOF
for field in d2 data data d2; do
  cat > "$PW/tb.prp" <<EOF
const leaf = import("leaf.leaf")
pub mod top(go:Bool, x:U8) -> (o:U8@[0]) {
  const e = leaf(go, x)
  o = if go { e.$field } else { 0 }
}
test top.port() {
  mut dut = top
  tick 2 {
    dut.x = 7
    dut.go = true
    step
    assert(dut.o == 7)
  }
}
EOF
  "$LHD" sim "$PW/tb.prp" --workdir "$PW/w" -d graph-restore-retry >>"$PW/runs.log" 2>&1 \
    || { cat "$PW/runs.log" >&2; fail "hidden validity port edit ($field)"; }
done
[ "$(grep -c 'hidden valid ports changed for leaf.leaf' "$PW/runs.log")" = 2 ] \
  || { cat "$PW/runs.log" >&2; fail "expected exactly two validity port rebuilds"; }

# Keep a default binding across an arithmetic edit, then change the binding
# and check that the old clone is absent from the stored design.
GW="$W/binding"
mkdir -p "$GW"
cat > "$GW/leaf.prp" <<'EOF'
pub mod leaf<N=1>(x:U8) -> (data:U8@[0]) {
  wrap data = x + N
}
EOF
for edit in 1 2 3 4; do
  call=leaf
  n=1
  if [ "$edit" = 3 ]; then
    call='leaf<N=2>'
    n=2
  fi
  cat > "$GW/tb.prp" <<EOF
const leaf = import("leaf.leaf")
pub mod top(x:U8) -> (o:U8@[0]) {
  wrap o = $call(x) + $edit
}
test top.port() {
  mut dut = top
  tick 2 {
    dut.x = 7
    step
    assert(dut.o == $((7 + n + edit)))
  }
}
EOF
  "$LHD" sim "$GW/tb.prp" --workdir "$GW/w" --result-json "$GW/$edit.json" >"$GW/$edit.log" 2>&1 \
    || { cat "$GW/$edit.log" >&2; fail "generic binding edit $edit"; }
  python3 - "$GW" "$edit" <<'PY' || fail "wrong generic graph reuse at edit $edit"
import json, pathlib, sys
root, edit = pathlib.Path(sys.argv[1]), sys.argv[2]
if edit == "2":
    cache = json.loads((root / "2.json").read_text())["incremental"]["compile"]
    # One source hit and the reused default graph.
    assert cache["hits"] >= 2 and cache["misses"] == 1, cache
path, = (root / "w/incr").glob("scopes/*/*/lg/graph_inventory.json")
leaves = [g["name"] for g in json.loads(path.read_text())["graphs"] if g["owner"] == "leaf" and g["has_body"]]
assert len(leaves) == 1 and (leaves[0] == "leaf.leaf") == (edit != "3"), leaves
PY
done
exit 0
