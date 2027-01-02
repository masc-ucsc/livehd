#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# End-to-end test for `lhd pass semdiff`: the structural diff/match
# marks corresponding nodes of two lg: libraries with a shared `match` attribute,
# and the diff is greppable (`tool grep match=0`) and visualizable
# (`tool diff --match`). Covers: identical/commutative full match, a real
# difference isolated to the differing region (surrounding logic matched), the
# matching_names flop anchor, id_granularity=region, and the grep -v invert.
# The per-algorithm matching invariants are also covered by the gtests in
# pass/semdiff; this exercises the lhd plumbing end to end.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_semdiff_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# compile <src> <lgdir>
compile() {
  "$LHD" compile "$1" --emit-dir lg:"$2" -q --workdir "$W/wc" >/dev/null 2>&1 || fail "compile $1"
}

# match0_count <lgdir> : number of nodes with match=0 (the unmatched / diff set)
match0_count() {
  "$LHD" tool grep match=0 lg:"$1" --target node --diag-fmt jsonl 2>/dev/null | grep -c '"t":"node"'
}
matched_count() {  # nodes with a nonzero match id (the matched set)
  "$LHD" tool grep -v match=0 lg:"$1" --target node --diag-fmt jsonl 2>/dev/null | grep -c '"t":"node"'
}

# ---------------------------------------------------------------------------
# 1. Identical / commutative: a+b+c vs b+a+c must match fully.
# ---------------------------------------------------------------------------
cat > "$W/g1.prp" <<'EOF'
mod m(a:U8, b:U8, c:U8) -> (y:U9@[0]) {
  wrap y = a + b + c
}
EOF
cat > "$W/o1.prp" <<'EOF'
mod m(a:U8, b:U8, c:U8) -> (y:U9@[0]) {
  wrap y = b + a + c
}
EOF
compile "$W/g1.prp" "$W/g1"
compile "$W/o1.prp" "$W/o1"
cp -R "$W/g1" "$W/g1_clean"
cp -R "$W/o1" "$W/o1_clean"
"$LHD" pass semdiff --ref lg:"$W/g1" --impl lg:"$W/o1" -q --workdir "$W/w1" >/dev/null 2>&1 || fail "semdiff #1"
[ "$(match0_count "$W/g1")" -eq 0 ] || fail "#1 ref has unmatched nodes (expected full commutative match)"
[ "$(match0_count "$W/o1")" -eq 0 ] || fail "#1 impl has unmatched nodes (expected full commutative match)"
[ "$(matched_count "$W/g1")" -gt 0 ] || fail "#1 ref matched nothing"
"$LHD" tool diff lg:"$W/g1" lg:"$W/o1" --match 2>/dev/null | grep -q "similarity 1.000" || fail "#1 diff --match not 1.000"
echo "PASS: identical/commutative -> full match, similarity 1.000"

# ---------------------------------------------------------------------------
# 2. Real difference: (a&b)+(c*3) vs (a|b)+(c*3). The &/| node and the
#    dependent sum diverge; the real shared multiply is still matched. This
#    deliberately does not rely on a redundant unsigned Get_mask wrapper being
#    present in the IR.
# ---------------------------------------------------------------------------
cat > "$W/g2.prp" <<'EOF'
mod m(a:U8, b:U8, c:U8) -> (y:U10@[0]) {
  const t = a & b
  const u = c * 3
  y = t + u
}
EOF
cat > "$W/o2.prp" <<'EOF'
mod m(a:U8, b:U8, c:U8) -> (y:U10@[0]) {
  const t = a | b
  const u = c * 3
  y = t + u
}
EOF
compile "$W/g2.prp" "$W/g2"
compile "$W/o2.prp" "$W/o2"
"$LHD" pass semdiff --ref lg:"$W/g2" --impl lg:"$W/o2" -q --workdir "$W/w2" >/dev/null 2>&1 || fail "semdiff #2"
U=$(match0_count "$W/g2")
M=$(matched_count "$W/g2")
[ "$U" -gt 0 ] || fail "#2 expected the and/sum to be unmatched"
[ "$(match0_count "$W/o2")" -gt 0 ] || fail "#2 expected the or/sum to be unmatched"
[ "$M" -gt 0 ] || fail "#2 expected the shared logic to still match"
"$LHD" tool grep match=0 lg:"$W/g2" --target node 2>/dev/null | grep -q '"kind":"and"' || fail "#2 the and node should be the gap"
DIFF=$("$LHD" tool diff lg:"$W/g2" lg:"$W/o2" --match 2>/dev/null)
grep -q '^  + ' <<<"$DIFF" || fail "#2 diff --match shows no impl-only (+) line"
grep -q '^  - ' <<<"$DIFF" || fail "#2 diff --match shows no ref-only (-) line"
echo "PASS: real difference -> isolated gap, surrounding logic matched, diff --match shows -/+"

