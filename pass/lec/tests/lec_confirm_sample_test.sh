#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# formal.lec.confirm_sample=true: when a block is refuted, the driver samples the
# requested top from reset before it re-proves a parent with the block inlined.
# A mismatch is the answer (REFUTED-cex with a trace of the top). Silence is no
# answer: every case the solver used to decide keeps its verdict.

set -u
LHD="${LHD:-./bazel-bin/lhd/lhd}"
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
if [ ! -x "$LHD" ]; then echo "FAIL: could not find the lhd binary in $(pwd)"; exit 1; fi
W="${TEST_TMPDIR:-/tmp/lec_confirm_sample}"
mkdir -p "$W"
fail=0
bad() { echo "FAIL: $1"; [ -z "${2:-}" ] || grep -a "lec\[hier\]\|^lec:\|counterexample" "$W/$2.log" | cut -c1-600; fail=1; }

# pair NAME CHILD_REF CHILD_IMPL: `body` (stdin) is the rest of the design, the same on both sides.
pair() {
  local body; body=$(cat)
  { echo "$2"; echo "$body"; } > "$W/$1_ref.v"
  { echo "$3"; echo "$body"; } > "$W/$1_impl.v"
}
# lec RUN NAME RC [options]
lec() {
  local run=$1 name=$2 want=$3; shift 3
  "$LHD" lec --set formal.effort=proof --set formal.lec.confirm_sample="${SAMPLE:-true}" --ref "$W/${name}_ref.v" --impl "$W/${name}_impl.v" --top top --workdir "$W/$run" \
    --result-json "$W/$run.json" "$@" > "$W/$run.log" 2>&1
  local rc=$?
  [ "$rc" -eq "$want" ] || bad "$run: rc=$rc (want $want)" "$run"
}
has() { grep -qa -- "$2" "$W/$1.log" || bad "$1: no '$2'" "$1"; }
hasnt() { ! grep -qa -- "$2" "$W/$1.log" || bad "$1: unexpected '$2'" "$1"; }

