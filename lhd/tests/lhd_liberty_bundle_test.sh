#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A Liberty bundle is one scalar port per member: a netlist that instantiates a multi-bit cell (a multi-bit flop: a
# two-wide ff_bank whose data and outputs are bundles, the member pins stating no direction of their own) binds
# through the slang reader by its member names, keeps the instance through mapping, and is timed through its
# clock-to-output and setup arcs. The bundle name itself is not a port.
set -eu
export PATH="/opt/homebrew/bin:/usr/local/bin:$PATH"
LHD="${LHD:-lhd/lhd}"
W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT
cat > "$W/bundle.lib" <<'EOF'
library(bundles) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit (1,pf);
  cell(DFF2B) {
    area : 9;
    pg_pin(VDD) { pg_type : primary_power; }
    pin(CLK) { direction : input; clock : true; capacitance : 1; }
    ff_bank(IQN, IQNN, 2) { clocked_on : "CLK"; next_state : "!D"; }
    bundle(D) {
      members(D0, D1);
      direction : input;
      capacitance : 1;
      timing() { related_pin : "CLK"; timing_type : setup_rising;
                 rise_constraint(scalar){values("0.05");} fall_constraint(scalar){values("0.05");} }
      pin(D0) { capacitance : 2; }
    }
    bundle(QN) {
      members(QN0, QN1);
      direction : output;
      function : "IQN";
      pin(QN0) {
        timing() { related_pin : "CLK"; timing_type : rising_edge; timing_sense : non_unate;
                   cell_rise(scalar){values("0.3");} cell_fall(scalar){values("0.3");}
                   rise_transition(scalar){values("0.1");} fall_transition(scalar){values("0.1");} } }
      pin(QN1) {
        timing() { related_pin : "CLK"; timing_type : rising_edge; timing_sense : non_unate;
                   cell_rise(scalar){values("0.4");} cell_fall(scalar){values("0.4");}
                   rise_transition(scalar){values("0.1");} fall_transition(scalar){values("0.1");} } }
    }
  }
}
EOF
cat > "$W/source.v" <<'EOF'
module bundle_cell(input clk, input [1:0] a, input [1:0] b, output [1:0] y);
  wire [1:0] qn;
  DFF2B u(.CLK(clk), .D0(a[0] & b[0]), .D1(a[1] | b[1]), .QN0(qn[0]), .QN1(qn[1]));
  assign y = ~qn;
endmodule
EOF
echo 'create_clock -name clk -period 2 [get_ports clk]' > "$W/clk.sdc"
"$LHD" synth "$W/source.v" --top bundle_cell \
  --set "synth.liberty=inou/prp/tests/abc/test.lib,$W/bundle.lib" --set "synth.sdc=$W/clk.sdc" \
  --emit verilog:"$W/net.v" --workdir "$W/work" > "$W/synth.log" 2>&1 || { cat "$W/synth.log"; exit 1; }
grep -q 'DFF2B u' "$W/net.v" || { echo "FAIL: the bundle cell instance was not kept"; cat "$W/net.v"; exit 1; }
for port in CLK D0 D1 QN0 QN1; do
  grep -q "\.$port(" "$W/net.v" || { echo "FAIL: member port $port is not connected"; cat "$W/net.v"; exit 1; }
done
# Timed through the bundle members: the data pins are setup endpoints and an output path starts at the clock pin.
timing="$W/work/synth/timing.json"
grep -q '"pin":"u:D0"' "$timing" || { echo "FAIL: no setup endpoint at u:D0"; cat "$timing"; exit 1; }
grep -q '"pin":"u:D1"' "$timing" || { echo "FAIL: no setup endpoint at u:D1"; cat "$timing"; exit 1; }
grep -q '"pin":"u:QN1"' "$timing" || { echo "FAIL: the critical path does not leave through u:QN1"; cat "$timing"; exit 1; }

# The bundle name is not a port of the cell.
sed 's/\.D0(a\[0\] & b\[0\]), \.D1(a\[1\] | b\[1\])/.D(a)/' "$W/source.v" > "$W/bad.v"
if "$LHD" compile "$W/bad.v" --top bundle_cell --set "synth.liberty=$W/bundle.lib" \
     --emit verilog:"$W/bad_net.v" --workdir "$W/bad" > "$W/bad.log" 2>&1 && ! grep -q '"status":"fail"' "$W/bad.log"; then
  echo "FAIL: a bundle name was accepted as a port"; cat "$W/bad.log"; exit 1
fi
grep -q "port 'D' does not exist" "$W/bad.log" || { echo "FAIL: unexpected diagnostic"; cat "$W/bad.log"; exit 1; }
echo 'PASS: Liberty bundle members bind, map and time as scalar ports'
