#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# An input typed `Unsigned(max=4)` holds 0 to 4: the compiler rejects a source
# that drives more. LEC and formal prove over those values only, name the ports,
# and never refute with another value. This holds for the ports of the design that
# the user names: nothing keeps a register of a child's parent inside its type.

set -u

LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || { echo "FAIL: lhd binary not found (set LHD=/path/to/lhd)"; exit 1; }
W="${TEST_TMPDIR:-/tmp/lhd_lec_declared_range_$$}"
mkdir -p "$W"
fail() { echo "FAIL: $*" >&2; exit 1; }

cat > "$W/add.prp" <<'EOF'
pub comb add(i:Unsigned(max=4), up:U3) -> (m:U3) { m = (i + up)%6 }
EOF
cat > "$W/add.v" <<'EOF'
module add(input [2:0] i, input [2:0] up, output [2:0] m);
  assign m = ({1'b0, i} + {1'b0, up}) % 4'd6;
endmodule
EOF
# Wrong for i == 4, a declared value.
cat > "$W/add_bad.v" <<'EOF'
module add(input [2:0] i, input [2:0] up, output [2:0] m);
  assign m = i == 3'd4 ? 3'd0 : ({1'b0, i} + {1'b0, up}) % 4'd6;
endmodule
EOF
cat > "$W/pick.prp" <<'EOF'
pub mod pick(clock:Clock, i:Unsigned(max=4), d:U8, w:U3, we:Bool) -> (o:U8@[]) {
  reg mem:[5]U8 = nil
  o = mem[i]
  if we { mem[w%5] = d }
}
EOF
cat > "$W/pick.v" <<'EOF'
module pick(input clock, input [2:0] i, input [2:0] w, input we, input [7:0] d, output [7:0] o);
  reg [7:0] mem[0:4];
  assign o = mem[i];
  always @(posedge clock) if (we) mem[w % 3'd5] <= d;
endmodule
EOF

lec() {  # NAME PRP V [args]
  local name=$1 prp=$2 v=$3
  shift 3
  "$LHD" lec --impl "pyrope:$prp" --ref "verilog:$v" --top "$(basename "$prp" .prp)" --workdir "$W/$name" "$@" > "$W/$name.log" 2>&1
}

# ── LEC ──────────────────────────────────────────────────────────────────────
for effort in default proof; do
  args=()  # expanded as ${args[@]+...}: an empty array is unbound for the bash of macOS
  [ $effort = proof ] && args=(--set formal.effort=proof)
  for t in add pick; do
    lec "$t.$effort" "$W/$t.prp" "$W/$t.v" ${args[@]+"${args[@]}"} || fail "$t, effort $effort: $(tail -3 "$W/$t.$effort.log")"
  done
  lec "bad.$effort" "$W/add.prp" "$W/add_bad.v" ${args[@]+"${args[@]}"} && fail "effort $effort missed a difference at i == 4"
  grep -q '"verdict":"refuted' "$W/bad.$effort.log" || fail "effort $effort: no refutation: $(tail -3 "$W/bad.$effort.log")"
done
grep -q 'input(s) hold their declared range: i in \[0,4\]' "$W/add.proof.log" || fail "the verdict does not name the port it assumes a range of: $(tail -3 "$W/add.proof.log")"
grep -q '"verdict":"proven-full"' "$W/add.proof.log" || fail "add is not a full proof: $(tail -3 "$W/add.proof.log")"

# A wider declaration is another claim: no verdict of the narrower one replays.
mkdir -p "$W/edit"
cp "$W/add.prp" "$W/edit/add.prp"
cat > "$W/edit/add.v" <<'EOF'
module add(input [2:0] i, input [2:0] up, output [2:0] m);
  assign m = i > 3'd4 ? 3'd7 : ({1'b0, i} + {1'b0, up}) % 4'd6;
endmodule
EOF
lec edit.w "$W/edit/add.prp" "$W/edit/add.v" --set formal.effort=proof || fail "a value outside the type refuted: $(tail -3 "$W/edit.w.log")"
sed -i.bak 's/Unsigned(max=4)/U3/' "$W/edit/add.prp"
lec edit.w "$W/edit/add.prp" "$W/edit/add.v" --set formal.effort=proof && fail "the verdict for i in [0,4] was reused for i:U3"

# lgcheck drives every pattern of the bits, so what it finds may be such a value:
# not a proof, and not a disagreement of the two engines.
printf '#!/bin/sh\nexit 1\n' > "$W/lgcheck.sh"
chmod +x "$W/lgcheck.sh"
LHD_LGCHECK="$W/lgcheck.sh" lec lgcheck "$W/add.prp" "$W/edit/add.v" --set formal.effort=proof --set formal.solver=lgyosys && fail "lgcheck refuted and LEC passed"
grep -q 'outside its declared range' "$W/lgcheck.log" || fail "the range is not named as a cause: $(tail -3 "$W/lgcheck.log")"
grep -q 'DISAGREE' "$W/lgcheck.log" && fail "an engine disagreement for a value outside the type"

# ── State that powers on outside its declared range ──────────────────────────
cat > "$W/held.prp" <<'EOF'
pub mod held(clock:Clock, up:Bool, k:U2, x:Unsigned(max=4)) -> (m:U3@[], n:U3@[]) {
  reg h:Unsigned(max=4)      = nil
  reg mem:[4]Unsigned(max=4) = nil
  m = (h + 4)%5
  n = (mem[k] + 4)%5
  if up { h = x; mem[k] = x }
}
EOF
cat > "$W/held.v" <<'EOF'
module held(input clock, input up, input [1:0] k, input [2:0] x, output [2:0] m, output [2:0] n);
  reg [2:0] h;
  reg [2:0] mem[0:3];
  assign m = ({1'b0, h} + 4'd4) % 4'd5;
  assign n = ({1'b0, mem[k]} + 4'd4) % 4'd5;
  always @(posedge clock) if (up) begin h <= x; mem[k] <= x; end
endmodule
EOF
# The child is equal only for i <= 4, and its parent drives it from such a memory.
cat > "$W/parent.prp" <<'EOF'
mod child(i:Unsigned(max=4)) -> (m:U3@[]) { m = (i + 4)%5 }
pub mod parent(clock:Clock, up:Bool, x:Unsigned(max=4), k:U2) -> (o:U3@[]) {
  reg mem:[4]Unsigned(max=4) = nil
  o = child(i=mem[k])
  if up { mem[k] = x }
}
EOF
parent_v() {  # the remainder of the child
  cat <<EOF
module child(input [2:0] i, output [2:0] m);
  assign m = $1;
endmodule
module parent(input clock, input up, input [2:0] x, input [1:0] k, output [2:0] o);
  reg [2:0] mem[0:3];
  child c(.i(mem[k]), .m(o));
  always @(posedge clock) if (up) mem[k] <= x;
endmodule
EOF
}
parent_v "({1'b0, i} + 4'd4) % 4'd5" > "$W/parent.v"
parent_v "i > 3'd4 ? 3'd7 : ({1'b0, i} + 4'd4) % 4'd5" > "$W/parent_bad.v"
for t in held parent; do
  lec "$t.proof" "$W/$t.prp" "$W/$t.v" --set formal.effort=proof || fail "$t: $(tail -3 "$W/$t.proof.log")"
  grep -q '"verdict":"proven-full"' "$W/$t.proof.log" || fail "$t is not a full proof: $(tail -3 "$W/$t.proof.log")"
done
lec parent_bad "$W/parent.prp" "$W/parent_bad.v" --set formal.effort=proof && fail "a child proven only within its declared range proved its parent"
grep -q '"verdict":"proven' "$W/parent_bad.log" && fail "a child proven only within its declared range proved its parent"

# ── Formal ───────────────────────────────────────────────────────────────────
cat > "$W/prop.prp" <<'EOF'
const q = import("prp/cursor")
comptime const rob = (const depth=12, const id=1)
pub mod prop(clock:Clock, i:Unsigned(max=4), p:q.Cursor<rob>, n:q.Count<rob>) -> (o:U3@[], ok:Bool@[]) {
  o = (i + n#[0..<3])%6
  const r = q.advance<rob>(p=p, n=n)
  ok = q.distance<rob>(head=p, p=r) == n
  assert(o < 6)
  assert(ok)
}
EOF
"$LHD" formal verify "pyrope:$W/prop.prp" --top prop --workdir "$W/prop" > "$W/prop.log" 2>&1 || fail "formal verify: $(tail -3 "$W/prop.log")"
sed 's/assert(o < 6)/assert(i != 4)/; s/prop/prop_bad/' "$W/prop.prp" > "$W/prop_bad.prp"
"$LHD" formal verify "pyrope:$W/prop_bad.prp" --top prop_bad --workdir "$W/prop_bad" > "$W/prop_bad.log" 2>&1 && fail "an assertion false at i == 4 was proven"
sed 's/assert(o < 6)/assert(i <= 4)/; s/prop/prop_type/' "$W/prop.prp" > "$W/prop_type.prp"
"$LHD" formal verify "pyrope:$W/prop_type.prp" --top prop_type --workdir "$W/prop_type" > "$W/prop_type.log" 2>&1 || fail "the type of an input was refuted: $(tail -3 "$W/prop_type.log")"

echo "PASS: LEC and formal over the declared range of the inputs"
