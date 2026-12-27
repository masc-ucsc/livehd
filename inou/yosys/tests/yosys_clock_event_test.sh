#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# lgcheck stage 1e: a mapped netlist with clock gates and mapper-style register
# names proves through the clock-event model (event_model.py), and no
# difference in a clock, a clock gate, a reset or a power-on value is ever
# proven through it.
#
# Verdict discipline: rc 0 = proven, 1 = refuted, 2 = inconclusive.
#   good : proven, and by stage 1e
#   bad  : never proven
#   other: not by stage 1e, which has no model for the pair
set -u
W="${TEST_TMPDIR:-/tmp/lgcheck_clock_event_$$}"
mkdir -p "$W"
LGCHECK="${LGCHECK:-$PWD/inou/yosys/lgcheck}"
YOSYS_ABS="${YOSYS_ABS:-$PWD/inou/yosys/yosys2}"
fail() { echo "FAIL: $*" >&2; exit 1; }

PORTS='input clk, input clk2, input rst, input en, input en2, input [1:0] d, output [1:0] q, output [1:0] qm'

# The reference: an enable register in a generate scope, a two-word memory, and a register behind both.
cat >"$W/ref.v" <<V
module dut($PORTS);
  genvar i;
  generate for (i = 0; i < 2; i = i + 1) begin : lane
    reg [1:0] cnt;
    if (i == 0) begin : first
      always @(posedge clk) if (rst) cnt <= 0; else if (en) cnt <= cnt + d;
    end else begin : second
      always @(posedge clk) if (rst) cnt <= 0; else if (en) cnt <= cnt ^ lane[0].cnt;
    end
  end endgenerate
  reg [1:0] mem [0:1];
  always @(posedge clk) if (en2) mem[d[0]] <= d ^ lane[1].cnt;
  assign q = lane[1].cnt;
  assign qm = mem[d[1]];
endmodule
V

