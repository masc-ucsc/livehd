#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The hidden `<root>__valid` port of a callee exists only where a
# caller demands the valid (a commit or a `.[valid]` read) and a `nil` can
# reach it, so a unit's interface depends on its CALLERS (output ports) and on
# its own body (a maybe-invalid output, an input whose valid it uses). An edit
# that moves either must re-lower the unchanged, cached units on the other side
# of the call and their other importers: the warm compile emits what a cold
# compile emits.
set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_compile_cache_valid_port_$$}/cc_vp"
rm -rf "$W"
mkdir -p "$W/src"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

compile() {  # <emit-name> <workdir>
  (cd "$W/src" && "$OLDPWD/$LHD" compile leaf.prp other.prp top.prp --emit "verilog:$1" --workdir "../$2" 2>&1)
}

# leaf.data may be invalid (a nil not overwritten when go is false); leaf.d2 never is.
cat > "$W/src/leaf.prp" <<'EOF'
pub mod leaf(go:Bool, x:U8) -> (data:U8@[0], d2:U8@[0]) {
  mut v:U8 = nil
  if go { v = x }
  data = v
  d2 = x
}
EOF

# A second importer of leaf, unchanged by every edit below.
cat > "$W/src/other.prp" <<'EOF'
const leaf = import("leaf.leaf")
pub mod other(go:Bool, x:U8) -> (o:U8@[0]) {
  const e = leaf(go, x)
  o = e.d2
}
EOF

# The caller's edit: commit leaf.data (demands its valid) or only leaf.d2.
demand() {
  cat > "$W/src/top.prp" <<'EOF'
const leaf  = import("leaf.leaf")
const other = import("other.other")
pub mod top(go:Bool, x:U8) -> (o:U8@[0], p:U8@[0]) {
  const e = leaf(go, x)
  o = if go { e.data } else { 0 }
  p = other(go, x)
}
EOF
}
nodemand() {
  cat > "$W/src/top.prp" <<'EOF'
const leaf  = import("leaf.leaf")
const other = import("other.other")
pub mod top(go:Bool, x:U8) -> (o:U8@[0], p:U8@[0]) {
  const e = leaf(go, x)
  o = e.d2
  p = other(go, x)
}
EOF
}

# Cold references.
demand
out=$(compile cold_d.v cold_d) || fail "cold compile with the demand failed: $out"
grep -q "data__valid" "$W/src/cold_d.v" || fail "a committed maybe-invalid output takes a hidden valid: $(cat "$W/src/cold_d.v")"
nodemand
out=$(compile cold_n.v cold_n) || fail "cold compile without the demand failed: $out"
grep -q "__valid" "$W/src/cold_n.v" && fail "no demand: leaf keeps its exact port list: $(cat "$W/src/cold_n.v")"

# No demand -> demand, warm (a caller-side edit mints the callee's port).
nodemand
out=$(compile w1.v warm1) || fail "first compile failed: $out"
demand
out=$(compile w2.v warm1) || fail "warm compile after adding the demand failed: $out"
diff -q "$W/src/w2.v" "$W/src/cold_d.v" >/dev/null \
  || fail "nodemand -> demand: warm differs from cold: $(diff "$W/src/w2.v" "$W/src/cold_d.v")"

# Demand -> no demand, warm.
demand
out=$(compile w3.v warm2) || fail "first compile failed: $out"
nodemand
out=$(compile w4.v warm2) || fail "warm compile after dropping the demand failed: $out"
diff -q "$W/src/w4.v" "$W/src/cold_n.v" >/dev/null \
  || fail "demand -> nodemand: warm differs from cold: $(diff "$W/src/w4.v" "$W/src/cold_n.v")"

# A callee-side edit: leaf.data becomes always valid, so the port goes away and
# the unchanged importers must re-bind.
demand
out=$(compile w5.v warm3) || fail "first compile failed: $out"
sed -i.bak -e 's/^  mut v:U8 = nil$/  mut v:U8 = 0/' "$W/src/leaf.prp" && rm -f "$W/src/leaf.prp.bak"
out=$(compile w6.v warm3) || fail "warm compile after the callee edit failed: $out"
out=$(compile cold_v.v cold_v) || fail "cold compile after the callee edit failed: $out"
grep -q "__valid" "$W/src/cold_v.v" && fail "an always-valid output takes no hidden valid: $(cat "$W/src/cold_v.v")"
diff -q "$W/src/w6.v" "$W/src/cold_v.v" >/dev/null \
  || fail "callee edit: warm differs from cold: $(diff "$W/src/w6.v" "$W/src/cold_v.v")"

