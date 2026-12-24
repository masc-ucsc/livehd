#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# REGRESSION: a COMBINATIONAL memory must be evaluated on EVERY microstep.
#
# A comb array (`logic [3:0] rf_read [4]`, type==2 -- no clock at all) is pure
# logic, but it is still a Memory CELL, and the M10 phase schedule enumerates
# CLOCKED endpoints only. With no schedule entry it fell to the `Phase::Rise`
# default in encode.cpp and was suppressed on the other three microsteps, so its
# reads served STALE data to anything sampling at fall.
#
# It needs BOTH halves to show, which is why it hid inside a register file:
#   * a NEGEDGE endpoint somewhere in the design -- otherwise single_step() is
#     true and the microstep gate never fires at all;
#   * a comb ARRAY -- a scalar read is not a Memory cell and is never gated.
#
# Reduced from minion's `prim_rf_1r1w_diff_preview`, the def this bug put on
# lhdsuite's `CORES.lec_trust` list. Every instance of the real module is
# parameterized differently and the Pyrope is generated per-INSTANCE, so the
# generic .sv cannot be LEC'd directly; this harness pins ONE tiny
# parameterization so both sides describe the same machine and the check runs in
# well under a second (the real def takes minutes).
#
# BISECTED, and each leg is worth keeping in mind before "simplifying" this
# fixture: with a plain `rd_data_o = rf_q[rd_addr_i]` it PROVES (no comb array);
# with the comb array but no negedge flop it PROVES (single_step); the latch is
# irrelevant. Only the combination fails.

set -u

LHD="${LHD:-lhd/lhd}"
if [ ! -x "$LHD" ]; then
  if [ -x ./bazel-bin/lhd/lhd ]; then
    LHD=./bazel-bin/lhd/lhd
  else
    echo "FAIL: could not find the lhd binary in $(pwd)"
    exit 1
  fi
fi

W="$(mktemp -d)"
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*"; exit 1; }

# The DUT: minion's prim_rf_1r1w_diff_preview reduced to its smallest reproducing
# parameterization. A NEGEDGE flop -> POSEDGE array write (the M10
# phase-schedule chain), an indexed part-select write, and the UNALIGNED
# ROTATING READ that is the actual trigger.
cat > "$W/rf.sv" <<'EOF'
module rf_dut #(
  parameter int unsigned RWidth  = 4,
  parameter int unsigned WWidth  = 8,
  parameter int unsigned Entries = 2,
  localparam int unsigned R2WRatio = WWidth / RWidth,
  localparam int unsigned WAddrW   = $clog2(Entries)
) (
  input  logic                 clk,
  input  logic [R2WRatio-1:0]  wr_data_en_1p_next_i,
  input  logic [WWidth-1:0]    wr_data_i,
  input  logic [WAddrW-1:0]    wr_addr_i,
  input  logic [R2WRatio-1:0]  wr_en_i,
  input  logic [1:0]           rd_addr_i,
  output logic [RWidth-1:0]    rd_data_o
);
  logic [WWidth-1:0]   rf_q [Entries];
  logic [WWidth-1:0]   wr_data_del_q;
  logic [R2WRatio-1:0] wr_data_en_1p_q;

  // The real module holds this enable in a transparent-low latch on `clk`.
  // The bisect above found the latch irrelevant to the bug, and a latch whose
  // enable is the clock reads the Clock as data, which the generated Pyrope
  // cannot express (qa.md Appendix 6), so the enable is a plain wire here.
  assign wr_data_en_1p_q = wr_data_en_1p_next_i;

  always_ff @(negedge clk) begin
    for (int j = 0; j < R2WRatio; j++)
      if (wr_data_en_1p_q[j]) wr_data_del_q[j*RWidth +: RWidth] <= wr_data_i[j*RWidth +: RWidth];
  end

  // An indexed part-select into a DYNAMICALLY indexed array element. Measured
  // FINE on its own -- kept because the real module has it and it must stay
  // exercised alongside the trigger below.
  always_ff @(posedge clk) begin
    for (int j = 0; j < R2WRatio; j++)
      if (wr_en_i[j]) rf_q[wr_addr_i][j*RWidth +: RWidth] <= wr_data_del_q[j*RWidth +: RWidth];
  end

  // THE TRIGGER: wrap-around concat, windowed reads, dynamic index. Replace
  // these five lines with `assign rd_data_o = rf_q[rd_addr_i];` and the same
  // module round-trips PROVEN -- that is the bisect that isolated it.
  logic [WWidth*Entries-1:0]        rf_full;
  logic [WWidth*Entries+RWidth-1:0] rf_full_ext;
  logic [RWidth-1:0]                rf_read [(Entries*WWidth)/RWidth];
  always_comb begin
    for (int j = 0; j < Entries; j++) rf_full[j*WWidth +: WWidth] = rf_q[j];
    rf_full_ext = {rf_full[RWidth-1:0], rf_full};
    for (int j = 0; j < (Entries*WWidth)/RWidth; j++) rf_read[j] = rf_full_ext[j*RWidth +: RWidth];
  end
  assign rd_data_o = rf_read[rd_addr_i];