XOR='module child(input a, input b, output y); assign y = a ^ b; endmodule'
OR='module child(input a, input b, output y); assign y = a | b; endmodule'
counter() {  # counter WRAP: the child sees b=1 only while s==3
  cat <<EOF
module mid(input clk, input rst, input a, output y, output [1:0] z);
  reg [1:0] s;
  always @(posedge clk) if (rst) s <= 2'd0; else s <= $1;
  child u(.a(a), .b(s == 2'd3), .y(y));
  assign z = s;
endmodule
module top(input clk, input rst, input a, output y, output [1:0] z);
  mid m(.clk(clk), .rst(rst), .a(a), .y(y), .z(z));
endmodule
EOF
}

# 1) The difference reaches an output of the top three cycles after reset: a
# trace of the TOP, not a block refutation, and its testbench shows it.
counter "s + 2'd1" | pair reach "$XOR" "$OR"
lec reach reach 10
has reach "'top' sampled from reset: a counterexample of the top"
has reach "^lec: 'top' REFUTED-cex (not equivalent; counterexample found by sampling the top from reset"
has reach "first divergence at checked step"
hasnt reach "BLOCK REFUTATION"
python3 - "$W/reach.json" "$W/reach" <<'PY' || bad "reach: no replayable trace of the top" reach
import json, sys
assert json.load(open(sys.argv[1]))["lec"]["verdict"] == "refuted-cex"
names, value, parted, t = {}, {}, None, 0
def outputs_part():
    return any(value.get(i) != value.get(j) for n, i in names.items() if n.startswith("impl_")
               for j in [names["ref_" + n[5:]]])
for line in open(sys.argv[2] + "/simfail_top.vcd"):  # written by the replay simulation
    p = line.split()
    if line.startswith("$var"):
        names.setdefault(p[4].split("[")[0], p[3])
    elif line.startswith("#"):
        if parted is None and outputs_part():
            parted = t
        t = int(p[0][1:])
    elif line[0] in "01xz":
        value[p[0][1:]] = p[0][0]
    elif line[0] == "b":
        value[p[1]] = p[0]
want = json.load(open(sys.argv[2] + "/simfail_top.json"))["diverge_cycle"]
assert parted is not None and parted // 10 + 1 == want, (parted, want)
PY

# 2) The same trace whatever the scheduling: the draws are seeded per symbol
# name, so neither lhd.jobs nor a second run changes them.
lec reach1 reach 10 --set lhd.jobs=1
for r in reach reach1; do grep -a "counterexample: " "$W/$r.log" > "$W/$r.cex"; done
cmp -s "$W/reach.cex" "$W/reach1.cex" || { bad "the counterexample depends on lhd.jobs"; diff "$W/reach.cex" "$W/reach1.cex"; }

# 3) NEGATIVE: s==3 is reachable only from a state no reset leaves. The sample
# starts from reset, finds nothing, and the parent still absorbs the block.
counter "(s == 2'd2) ? 2'd0 : (s == 2'd3) ? 2'd3 : s + 2'd1" | pair absorbed "$XOR" "$OR"
lec absorbed absorbed 0
has absorbed "'child' REFUTED"
has absorbed "'top' sampled from reset: no counterexample, confirming in context"
has absorbed "^lec: 'top' PROVEN-"

# 4) NEGATIVE: the difference needs an input value the design rules out, by an
# assumption or by the declared range of a port. No such trace is a
# counterexample; without the assumption it is one.
for c in free assumed range; do
  A=''; [ "$c" != assumed ] || A='assume_nocheck(a < 5)'
  T='U8'; [ "$c" != range ] || T='Unsigned(max=4)'
  for side in ref impl; do
    if [ "$side" = ref ]; then E='a'; else E='if a > 4 { 0 } else { a }'; fi
    printf 'pub mod child(a:U8) -> (o:U8@[0]) { o = %s }\n' "$E" > "$W/${c}_${side}_child.prp"
    printf 'const m = import("%s_%s_child")\npub mod top(a:%s) -> (o:U8@[0]) {\n  %s\n  o = m.child(a=a).o\n}\n' "$c" "$side" "$T" "$A" \
      > "$W/${c}_${side}_top.prp"
  done
done
prp() {
  local c=$1 want=$2
  (cd "$W" && "$LHD_ABS" lec --set formal.effort=proof --set formal.lec.confirm_sample=true --ref "${c}_ref_top.prp" --impl "${c}_impl_top.prp" --top top --workdir "$W/$c" \
    > "$W/$c.log" 2>&1)
  local rc=$?
  [ "$rc" -eq "$want" ] || bad "$c: rc=$rc (want $want)" "$c"
}
LHD_ABS=$(realpath "$LHD")
prp free 10
has free "'top' sampled from reset: a counterexample of the top"
for c in assumed range; do
  prp "$c" 0
  has "$c" "'child' REFUTED"
  has "$c" "'top' sampled from reset: no counterexample, confirming in context"
  has "$c" "^lec: .* PROVEN-full"
done

# 5) Off: the block refutation is confirmed by the solver only.
SAMPLE=false lec off reach 10
hasnt off "sampled from reset"
has off "'mid' REFUTED (0 child collapse"

# 6) The user forced the induction engine: no BMC trace, so no sample either.
lec ind absorbed 10 --set formal.engine=ind --set formal.lec.confirm_work=5
hasnt ind "sampled from reset"
has ind "BLOCK REFUTATION 'child' stands"

# 7) A silent sample is remembered for the same top and allowance, and for nothing
# else: a changed top is sampled again, although the cached proof of the absorbed
# block still holds. That proof is bounded, so it cannot stand in for the sample.
lec absorbed absorbed 0
has absorbed "(cache)"
has absorbed "'top' already sampled from reset without a counterexample"
has absorbed "^lec: 'top' PROVEN-bounded"
lec absorbed absorbed 0 --set formal.retry=all
has absorbed "'top' sampled from reset: no counterexample"
for s in ref impl; do sed 's/^module top(/&input e, output f, /; $s/^/  assign f = ~e;\n/' "$W/absorbed_$s.v" > "$W/edited_$s.v"; done
lec absorbed edited 0
has absorbed "'mid' PROVEN-bounded.*(cache)"
has absorbed "'top' sampled from reset: no counterexample"
has absorbed "^lec: 'top' PROVEN-bounded"

# 8) A difference below the bound of the cached block (8 cycles) and
# within the window of the top, which a longer pipeline beside it extends. A run
# without the sample leaves the bounded proof in the cache; the next run may not
# repeat it.
deep() {
  cat <<EOF
module mid(input clk, input rst, input a, output y);
  reg [6:0] s;
  always @(posedge clk) if (rst) s <= 7'd0; else s <= s + 7'd1;
  child u(.a(a), .b(s == 7'd12), .y(y));
endmodule
module top(input clk, input rst, input a, input d, output y, output q);
  reg p0, p1, p2, p3, p4, p5, p6, p7, p8, p9;
  always @(posedge clk)
    if (rst) {p0, p1, p2, p3, p4, p5, p6, p7, p8, p9} <= 10'd0;
    else {p0, p1, p2, p3, p4, p5, p6, p7, p8, p9} <= {d, p0, p1, p2, p3, p4, p5, p6, p7, p8};
  mid m(.clk(clk), .rst(rst), .a(a), .y(y));
  assign q = p9;
endmodule
EOF
}
deep | pair deep "$XOR" "$OR"
lec cold deep 10
has cold "^lec: 'top' REFUTED-cex (not equivalent; counterexample found by sampling the top from reset"
SAMPLE=false lec deep deep 0
has deep "^lec: 'top' PROVEN-bounded"
lec deep deep 10
has deep "'mid' PROVEN-bounded.*(cache)"
has deep "^lec: 'top' REFUTED-cex (not equivalent; counterexample found by sampling the top from reset"

# 9) Two parents share the block: `hard` cannot be confirmed (a distributed
# product), `easy` shows the difference. The known timeout of `hard` in the cache
# does not replace the sample, and the sampled trace of the top is the answer, not
# the block's boundary witness.
pair two "$XOR" "$OR" <<'EOF'
module hard(input a, input b, input [31:0] x, input [31:0] y, input [31:0] z, output [31:0] o);
  wire t; child u(.a(a), .b(b), .y(t));
  assign o = t ? (x * (y + z)) : (x * y + x * z);
endmodule
module easy(input clk, input rst, input a, input b, output o);
  reg q; wire t; child u(.a(a), .b(b), .y(t));
  always @(posedge clk) if (rst) q <= 1'b0; else q <= t;
  assign o = q;
endmodule
module top(input clk, input rst, input a, input b, input [31:0] x, input [31:0] y, input [31:0] z, output [31:0] o, output p);
  hard m1(.a(a), .b(b), .x(x), .y(y), .z(z), .o(o));
  easy m2(.clk(clk), .rst(rst), .a(a), .b(b), .o(p));
endmodule
EOF
TWO=(--set formal.lec.confirm_work=1 --set formal.simfail_run=false)
SAMPLE=false lec two two 10 "${TWO[@]}"
has two "'hard' TIMEOUT"
lec two two 10 "${TWO[@]}"
hasnt two "'hard' TIMEOUT"
has two "'top' sampled from reset: a counterexample of the top"
hasnt two "BLOCK REFUTATION"
has two "^lec: 'top' REFUTED-cex (not equivalent; counterexample found by sampling the top from reset"

if [ "$fail" -ne 0 ]; then echo "lec_confirm_sample_test: FAILED"; exit 1; fi
echo "PASS: lec_confirm_sample_test"
