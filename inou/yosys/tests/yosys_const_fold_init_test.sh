#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# lgcheck: a resetless, init-less register written only with a constant.
#
# Its power-on value is undefined, so synthesis may replace it with the
# constant (LiveHD's state sweep and yosys opt_dff both do). The bounded check
# zero-initializes both sides after a clocked reset window; without folding
# the reference too, its register starts at 0 against the netlist's constant 1
# and the miter "refutes" a valid refinement (lhdtrack br_amba_axil_msi and
# br_amba_axi_isolate_mgr under usyn/bsyn). The folded netlist must not refute;
# a wrong constant, or a register written with data, must still refute.
set -u
W="${TEST_TMPDIR:-/tmp/lgcheck_const_fold_$$}"
mkdir -p "$W"
LGCHECK="$PWD/inou/yosys/lgcheck"
YOSYS_ABS="$PWD/inou/yosys/yosys2"
fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/ref.v" <<'V'
module const_fold(input clk, input rst, input en, input d, output q, output s, output g);
  reg r;
  reg sel;
  reg gr;
  always @(posedge clk) begin
    if (rst) r <= 1'b0;
    else r <= d;
    if (en) sel <= 1'b1;
    if (en) gr <= d;
  end
  assign q = r;
  assign s = sel;
  assign g = gr;
endmodule
V

make_gate() {
  cat <<V
module const_fold(input clk, input rst, input en, input d, output q, output s, output g);
  reg r;
  reg sel;
  reg gr;
  reg en_l;
  // Clock-gated enable, as a mapped netlist's ICG: the derived clock makes
  // lgcheck skip its clock-blind engines, so the bounded check decides.
  always @(*) if (!clk) en_l = en;
  wire gclk = clk & en_l;
  always @(posedge clk) begin
    r <= rst ? 1'b0 : d;
    if (en) sel <= $1;
  end
  always @(posedge gclk) gr <= d;
  // A reset counter that stays 0 in every reachable state but, started
  // anywhere else, corrupts q after several cycles: it keeps the inductive
  // engines (short fixed windows) inconclusive, as in yosys_qn_reset_test.
  reg [2:0] k;
  always @(posedge clk) k <= rst ? 3'd0 : (k != 3'd0 ? k + 3'd1 : 3'd0);
  assign q = r ^ (k == 3'd7);
  assign s = $2;
  assign g = gr;
endmodule
V
}
make_gate "1'b1" "1'b1" >"$W/impl.v"     # folded: s is the constant
make_gate "1'b1" "1'b0" >"$W/bad.v"      # folded to the wrong constant
make_gate "d" "sel" >"$W/baddata.v"      # kept, but loads data

LGCHECK_BUDGET="${LGCHECK_BUDGET:-300}"
for variant in impl bad baddata; do
  mkdir -p "$W/$variant"
  (cd "$W/$variant" && LGCHECK_EQUIV_TIMEOUT="$LGCHECK_BUDGET" "$LGCHECK" \
    --yosys "$YOSYS_ABS" --top const_fold \
    --reference "$W/ref.v" --implementation "$W/$variant.v") \
    >"$W/$variant.log" 2>&1 &
  eval "${variant}_pid=$!"
done

wait "$impl_pid"
rc=$?
case "$rc" in
0 | 2) ;;
*)
  cat "$W/impl.log"
  fail "netlist with a folded constant register was not accepted (rc=$rc)"
  ;;
esac
if [ "$rc" -eq 2 ]; then
  grep -q "BMC: found no counterexample" "$W/impl.log" || {
    cat "$W/impl.log"
    fail "bounded check did not run clean on the folded netlist"
  }
fi
echo "PASS: folded constant register is not refuted (rc=$rc)"

for variant in bad baddata; do
  eval "wait \"\${${variant}_pid}\""
  rc=$?
  [ "$rc" -eq 1 ] || {
    cat "$W/$variant.log"
    fail "broken netlist $variant was not refuted (rc=$rc)"
  }
  echo "PASS: $variant refuted"
done