# A sibling callee: the new demand in leaf flows back through top's argument
# into sib's output, two call edges away from the edited unit (review case:
# sib kept its restored interface without the hidden port).
S="$W/sib"
mkdir -p "$S/src"
cat > "$S/src/sib.prp" <<'EOF'
pub mod sib(go:Bool, x:U8) -> (r:U8@[0]) {
  mut v:U8 = nil
  if go { v = x }
  r = v
}
EOF
cat > "$S/src/top.prp" <<'EOF'
const sib  = import("sib.sib")
const leaf = import("leaf.leaf")
pub mod top(go:Bool, x:U8) -> (c:Bool@[0], d:U8@[0]) {
  const s = sib(go, x)
  const l = leaf(s.r)
  c = l.c
  d = l.d
}
EOF
leaf_valid() {  # <expression for c>
  printf 'pub mod leaf(a:U8) -> (c:Bool@[0], d:U8@[0]) {\n  c = %s\n  d = 3\n}\n' "$1" > "$S/src/leaf.prp"
}
scompile() {  # <emit-name> <workdir>
  (cd "$S/src" && "$OLDPWD/$LHD" compile leaf.prp sib.prp top.prp --emit "verilog:$1" --workdir "../$2" 2>&1)
}
leaf_valid true
out=$(scompile s1.v swarm) || fail "sibling: first compile failed: $out"
leaf_valid 'a.[valid]'
out=$(scompile s2.v swarm) || fail "sibling: warm compile failed: $out"
out=$(scompile scold.v scold) || fail "sibling: cold compile failed: $out"
grep -q "r__valid" "$S/src/scold.v" || fail "sibling: the demanded maybe-invalid output takes a hidden valid: $(cat "$S/src/scold.v")"
diff -q "$S/src/s2.v" "$S/src/scold.v" >/dev/null \
  || fail "sibling: warm differs from cold: $(diff "$S/src/s2.v" "$S/src/scold.v")"

# The fields of a record whose valids are always equal share one hidden port. A
# caller edit that gives one field a valid of its own splits the ports of the
# unchanged callees, and undoing it joins them again.
R="$W/record"
mkdir -p "$R/src"
cat > "$R/src/slot.prp" <<'EOF'
pub type Entry = (a:U8, b:U8, c:U8)
pub mod slot(clock:Clock, reset:Reset, fill:Bool, incoming:Entry) -> (moving:Entry@[], live:Bool@[]) {
  reg e:Entry = nil
  live = e.[valid]
  moving = e
  if fill { e = incoming }
}
EOF
record_top() {  # <a statement between the two slots>
  cat > "$R/src/top.prp" <<EOF
const s = import("slot")
pub mod top(clock:Clock, reset:Reset, go:Bool, x:U8, y:U8, z:U8) -> (o:Bool@[], d:U8@[]) {
  mut n:s.Entry = nil
  if go { n = (a=x, b=y, c=z) }
  const p = s.slot(clock, reset, fill=true, incoming=n)
  mut m:s.Entry = p.moving
  $1
  const q = s.slot(clock, reset, fill=true, incoming=m)
  o = q.live
  const c = q.moving.c
  d = if c.[valid] { c } else { 0 }
}
EOF
}
rcompile() {  # <emit-name> <workdir>
  (cd "$R/src" && "$OLDPWD/$LHD" compile slot.prp top.prp --top top --emit "verilog:$1" --workdir "../$2" 2>&1)
}
valid_inputs() { grep -c 'input .*incoming.*__valid' "$R/src/$1"; }
record_top ''
out=$(rcompile r1.v rwarm) || fail "record: first compile failed: $out"
[ "$(valid_inputs r1.v)" = 1 ] || fail "record: fields with one valid share its port: $(grep __valid "$R/src/r1.v")"
record_top 'if x == 3 { m.b = nil }'
out=$(rcompile r2.v rwarm) || fail "record: warm compile of the split failed: $out"
out=$(rcompile r2c.v rcold2) || fail "record: cold compile of the split failed: $out"
[ "$(valid_inputs r2c.v)" = 2 ] || fail "record: a field with its own valid has its own port: $(grep __valid "$R/src/r2c.v")"
diff -q "$R/src/r2.v" "$R/src/r2c.v" >/dev/null || fail "record split: warm differs from cold: $(diff "$R/src/r2.v" "$R/src/r2c.v")"
record_top ''
out=$(rcompile r3.v rwarm) || fail "record: warm compile of the join failed: $out"
diff -q "$R/src/r3.v" "$R/src/r1.v" >/dev/null || fail "record join: warm differs from cold: $(diff "$R/src/r3.v" "$R/src/r1.v")"

# A design with no nil: an edit that only rewires which input feeds a callee's
# argument cannot move a hidden port, so the unchanged callee stays restored.
N="$W/nonil"
mkdir -p "$N/src"
cat > "$N/src/leaf.prp" <<'EOF'
pub mod leaf(clock:Clock, a:U8, b:U8) -> (o:U8@[1]) {
  reg r:U8:[ordering="old"] = 0
  r = a ^ b
  o = r
}
EOF
nonil_top() {  # <arguments>
  printf 'const leaf = import("leaf.leaf")\npub mod top(clock:Clock, x:U8, y:U8) -> (o:U8@[1]) {\n  const l = leaf(%s)\n  o = l.o\n}\n' "$1" > "$N/src/top.prp"
}
ncompile() {
  (cd "$N/src" && "$OLDPWD/$LHD" compile leaf.prp top.prp --workdir ../nwarm 2>&1)
}
nonil_top 'a=x, b=y'
out=$(ncompile) || fail "no nil: first compile failed: $out"
nonil_top 'a=y, b=x'
out=$(ncompile) || fail "no nil: warm compile failed: $out"
echo "$out" | grep -q 'pass.formal active:top.top ' \
  || fail "no nil: only the edited caller re-lowers: $(echo "$out" | grep -o 'pass.formal active:[^"]*')"

echo "PASS: valid-port edits on either side of a call re-lower the cached units (warm == cold)"