# The mapped netlist, with its cell models.
netlist() {  # netlist <file> <sed script>
  cat >"$W/models.v" <<'V'
module ICG(input CLK, input ENA, output GCLK);
  reg lat;
  always @* if (CLK == 1'b0) lat = ENA;
  assign GCLK = CLK & lat;
endmodule
module DFFQN(input CLK, input D, output reg QN);
  always @(posedge CLK) QN <= ~D;
endmodule
V
  cat >"$W/body.v" <<V
module dut($PORTS);
  wire en_cnt = en | rst;
  wire g0, g1, gm0, gm1, cbuf;
  assign cbuf = clk;
  wire [1:0] n0, n1, m0, m1;
  wire [1:0] c0 = ~n0, c1 = ~n1;
  wire [1:0] d0 = rst ? 2'b0 : c0 + d;
  wire [1:0] d1 = rst ? 2'b0 : c1 ^ c0;
  wire [1:0] dm = d ^ c1;
  ICG cnt_icg(.CLK(cbuf), .ENA(en_cnt), .GCLK(g0));
  ICG cnt_s1_icg(.CLK(clk), .ENA(en_cnt), .GCLK(g1));
  ICG mem0_icg(.CLK(clk), .ENA(en2 & ~d[0]), .GCLK(gm0));
  ICG mem1_icg(.CLK(clk), .ENA(en2 & d[0]), .GCLK(gm1));
  DFFQN \\lane_0_cnt[0] (.CLK(g0), .D(d0[0]), .QN(n0[0]));
  DFFQN \\lane_0_cnt[1] (.CLK(g0), .D(d0[1]), .QN(n0[1]));
  DFFQN \\lane_1_cnt[0] (.CLK(g1), .D(d1[0]), .QN(n1[0]));
  DFFQN \\lane_1_cnt[1] (.CLK(g1), .D(d1[1]), .QN(n1[1]));
  DFFQN \\__lhdmem_h6d656d_e._mem[0][0] (.CLK(gm0), .D(dm[0]), .QN(m0[0]));
  DFFQN \\__lhdmem_h6d656d_e._mem[0][1] (.CLK(gm0), .D(dm[1]), .QN(m0[1]));
  DFFQN \\__lhdmem_h6d656d_e._mem[1][0] (.CLK(gm1), .D(dm[0]), .QN(m1[0]));
  DFFQN \\__lhdmem_h6d656d_e._mem[1][1] (.CLK(gm1), .D(dm[1]), .QN(m1[1]));
  assign q = c1;
  assign qm = d[1] ? ~m1 : ~m0;
endmodule
V
  sed "$2" "$W/models.v" "$W/body.v" >"$W/$1.v"
  if [ -n "$2" ] && cat "$W/models.v" "$W/body.v" | cmp -s - "$W/$1.v"; then
    fail "the change of $1 did not apply"
  fi
}
# Stage 1e pairs a register with the mapped one of the same value, so the cells keep the plain polarity.
plain='s/QN <= ~D/QN <= D/; s/c0 = ~n0, c1 = ~n1/c0 = n0, c1 = n1/; s/~m1 : ~m0/m1 : m0/'

netlist icg "$plain"
netlist icg_open_high "$plain; s/CLK == 1'b0/CLK == 1'b1/"
netlist icg_no_latch "$plain; s/CLK == 1'b0/1'b1/"
netlist enable_inverted "$plain; s/.ENA(en_cnt), .GCLK(g1)/.ENA(~en_cnt), .GCLK(g1)/"
netlist enable_other "$plain; s/.ENA(en_cnt), .GCLK(g1)/.ENA(en2 | rst), .GCLK(g1)/"
netlist reset_gated "$plain; s/en_cnt = en | rst/en_cnt = en/"
netlist words_swapped "$plain; s/m1 : m0/m0 : m1/"
netlist data_changed "$plain; s/c1 ^ c0/c1 | c0/"
netlist other_clock "$plain; s/cnt_s1_icg(.CLK(clk)/cnt_s1_icg(.CLK(clk2)/"
netlist other_edge "$plain; s/cbuf = clk/cbuf = ~clk/"
netlist gate_on_edge "$plain; s/GCLK = CLK \& lat/GCLK = ~(CLK \& lat)/"

# One register each for what the pair above cannot vary: negedge gates, chained gates, asynchronous resets, power-on
# values, two clocks.
one() {  # one <file> <body>: `cnt` drives q
  printf 'module dut(%s);\n  reg [1:0] cnt;\n  assign q = cnt, qm = 0;\n%s\nendmodule\n' "$PORTS" "$2" >"$W/$1.v"
}
LOW='reg l; always @* if (!clk) l = en;'
HIGH='reg l; always @* if (clk) l = ~en;'
one neg_ref 'always @(negedge clk) if (en) cnt <= cnt ^ d;'
one neg_icg "$HIGH wire g = clk | l; always @(negedge g) cnt <= cnt ^ d;"
one neg_bad "$LOW wire g = clk | ~l; always @(negedge g) cnt <= cnt ^ d;"
one chain_ref 'always @(posedge clk) if (en && en2) cnt <= cnt ^ d;'
one chain_icg "$LOW wire g = clk & l; reg k; always @* if (!clk) k = en2; wire h = g & k; always @(posedge h) cnt <= cnt ^ d;"
one arst_ref 'always @(posedge clk or posedge rst) if (rst) cnt <= 0; else if (en) cnt <= cnt ^ d;'
one arst_icg "$LOW wire g = clk & l; always @(posedge g or posedge rst) if (rst) cnt <= 0; else cnt <= cnt ^ d;"
one srst_icg "$LOW wire g = clk & l; always @(posedge g) if (rst) cnt <= 0; else cnt <= cnt ^ d;"
one arst_val "$LOW wire g = clk & l; always @(posedge g or posedge rst) if (rst) cnt <= 1; else cnt <= cnt ^ d;"
one init_ref 'initial cnt = 2; always @(posedge clk) if (en) cnt <= cnt ^ d;'
one init_icg "initial cnt = 2; $LOW wire g = clk & l; always @(posedge g) cnt <= cnt ^ d;"
one init_bad "initial cnt = 1; $LOW wire g = clk & l; always @(posedge g) cnt <= cnt ^ d;"
one init_none "$LOW wire g = clk & l; always @(posedge g) cnt <= cnt ^ d;"
one gate_x "$LOW wire g = clk & l; always @(posedge g) cnt <= cnt ^ (en2 ? 2'bx : d);"
one two_ref 'reg [1:0] a; always @(posedge clk) a <= d; always @(posedge clk2) if (en) cnt <= cnt ^ a;'
one two_icg 'reg [1:0] a; always @(posedge clk) a <= d; reg l; always @* if (!clk2) l = en; wire g = clk2 & l; always @(posedge g) cnt <= cnt ^ a;'
one two_bad 'reg [1:0] a; always @(posedge clk2) a <= d; reg l; always @* if (!clk2) l = en; wire g = clk2 & l; always @(posedge g) cnt <= cnt ^ a;'
one two_latch 'reg [1:0] a; always @(posedge clk) a <= d; reg l; always @* if (!clk) l = en; wire g = clk2 & l; always @(posedge g) cnt <= cnt ^ a;'

cases=()
check() {  # check <good|bad> <reference> <implementation>
  local d="$W/$1.$2.$3"
  mkdir -p "$d"
  cases+=("$1.$2.$3")
  (cd "$d" && LGCHECK_EQUIV_TIMEOUT="${LGCHECK_BUDGET:-300}" LGCHECK_BMC_STEPS=6 "$LGCHECK" --yosys "$YOSYS_ABS" --top dut \
    --gold_reader slang --gate_reader slang \
    --reference "$W/$2.v" --implementation "$W/$3.v" >log 2>&1; echo $? >rc) &
}
check good ref icg
check good neg_ref neg_icg
check good chain_ref chain_icg
check good arst_ref arst_icg
check good init_ref init_icg
check good init_none init_ref
check good two_ref two_icg
wait
for i in icg_open_high icg_no_latch enable_inverted enable_other reset_gated words_swapped data_changed other_clock other_edge gate_on_edge; do
  check bad ref "$i"
done
wait
check bad neg_ref neg_bad
check bad chain_ref init_none
check bad arst_ref srst_icg
check bad arst_ref arst_val
check bad init_ref init_bad
check bad init_ref init_none
check other init_none gate_x
check bad two_ref two_bad
check bad two_ref two_latch
wait
for c in "${cases[@]}"; do
  rc=$(cat "$W/$c/rc")
  echo "$c rc=$rc $(grep -o '^[0-9a-z]*\.Successfully' "$W/$c/log")"
  case "$c" in
  good.*)
    [ "$rc" -eq 0 ] || { cat "$W/$c/log"; fail "$c not proven (rc $rc)"; }
    grep -q "^1e.Successfully matched" "$W/$c/log" || { cat "$W/$c/log"; fail "$c not proven by stage 1e"; }
    ;;
  other.*)
    grep -q "no clock-event model" "$W/$c/log" || { cat "$W/$c/log"; fail "$c must have no clock-event model"; }
    ;;
  *) [ "$rc" -eq 1 ] || [ "$rc" -eq 2 ] || { cat "$W/$c/log"; fail "$c must not be proven (rc $rc)"; } ;;
  esac
done
echo "PASS"
