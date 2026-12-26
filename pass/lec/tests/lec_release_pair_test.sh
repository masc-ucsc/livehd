#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A port that can release is a value port and its drive mask (graph/release_pair.hpp). LEC pairs the masks of matched
# value ports whatever they are called, compares them on their own, and does not compare a value bit the reference
# releases. A side without a mask always drives an output and does not test an input.
# Every row runs the proof and the sampled check.
set -euo pipefail
LHD="${LHD:-./bazel-bin/lhd/lhd}"
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
LHD="$(cd "$(dirname "$LHD")" && pwd)/$(basename "$LHD")"
WORK="${TEST_TMPDIR:-$(mktemp -d)}"
mkdir -p "$WORK/out"

# row TAG WANT REF IMPL [--set ...]: files under $WORK, or a Verilog body for `top`. WANT is pass or fail.
running=0
row() {
  local tag=$1 want=$2 effort side
  local -a file=("$3" "$4")
  shift 4
  for side in 0 1; do
    if [[ ${file[side]} == *' '* ]]; then
      echo "module top(input clk, input rst, input e, input f, input [3:0] a, input [3:0] b, $PORT); ${file[side]} endmodule" > "$WORK/$tag.$side.v"
      file[side]=$tag.$side.v
    fi
  done
  for effort in proof test; do
    (
      code=0
      "$LHD" lec --ref "$WORK/${file[0]}" --impl "$WORK/${file[1]}" --top top --set formal.effort=$effort --set formal.simfail=false \
        --set formal.work_budget=20 "$@" --workdir "$WORK/out/$tag.$effort" --result-json "$WORK/out/$tag.$effort.json" \
        > "$WORK/out/$tag.$effort.log" 2>&1 || code=$?
      verdict=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["lec"]["verdict"])' "$WORK/out/$tag.$effort.json" 2> /dev/null || echo none)
      case "$want.$effort.$verdict.$code" in
        pass.proof.proven-full.0 | pass.proof.proven-bounded.0 | pass.test.tested-sampled.0 | fail.*.refuted-cex.10) echo ok ;;
        *) echo "FAIL: $tag ($effort): $verdict, exit $code, expected $want" ;;
      esac > "$WORK/out/$tag.$effort.res"
    ) &
    running=$((running + 1))
    if [ "$running" -ge 8 ]; then
      wait -n || true
      running=$((running - 1))
    fi
  done
}

# ---- outputs: the mask is compared on its own, the value only where the reference drives
PORT='output [3:0] q'
TRI="assign q = e ? a : 4'bz;"
row self pass "$TRI" "genvar i; for (i = 0; i < 4; i = i + 1) bufif1 g(q[i], a[i], e);"
row value fail "$TRI" "assign q = e ? a ^ {4{f}} : 4'bz;"
row mask fail "$TRI" "assign q = e & f ? a : 4'bz;"
row part fail "$TRI" "assign q = {e ? a[3:2] : 2'bz, a[1:0]};"
# One side always drives, written as a release that never happens.
BOTH="assign q = e ? a : 4'bz; assign q = e ? 4'bz : b;"
MUX="assign q = e ? a : b;"
row always_ref pass "$BOTH" "$MUX"
row always_impl pass "$MUX" "$BOTH"
row always_value fail "$BOTH" "assign q = e ? a : ~b;"
# One side really releases, the other never does.
row never_ref fail "assign q = a;" "$TRI"
row never_impl fail "$TRI" "assign q = a;"
REG="reg o; reg [3:0] r; always @(posedge clk) if (rst) begin o <= 0; r <= 0; end else begin o <= e; r <= a; end"
row reg pass "$REG assign q = o ? r : 4'bz;" "$REG wire [3:0] n = ~r; assign q = o ? ~n : 4'bz;"
row reg_value fail "$REG assign q = o ? r : 4'bz;" "$REG assign q = o ? r + f : 4'bz;"
row reg_mask fail "$REG assign q = o ? r : 4'bz;" "$REG assign q = e ? r : 4'bz;"

# A mask under any name, and a value that only differs where it is released.
prp() { printf 'pub mod top(a:U4, e:Bool, f:Bool) -> (q:U4@[]:[drive=%s], %s:U4@[]) {\n  q = %s\n  %s = %s\n}\n' "$2" "$2" "$3" "$2" "$4" > "$WORK/$1.prp"; }
prp named q_oe 'a' 'if e { 0xf } else { 0 }'
prp other q__drive 'if e { a } else { 5 }' 'if e { 0xf } else { 0 }'
prp wrong q_en 'if e { a } else { 5 }' 'if f { 0xf } else { 0 }'
prp bad q_en 'if f { a } else { 5 }' 'if e { 0xf } else { 0 }'
prp full q_oe 'a' '0xf'
echo "module top(input [3:0] a, input e, input f, output [3:0] q); assign q = e ? a : 4'bz; endmodule" > "$WORK/tri.v"
echo "module top(input [3:0] a, input e, input f, output [3:0] q); assign q = a; endmodule" > "$WORK/plain.v"
row name pass named.prp other.prp
row name_back pass other.prp named.prp
row name_verilog pass named.prp tri.v
row name_mask fail named.prp wrong.prp
row name_value fail named.prp bad.prp
row name_full pass full.prp plain.v
row name_never fail named.prp plain.v