endmodule

module test_mem(
  input  logic       clk,
  input  logic [1:0] wr_data_en_1p_next_i,
  input  logic [7:0] wr_data_i,
  input  logic       wr_addr_i,
  input  logic [1:0] wr_en_i,
  input  logic [1:0] rd_addr_i,
  output logic [3:0] rd_data_o
);
  rf_dut #(.RWidth(4), .WWidth(8), .Entries(2)) u_dut (.*);
endmodule
EOF

# Verilog -> Pyrope (the path under test) and Verilog -> lg (the golden).
"$LHD" compile --reader slang --top test_mem \
  --emit-dir "pyrope:$W/prp" --emit-dir "lg:$W/ref" --workdir "$W/wg" "$W/rf.sv" >"$W/gen.log" 2>&1 \
  || { tail -5 "$W/gen.log"; fail "verilog -> pyrope/lg generation failed"; }
[ -f "$W/prp/test_mem.prp" ] || fail "no test_mem.prp was generated"

# ---------------------------------------------------------------------------
# 1. The fixture must actually contain the rotating read, or case 2 is testing
#    the variant that already passes.
# ---------------------------------------------------------------------------
grep -q "rf_full_ext" "$W/rf.sv" || fail "case 1: the fixture lost the rotating-read path"
echo "ok: the fixture carries the unaligned rotating read"

# ---------------------------------------------------------------------------
# 2. The real gate: the generated Pyrope must be EQUIVALENT to its own source.
# ---------------------------------------------------------------------------
"$LHD" compile "$W/prp/test_mem.prp" --top test_mem --emit-dir "lg:$W/impl" --workdir "$W/wi" >"$W/ci.log" 2>&1 \
  || { tail -5 "$W/ci.log"; fail "the generated Pyrope did not compile"; }

OUT=$("$LHD" lec --set formal.effort=proof --ref "lg:$W/ref" --impl "lg:$W/impl" --top test_mem --workdir "$W/l" 2>&1); RC=$?
if [ "$RC" -ne 0 ]; then
  echo "$OUT" | grep -aE "^lec: " | head -1
  echo "$OUT" | grep -aoE "first divergence at [^\"]{0,160}" | head -1
  fail "case 2: verilog -> pyrope round trip is NOT equivalent to its source (rc=$RC)"
fi
echo "ok: the generated Pyrope is LEC-equivalent to the Verilog it came from"

# ---------------------------------------------------------------------------
# 3. A whole-array memory read whose address folds to unknown must still emit
#    Verilog that our slang reader accepts. A constant array select such as
#    `arr_data[3'bxxx]` denotes an unknown read in Verilog, but slang diagnoses
#    that constant selector as an invalid element before lowering. Cgen must
#    spell the unknown DATA result directly instead.
# ---------------------------------------------------------------------------
cat > "$W/unknown_addr.prp" <<'EOF'
pub mod unknown_addr(inp:U80) -> (r:U10@[0]) {
  reg arr:[8]U10 = nil
  // This read is intentionally dead. After cprop removes its consumer, cgen
  // must not emit an assignment to an undeclared implicit arr_dout_N net.
  mut dead:U10 = arr[1]
  mut idx:U3 = 0ub???
  // Both reads precede the store: in program order a read after `arr = inp`
  // would see `inp` instead of reading the memory.
  r = arr[idx]
  arr = inp
}
EOF