# ---------------------------------------------------------------------------
# 3. matching_names: same flop name `r`, differing D-side logic. off -> the
#    flop is a gap; on -> the flop anchors by name and matches (more matched).
# ---------------------------------------------------------------------------
cat > "$W/g3.prp" <<'EOF'
mod m(a:U8, b:U8) -> (q:U8@[1]) {
  reg r:U8 = 0
  q = r
  r = a & b
}
EOF
cat > "$W/o3.prp" <<'EOF'
mod m(a:U8, b:U8) -> (q:U8@[1]) {
  reg r:U8 = 0
  q = r
  r = a | b
}
EOF
compile "$W/g3.prp" "$W/g3off"
compile "$W/o3.prp" "$W/o3off"
cp -r "$W/g3off" "$W/g3on"
cp -r "$W/o3off" "$W/o3on"
"$LHD" pass semdiff --ref lg:"$W/g3off" --impl lg:"$W/o3off" -q --workdir "$W/w3a" >/dev/null 2>&1 || fail "semdiff #3 off"
"$LHD" pass semdiff --ref lg:"$W/g3on" --impl lg:"$W/o3on" --set semdiff.matching_names=true -q --workdir "$W/w3b" >/dev/null 2>&1 || fail "semdiff #3 on"
OFF=$(matched_count "$W/g3off")
ON=$(matched_count "$W/g3on")
[ "$ON" -gt "$OFF" ] || fail "#3 matching_names=true ($ON) should match more than off ($OFF) (the named flop)"
echo "PASS: matching_names anchors the renamed-region flop ($OFF -> $ON matched)"

# ---------------------------------------------------------------------------
# 4. id_granularity=region unions the connected matched nodes of #1 into ONE id.
# ---------------------------------------------------------------------------
cp -R "$W/g1_clean" "$W/g4"
cp -R "$W/o1_clean" "$W/o4"
"$LHD" pass semdiff --ref lg:"$W/g4" --impl lg:"$W/o4" --set semdiff.id_granularity=region -q --workdir "$W/w4" >/dev/null 2>&1 || fail "semdiff #4"
REGIONS=$("$LHD" tool grep -v match=0 lg:"$W/g4" --target node --attr match --diag-fmt jsonl 2>/dev/null | grep -o '"match":[0-9]*' | sort -u | wc -l | tr -d ' ')
[ "$REGIONS" -eq 1 ] || fail "#4 region granularity should union the connected cone into 1 id, got $REGIONS"
echo "PASS: id_granularity=region unions the matched cone into one id"

# ---------------------------------------------------------------------------
# 5. The grep -v invert: match=0 and -v match=0 partition the node set.
# ---------------------------------------------------------------------------
TOTAL=$("$LHD" tool cat lg:"$W/g2" --target node --diag-fmt jsonl 2>/dev/null | grep -c '"t":"node"')
[ "$((U + M))" -eq "$TOTAL" ] || fail "#5 grep -v did not partition the node set ($U + $M != $TOTAL)"
echo "PASS: grep -v match=0 inverts cleanly (partitions the node set)"