# ---- inputs: a side without a mask does not test the port
PORT='output t, output [3:0] y'
row tested pass "assign t = a === 4'bz; assign y = e ? b : 4'b0;" "assign t = &(~{a[3] !== 1'bz, a[2] !== 1'bz, a[1] !== 1'bz, a[0] !== 1'bz}); assign y = b & {4{e}};"
row tested_wrong fail "assign t = a === 4'bz; assign y = b;" "assign t = a[2:0] === 3'bz; assign y = b;"
row untested fail "assign t = a === 4'bz; assign y = b;" "assign t = a == 4'b0; assign y = b;"
row unread_ref pass "wire u = a === 4'bz; assign t = e; assign y = b | {4{u & ~u}};" "assign t = e; assign y = b;"
row unread_impl pass "assign t = e; assign y = b;" "wire u = a === 4'bz; assign t = e; assign y = b | {4{u & ~u}};"

# ---- a bidirectional port, and children whose masks differ in name or number
PORT='inout [3:0] q, output [3:0] y'
PAIR=(--set compile.slang.inout_pair=true)
PAD="$REG assign q = o ? r : 4'bz;"
row pad pass "$PAD assign y = q & b;" "$PAD assign y = ~(~q | ~b);" "${PAIR[@]}"
row pad_read fail "$PAD assign y = q & b;" "$PAD assign y = r & b;" "${PAIR[@]}"
kid() { printf 'module kid(input [3:0] a, input e, input f, output [3:0] q);\n%s\nendmodule\nmodule top(input [3:0] a, input e, input f, output [3:0] q, output [3:0] y);\nkid k(.a(a), .e(e), .f(f), .q(q)); assign y = a ^ {4{e}};\nendmodule\n' "$2" > "$WORK/$1.v"; }
kid kid_tri "assign q = e ? a : 4'bz;"
kid kid_same "bufif1 g0(q[0], a[0], e); bufif1 g1(q[1], a[1], e); bufif1 g2(q[2], a[2], e); bufif1 g3(q[3], a[3], e);"
kid kid_mux "assign q = e ? a : ~a;"
kid kid_both "assign q = e ? a : 4'bz; assign q = e ? 4'bz : ~a;"
kid kid_wrong "assign q = e ? a : 4'bz; assign q = e ? 4'bz : a;"
row kids pass kid_tri.v kid_same.v
row kids_never fail kid_tri.v kid_mux.v
row kids_always pass kid_both.v kid_mux.v
row kids_back pass kid_mux.v kid_both.v
row kids_value fail kid_mux.v kid_wrong.v
# A parent reads the value of a child as it is, released or not. Only what leaves the design as a released port is unknown.
nest() { printf 'mod kid(a:U4, e:Bool) -> (q:U4@[]:[drive=%s], %s:U4@[]) {\n  q = %s\n  %s = if e { 0xf } else { 0 }\n}\npub mod top(a:U4, e:Bool) -> (y:U4@[]%s, z:U4@[]) {\n  const k = kid(a=a, e=e)\n  y = k.q\n  z = k.%s\n}\n' "$2" "$2" "$3" "$2" "$4" "$2" > "$WORK/$1.prp"; }
nest read_ref k_oe 'a' ''
nest read_bad k_oe 'if e { a } else { 5 }' ''
nest out_ref k_oe 'a' ':[drive=z]'
nest out_good k_en 'if e { a } else { 5 }' ':[drive=z]'
nest out_bad k_en 'if e { ~a } else { 5 }' ':[drive=z]'
row nest_read fail read_ref.prp read_bad.prp
row nest_out pass out_ref.prp out_good.prp
row nest_flat pass out_ref.prp out_good.prp --set formal.lec.hier=false
row nest_wrong fail out_ref.prp out_bad.prp
wait

failed=$(grep -hv '^ok$' "$WORK"/out/*.res || true)
[ -z "$failed" ] || { echo "$failed"; exit 1; }
echo "lec_release_pair_test: PASSED ($(ls "$WORK"/out/*.res | wc -l) verdicts)"