"$LHD" compile "$W/unknown_addr.prp" --top unknown_addr \
  --emit verilog:"$W/unknown_addr.v" --workdir "$W/w_unknown_gen" >"$W/unknown_gen.log" 2>&1 \
  || { tail -5 "$W/unknown_gen.log"; fail "case 3: unknown-address memory emission failed"; }
grep -Eq "assign arr_dout_[0-9]+ = 10'bx{10};" "$W/unknown_addr.v" \
  || { cat "$W/unknown_addr.v"; fail "case 3: unknown memory read was not emitted as unknown data"; }
grep -Eq "arr_data\[3'b[x?]{3}\]" "$W/unknown_addr.v" \
  && { cat "$W/unknown_addr.v"; fail "case 3: emitted an invalid constant unknown array selector"; }
grep -Eq '^assign arr(_dout)?_[0-9]+ = arr_data\[' "$W/unknown_addr.v" \
  && { cat "$W/unknown_addr.v"; fail "case 3: emitted an assignment for a dead memory read pin"; }
"$LHD" compile "$W/unknown_addr.v" --reader slang --top unknown_addr \
  --emit-dir "lg:$W/unknown_lg" --workdir "$W/w_unknown_read" >"$W/unknown_read.log" 2>&1 \
  || { tail -5 "$W/unknown_read.log"; fail "case 3: slang could not re-read unknown-address memory emission"; }
echo "ok: an unknown-address whole-array read emits unknown data and survives slang re-read"

# ---------------------------------------------------------------------------
# 4. A source memory can have an escaped dotted aggregate name. The generated
#    cgen_memory_* wrapper INSTANCE must use a simple identifier: yosys-slang's
#    hierarchy-preserving import embeds instance names in specialized RTLIL
#    module names, and an embedded escaped-id terminator is illegal there. The
#    memory net itself may remain escaped; only the semantically irrelevant
#    instance identifier is sanitized.
# ---------------------------------------------------------------------------
cat > "$W/dotted_mem.sv" <<'EOF'
module dotted_mem(
  input  logic       clock,
  input  logic       we,
  input  logic [1:0] addr,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] \bank.data [0:3];
  always_ff @(posedge clock) begin
    if (we) \bank.data [addr] <= din;
  end
  assign dout = \bank.data [addr];
endmodule
EOF
"$LHD" compile "$W/dotted_mem.sv" --reader slang --top dotted_mem \
  --emit-dir "pyrope:$W/dotted_prp" --workdir "$W/w_dotted_gen" >"$W/dotted_gen.log" 2>&1 \
  || { tail -5 "$W/dotted_gen.log"; fail "case 4: dotted memory did not generate Pyrope"; }
"$LHD" compile "$W/dotted_prp/dotted_mem.prp" --top dotted_mem \
  --emit verilog:"$W/dotted_impl.v" --workdir "$W/w_dotted_impl" >"$W/dotted_impl.log" 2>&1 \
  || { tail -5 "$W/dotted_impl.log"; fail "case 4: dotted memory Pyrope did not emit Verilog"; }
if grep -Eq '^cgen_memory_[^[:space:]]+[[:space:]]+\\[^[:space:]]+ ' "$W/dotted_impl.v"; then
  grep -En '^cgen_memory_[^[:space:]]+[[:space:]]+\\[^[:space:]]+ ' "$W/dotted_impl.v"
  fail "case 4: memory wrapper kept an escaped instance identifier"
fi
"$LHD" compile "$W/dotted_impl.v" --reader yosys-slang --top dotted_mem \
  --emit-dir "lg:$W/dotted_lg" --workdir "$W/w_dotted_read" -- -I tech/rtl >"$W/dotted_read.log" 2>&1 \
  || { tail -5 "$W/dotted_read.log"; fail "case 4: yosys-slang could not read dotted-memory cgen output"; }
echo "ok: dotted memory paths use simple wrapper instance identifiers"

echo "PASS: mem_partsel_write_test"
exit 0
