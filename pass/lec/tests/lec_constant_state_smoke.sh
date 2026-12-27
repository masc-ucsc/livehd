#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# State only the reference keeps because it always holds one value: a removed
# register bit that is constant 1, a register loaded with a constant or an X,
# and a memory every write stores the same word to. The induction holds each at
# its constant and rechecks it, so state that can take another value must refute.
set -euo pipefail
LHD=${LHD:-./bazel-bin/lhd/lhd}
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
WORK=${TEST_TMPDIR:-$(mktemp -d)}
mkdir -p "$WORK"
check() {
  local tag=$1 ref=$2 impl=$3 engine=$4 expected=$5 rc=0
  "$LHD" lec --set formal.effort=proof --ref "verilog:$WORK/$ref.v" --impl "verilog:$WORK/$impl.v" --top dut \
    --set "formal.engine=$engine" --set formal.bound=6 --set formal.work_budget=5 \
    --set formal.lec.semdiff=none --set formal.lec.hier=false --set formal.simfail=false \
    --set lhd.incremental=false --workdir "$WORK/$tag" --result-json "$WORK/$tag.json" \
    > "$WORK/$tag.log" 2>&1 || rc=$?
  python3 - "$WORK/$tag.json" "$expected" "$rc" <<'PY'
import json,sys
r=json.load(open(sys.argv[1]));lec=r.get('lec',{})
assert lec.get('verdict')==sys.argv[2], (sys.argv[1], r)
if sys.argv[2]=='proven-full':
    assert not lec.get('bounded',False), r
    assert sys.argv[3]=='0', r
elif sys.argv[2]=='refuted-cex':
    assert sys.argv[3]=='10', r
elif sys.argv[2].startswith('refuted-'):
    assert sys.argv[3]=='7', r
PY
}
# A payload field tied to 1 in a reset-less register: synthesis keeps no cell for it.
cat > "$WORK/one_ref.v" <<'VERILOG'
module dut(input clk, input en, input [3:0] d, input [3:0] x, output [3:0] y);
  reg [3:0] q;
  always @(posedge clk) if (en) q <= {d[3:1], 1'b1};
  assign y = q + x;
endmodule
VERILOG
cat > "$WORK/one_good.v" <<'VERILOG'
module dut(input clk, input en, input [3:0] d, input [3:0] x, output [3:0] y);
  reg \q[1].flop_16 , \q[2].flop_16 , \q[3].flop_16 ;
  always @(posedge clk) if (en) begin
    \q[1].flop_16 <= d[1];
    \q[2].flop_16 <= d[2];
    \q[3].flop_16 <= d[3];
  end
  assign y = {\q[3].flop_16 , \q[2].flop_16 , \q[1].flop_16 , 1'b1} + x;
endmodule
VERILOG
sed "s/, 1'b1};/, d[0]};/" "$WORK/one_ref.v" > "$WORK/one_not.v"
sed "s/, 1'b1};/, ~x[0]};/" "$WORK/one_ref.v" > "$WORK/one_not2.v"
# A power-on or reset value of 0 is a second value the bit takes.
sed "/reg \[3:0\] q;/a\\
  initial q = 4'b0000;" "$WORK/one_ref.v" > "$WORK/one_init0.v"
sed "/reg \[3:0\] q;/a\\
  initial q = 4'b0001;" "$WORK/one_ref.v" > "$WORK/one_init1.v"
sed '/reg \\q/a\
  initial begin \\q[1].flop_16 = 0; \\q[2].flop_16 = 0; \\q[3].flop_16 = 0; end' "$WORK/one_good.v" > "$WORK/one_good_init.v"
check one one_ref one_good ind proven-full
grep -q 'held at the constant they always hold' "$WORK/one.log"
check one_auto one_ref one_good auto proven-full
check one_not one_not one_good ind refuted-unchecked
check one_not_auto one_not one_good auto refuted-cex
check one_not2_auto one_not2 one_good auto refuted-cex
check one_init1 one_init1 one_good_init ind proven-full
check one_init0 one_init0 one_good_init ind refuted-unchecked
check one_init0_auto one_init0 one_good_init auto refuted-cex
# A disabled feature: the flag can only be loaded with 0, behind a reset and an
# enable, and is an X while idle. The implementation reads the constant.
cat > "$WORK/flag_ref.v" <<'VERILOG'
module dut(input clk, input rst, input en, input valid, input [3:0] a, b, output [3:0] y);
  reg bypass;
  always @(posedge clk) if (rst) bypass <= 1'b0; else if (en) bypass <= valid ? 1'b0 : 1'bx;
  assign y = bypass ? a : b;
endmodule
VERILOG
cat > "$WORK/flag_good.v" <<'VERILOG'
module dut(input clk, input rst, input en, input valid, input [3:0] a, b, output [3:0] y);
  assign y = b;
endmodule
VERILOG
sed "s/valid ? 1'b0 : 1'bx/valid ? 1'b0 : 1'b1/" "$WORK/flag_ref.v" > "$WORK/flag_not.v"
sed "s/if (rst) bypass <= 1'b0/if (rst) bypass <= 1'b1/" "$WORK/flag_ref.v" > "$WORK/flag_reset.v"
check flag flag_ref flag_good ind proven-full
check flag_not flag_not flag_good ind refuted-unchecked
check flag_not_auto flag_not flag_good auto refuted-cex
check flag_reset_auto flag_reset flag_good auto refuted-cex
# A FIFO of a tied-off field: storage, then an output register. All of it folds.
cat > "$WORK/mem_ref.v" <<'VERILOG'
module dut(input clk, input we, re, input [1:0] wa, ra, input [2:0] d, input [2:0] x, output [2:0] y);
  reg [2:0] m [0:3];
  reg [2:0] q;
  always @(posedge clk) begin
    if (we) m[wa] <= 3'b101;
    if (re) q <= m[ra];
  end
  assign y = q ^ x;
endmodule
VERILOG
cat > "$WORK/mem_good.v" <<'VERILOG'
module dut(input clk, input we, re, input [1:0] wa, ra, input [2:0] d, input [2:0] x, output [2:0] y);
  assign y = 3'b101 ^ x;
endmodule
VERILOG
sed "s/m\[wa\] <= 3'b101/m[wa] <= {2'b10, d[0]}/" "$WORK/mem_ref.v" > "$WORK/mem_not.v"
sed "s/m\[wa\] <= 3'b101/m[wa] <= wa == 2'd3 ? 3'b111 : 3'b101/" "$WORK/mem_ref.v" > "$WORK/mem_not_entry.v"
sed "s/3'b101 ^ x/3'b111 ^ x/" "$WORK/mem_good.v" > "$WORK/mem_other.v"
sed "/reg \[2:0\] q;/a\\
  integer i; initial for (i = 0; i < 4; i = i + 1) m[i] = 3'b000;" "$WORK/mem_ref.v" > "$WORK/mem_init0.v"
sed "s/reg \[2:0\] q;/reg [2:0] q; integer i;/; s/if (we) m\[wa\]/if (x == 3'b111) for (i = 0; i < 4; i = i + 1) m[i] <= 3'b000; else if (we) m[wa]/" "$WORK/mem_ref.v" > "$WORK/mem_clear.v"
grep -q 'for (i = 0' "$WORK/mem_clear.v"
check mem mem_ref mem_good ind proven-full
grep -q 'constant memory: 1 one-sided reference memory(s)' "$WORK/mem.log"
check mem_auto mem_ref mem_good auto proven-full
check mem_not mem_not mem_good ind refuted-unchecked
check mem_not_auto mem_not mem_good auto refuted-cex
check mem_not_entry mem_not_entry mem_good ind refuted-unchecked
check mem_not_entry_auto mem_not_entry mem_good auto refuted-cex
check mem_other_auto mem_ref mem_other auto refuted-cex
check mem_init0 mem_init0 mem_good ind refuted-unchecked
check mem_init0_auto mem_init0 mem_good auto refuted-cex
check mem_clear mem_clear mem_good ind refuted-unchecked
check mem_clear_auto mem_clear mem_good auto refuted-cex
echo 'PASS: constant reference state is held and rechecked; state that can change refutes'
