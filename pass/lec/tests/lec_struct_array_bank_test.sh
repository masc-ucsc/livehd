#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# Array-of-struct scalar banks bridge to Pyrope memories at the whole top.
set -eu
LHD=./bazel-bin/lhd/lhd
if [ ! -x "$LHD" ]; then LHD=./lhd/lhd; fi
W="${TEST_TMPDIR:-/tmp/lec_struct_array_bank_$$}"
mkdir -p "$W"
cat > "$W/bank.prp" <<'PRP'
pub mod array_field::[timecheck=false](`clock`:Clock, `reset`:U1, a:U8, b:U8, sel:U1) -> (y:U8@[0]) {
  reg bank_bits_data:[2]U8:[ordering="old", reset_pin=false] = 0sb?
  y = bank_bits_data[sel]
  bank_bits_data[0] = a
  bank_bits_data[1] = b
}
PRP
cat > "$W/bank.v" <<'RTL'
module array_field(input clock, reset, input [7:0] a,b, input sel, output [7:0] y);
reg [7:0] bank_0_bits_data, bank_1_bits_data;
always @(posedge clock) begin bank_0_bits_data<=a; bank_1_bits_data<=b; end
assign y=sel ? bank_1_bits_data : bank_0_bits_data;
endmodule
RTL
"$LHD" lec --set formal.effort=proof --impl "$W/bank.prp" --ref "$W/bank.v" --top array_field \
  --set formal.engine=ind --set formal.lec.hier=false --workdir "$W/good" --result-json "$W/good.json"
grep -q '"verdict":"proven-full".*"bounded":false' "$W/good.json"
# The bridge must prove the next-state relation, not assume it.
sed 's/bank_bits_data\[1\] = b/bank_bits_data[1] = a/' "$W/bank.prp" > "$W/bad.prp"
rc=0
"$LHD" lec --set formal.effort=proof --impl "$W/bad.prp" --ref "$W/bank.v" --top array_field \
  --set formal.lec.hier=false --workdir "$W/bad" --result-json "$W/bad.json" || rc=$?
if [ "$rc" -ne 10 ]; then
  echo "FAIL: incorrect array write was not refuted with a counterexample (rc=$rc, want 10)" >&2
  exit 1
fi
grep -q '"verdict":"refuted-cex"' "$W/bad.json"
echo 'PASS: array-of-struct flop bank and mutation'