# ---------------------------------------------------------------------------
# 5b. hier=0 single-pair arm: same #1 fixtures, explicit top-pair compare must
#     still stamp+save the match attrs (save defaults on for non-stats runs).
# ---------------------------------------------------------------------------
cp -R "$W/g1_clean" "$W/g5b"
cp -R "$W/o1_clean" "$W/o5b"
"$LHD" pass semdiff --ref lg:"$W/g5b" --impl lg:"$W/o5b" --set semdiff.hier=0 -q --workdir "$W/w5b" >/dev/null 2>&1 || fail "semdiff #5b (hier=0)"
[ "$(match0_count "$W/g5b")" -eq 0 ] || fail "#5b hier=0 ref has unmatched nodes"
[ "$(matched_count "$W/g5b")" -gt 0 ] || fail "#5b hier=0 matched nothing (match attrs not saved?)"
echo "PASS: hier=0 single top-pair compare still stamps and saves match attrs"

# ---------------------------------------------------------------------------
# 5c. renamed tops under the hier default: --ref-top/--impl-top seeds the top
#     pair (name pairing alone can never find it), and a sweep that pairs
#     NOTHING is a hard error, not a silent pass.
# ---------------------------------------------------------------------------
cat > "$W/ma.prp" <<'EOF'
mod ma(a:U8, b:U8) -> (y:U9@[0]) {
  y = a + b
}
EOF
cat > "$W/mb.prp" <<'EOF'
mod mb(a:U8, b:U8) -> (y:U9@[0]) {
  y = a + b
}
EOF
compile "$W/ma.prp" "$W/ma"
compile "$W/mb.prp" "$W/mb"
cp -R "$W/ma" "$W/ma2"
cp -R "$W/mb" "$W/mb2"
"$LHD" pass semdiff --ref lg:"$W/ma" --impl lg:"$W/mb" --ref-top ma --impl-top mb -q --workdir "$W/w5c" >/dev/null 2>&1 || fail "semdiff #5c renamed-top pair"
[ "$(match0_count "$W/ma")" -eq 0 ] || fail "#5c renamed-top pair left unmatched nodes"
[ "$(matched_count "$W/ma")" -gt 0 ] || fail "#5c renamed-top pair matched nothing"
if "$LHD" pass semdiff --ref lg:"$W/ma2" --impl lg:"$W/mb2" -q --workdir "$W/w5c2" >/dev/null 2>&1; then
  fail "#5c 0-pair sweep passed; expected hard error"
fi
echo "PASS: renamed tops pair via --ref-top/--impl-top; 0-pair sweep is a hard error"

# ---------------------------------------------------------------------------
# 5d. --stats reports the hierarchy lec compares: cgen realizes a memory as a
#     `cgen_memory_*` wrapper instance the source never had, and lec[hier]
#     dissolves it before pairing, so --stats must too (inline_absent) -- else
#     the memory reads `memories ref 0/1` while lec pairs it memory-to-memory.
#     The splice edits the loaded libraries, so a saving run refuses it.
# ---------------------------------------------------------------------------
cat > "$W/m5d.prp" <<'EOF'
pub mod m5d(clk:Clock, we:Bool, wa:U2, wd:U4, ra:U2) -> (q:U4@[0]) {
  reg ma:[4]U4 = nil
  q = ma[ra]
  if we {
    ma[wa] = wd
  }
}
EOF
"$LHD" compile "$W/m5d.prp" --emit verilog:"$W/m5d_cgen.v" -q --workdir "$W/wc5d" >/dev/null 2>&1 || fail "compile #5d to verilog"
grep -q '__lhdmem_h' "$W/m5d_cgen.v" || fail "#5d cgen no longer wraps the memory (rework this case)"
compile "$W/m5d.prp" "$W/g5d"
compile "$W/m5d_cgen.v" "$W/o5d"
out5d=$("$LHD" pass semdiff --stats --ref lg:"$W/g5d" --impl lg:"$W/o5d" --workdir "$W/w5d" 2>/dev/null)
echo "$out5d" | grep -q 'memories  ref 1/1 paired' || { echo "$out5d"; fail "#5d the memory behind the cgen wrapper is not paired"; }
out5d=$("$LHD" pass semdiff --stats --set pass.semdiff.inline_absent=0 --ref lg:"$W/g5d" --impl lg:"$W/o5d" --workdir "$W/w5d2" 2>/dev/null)
echo "$out5d" | grep -q 'memories  ref 0/1 paired' || { echo "$out5d"; fail "#5d inline_absent=0 no longer keeps the wrapper boundary"; }
if "$LHD" pass semdiff --stats --set pass.semdiff.save=1 --ref lg:"$W/g5d" --impl lg:"$W/o5d" -q --workdir "$W/w5d3" >/dev/null 2>&1; then
  fail "#5d a saving run accepted the in-memory splice"
fi
# A top the sweep cannot resolve is refused before any splice (no "inlined" line).
if out5d=$("$LHD" pass semdiff --stats --ref lg:"$W/g5d" --impl lg:"$W/o5d" --top no_such_top --workdir "$W/w5d4" 2>&1); then
  fail "#5d an unknown --top was accepted"
fi
echo "$out5d" | grep -q "ref top 'no_such_top' not found" || { echo "$out5d"; fail "#5d an unknown --top lost its error"; }
if echo "$out5d" | grep -q 'semdiff: inlined'; then
  echo "$out5d"
  fail "#5d an unknown --top still dissolved hierarchy before failing"
fi
# The same totals are in the result JSON, with or without the printed report.
"$LHD" pass semdiff --stats -q --ref lg:"$W/g5d" --impl lg:"$W/o5d" --workdir "$W/w5d5" --result-json "$W/r5d.json" >/dev/null 2>&1
python3 - "$W/r5d.json" <<'PY'
import json, sys
q = json.load(open(sys.argv[1]))["qor"]
assert q["kind"] == "semdiff", q
for side in ("ref", "impl"):
    assert q["memories"][side] == {"matched": 1, "total": 1}, q
    assert q["unpaired"][side]["other"] == 0, q
PY
echo "PASS: --stats dissolves a cgen memory wrapper and pairs the memory; a saving run or an unknown top refuses the splice"

# ---------------------------------------------------------------------------
# 5e. One side has two variants of a module where the other has one (the unused
#     TAG here; a constant one front end folds and the other does not in real
#     designs). The variant without a partner is dissolved into its caller, so
#     the instance the other side has at that path must be too: its register is
#     compared in the caller, not reported as missing.
# ---------------------------------------------------------------------------
cat > "$W/v5e.v" <<'EOF'
module leaf #(parameter TAG=0) (input clk, input d, output reg q); always @(posedge clk) q <= d; endmodule
module wrap #(parameter TAG=0) (input clk, input d, output q); leaf #(.TAG(TAG)) l(.clk(clk), .d(d), .q(q)); endmodule
module mida(input clk, input d, output q); wrap #(.TAG(0)) u(.clk(clk), .d(d), .q(q)); endmodule
module midb(input clk, input d, output q); wrap #(.TAG(`TAG_B)) u(.clk(clk), .d(~d), .q(q)); endmodule
module v5e(input clk, input [1:0] d, output [1:0] q);
  mida a(.clk(clk), .d(d[0]), .q(q[0]));
  midb b(.clk(clk), .d(d[1]), .q(q[1]));
endmodule
EOF
(echo '`define TAG_B 0'; cat "$W/v5e.v") > "$W/one5e.v"
(echo '`define TAG_B 1'; cat "$W/v5e.v") > "$W/two5e.v"
# A design whose second register is really gone must still be reported.
sed 's/leaf #(.TAG(TAG)) l(.clk(clk), .d(d), .q(q));/generate if (TAG) assign q = d; else leaf l(.clk(clk), .d(d), .q(q)); endgenerate/' "$W/two5e.v" > "$W/gone5e.v"
for s in one two gone; do compile "$W/${s}5e.v" "$W/${s}5e"; done
stats5e() { # ref impl
  "$LHD" pass semdiff --stats -q --ref lg:"$W/$1" --impl lg:"$W/$2" --top v5e --workdir "$W/w5e" --result-json "$W/r5e.json" >/dev/null 2>&1 || return 1
  python3 -c 'import json,sys
q = json.load(open(sys.argv[1]))["qor"]
r, u = q["registers"], q["unpaired"]
print(*("{}/{}:{}".format(r[s]["matched"], r[s]["total"], u[s]["other"]) for s in ("ref", "impl")))' "$W/r5e.json"
}
for pair in "one5e two5e" "two5e one5e"; do
  got=$(stats5e $pair)
  [ "$got" = "2/2:0 2/2:0" ] || fail "#5e $pair: registers $got, expected 2/2:0 2/2:0"
done
got=$(stats5e two5e gone5e)
[ "$got" != "2/2:0 2/2:0" ] && [ "${got##*:}" = 0 ] || fail "#5e the missing register is not reported: $got"
echo "PASS: a module variant only one side has is compared in its caller on both sides"

# ---------------------------------------------------------------------------
# A missing stage changes one next-state input. Keeping the first stage
# visible on another output lets semdiff pair both flops in either version.
cat > "$W/pipe.v" <<'EOF'
module pipe(input clock, input d, output reg first, output reg last);
  always @(posedge clock) begin
    first <= d;
    last <= first;
  end
endmodule
EOF
sed 's/last <= first/last <= d/' "$W/pipe.v" > "$W/bypass.v"
compile "$W/pipe.v" "$W/pipe"
compile "$W/bypass.v" "$W/bypass"
for mode in changes all; do
  "$LHD" pass semdiff --ref lg:"$W/pipe" --impl lg:"$W/bypass" --top pipe \
    --set pass.semdiff.input_usage="$mode" --set pass.semdiff.hier="$([ "$mode" = all ] && echo 0 || echo 1)" \
    --result-json "$W/report.json" --workdir "$W/wpipe" -q || fail "input_usage=$mode"
  python3 - "$W/report.json" "$mode" <<'PYTHON' || fail "wrong input usage report"
import json, sys
report = json.load(open(sys.argv[1]))["qor"]["input_usage"]
assert (report["compared"], report["changed"]) == (4, 1), report
rows = {r["ref"]: r for r in report["cones"]}
assert rows["state:last"]["ref_only"] == ["state:first"], rows
assert rows["state:last"]["impl_only"] == ["in:d"], rows
if sys.argv[2] == "all":
    assert len(rows) == 4
    assert rows["out:last"]["shared"] == [{"ref": "state:last", "impl": "state:last"}]
else:
    assert len(rows) == 1 and "shared" not in rows["state:last"]
PYTHON
done
echo "PASS: input usage identifies a bypass in both hierarchy modes"

# ---------------------------------------------------------------------------
# 6. usage guards: non-lg sides and same dir are rejected.
# ---------------------------------------------------------------------------
"$LHD" pass semdiff --ref "$W/g1.prp" --impl "$W/o1.prp" -q --workdir "$W/w6" >/dev/null 2>&1 && fail "#6 expected non-lg sides to be rejected"
"$LHD" pass semdiff --ref lg:"$W/g1" --impl lg:"$W/g1" -q --workdir "$W/w6b" >/dev/null 2>&1 && fail "#6 expected same lg: dir to be rejected"
echo "PASS: usage guards (non-lg sides, identical dirs) reject"

echo "PASS: all lhd pass semdiff scenarios passed"
