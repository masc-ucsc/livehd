#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# synth.clock.gate (on by default under `lhd synth`; graph/clock_gate.hpp): registers whose enables share a conjunct move behind one clock gate, and the
# user's own cascaded gates collapse. Each claim is checked end to end with the graph-native LEC (cvc5, proof effort) of the
# MAPPED netlist against the source, with the Liberty's integrated clock-gate cell (abc_icg_q.lib: DLCLKPx1):
#   1. clock_gate_share.v: at 8 bits each word gets its complete write predicate. At 16 bits only the two reset
#      words qualify together, sharing en_a | rst and keeping en_b / en_c on D. Both shapes must prove.
#   2. clock_gate_min_bits above the register width infers nothing.
#   3. clock_gate_chain.prp: a cascade of user gates (c2 below c1 with `a & b` against `a`, c3 below c1 with `a` again) collapses
#      to two gates on the clock, and the collapsed netlist PROVES (the cascade itself does not: pass.lec recognizes an inline
#      ICG only on an input clock).
#   4. ABC and USYN both infer ICGs for words that appear only after memory lowering.
#   5. clock_gate_tokens.prp: the token valids are register enables. The two payload stages of a pipe called under
#      `if start` (one flop each, loading under `start` and under its one-bit chain) and an empty register's payload (loading
#      on a valid write) each get a gate beside the accumulator's: 4 gates over 58 bits, where the one depth-2 payload flop of
#      the pipe used to shift every cycle and was never gated (2 gates over 40 bits). The mapped netlist PROVES.
# An independent event simulator agrees on random stimulus (LHD_EXTERNAL_SIM=1, iverilog).
set -u
LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD=./bazel-bin/lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_clock_gate_$$}"
mkdir -p "$W"
LIB=lhd/tests/abc_icg_q.lib
SHARE=lhd/tests/clock_gate_share.v
CHAIN=lhd/tests/clock_gate_chain.prp
fail() { echo "FAIL: $*" >&2; exit 1; }

"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/Wm" >"$W/gensim.log" 2>&1 || fail "gensim: $(tail -3 "$W/gensim.log")"

# synth <tag> <input> <top> [--set ...]: leaves $W/net_<tag>, $W/<tag>/synth/lg and $W/<tag>.log
synth() {
  local tag=$1 in=$2 top=$3
  shift 3
  local reader=()
  case "$in" in *.v) reader=(--reader slang) ;; esac
  "$LHD" synth -d pass.abc,pass.usyn "$in" ${reader[@]+"${reader[@]}"} --top "$top" --workdir "$W/$tag" --set synth.liberty="$LIB" --set synth.timing=false \
    --set lhd.incremental=false --set synth.clock.report=true "$@" --emit-dir lg:"$W/net_$tag" >"$W/$tag.log" 2>&1 || fail "$tag: synth failed: $(tail -5 "$W/$tag.log")"
}
check_share() {
  # A tied-open ICG passes sequential LEC with the entire enable left on D.
  # Check every mapped control and fanout as well as the functional proof.
  python3 - "$W/$1/synth/pcrs_clock_structure.json" "$2" <<'PY' || fail "$1: unexpected mapped gate controls"
import json
import sys
from pathlib import Path

report = json.loads(Path(sys.argv[1]).read_text())
functions = report["gating_functions"]
assert report["flop_clock_pins"] == 32 and not report["unresolved_clock_pins"], report
for f in functions:
    assert f["root"] == "clk" and len(f["gates"]) == 1, f
    assert f["enable"]["kind"] == "wire", f
pins = {f["enable"]["pin"] for f in functions}
if sys.argv[2] == "shared":
    shared, = functions
    assert shared["flop_clock_pins"] == 16 and not pins.intersection({"rst", "en_a", "en_b", "en_c"}), shared
elif sys.argv[2] == "off":
    assert not functions, functions
else:
    assert len(pins) == len(functions) == 4 and all(f["flop_clock_pins"] == 8 for f in functions), functions
    if sys.argv[2] == "memory":
        assert all("_blasted" in state["region"] for state in report["mapped_state"]), report
    else:
        assert {"en_a", "en_c"} <= pins and not pins.intersection({"rst", "en_b"}), functions
PY
}
prove() {  # prove <tag> <top>
  "$LHD" lec --impl lg:"$W/net_$1" --ref lg:"$W/$1/synth/lg" --lib lg:"$W/models" --top "$2.$2" --set formal.effort=proof \
    --set formal.work_budget=120 --workdir "$W/lec_$1" --result-json "$W/lec_$1.json" >"$W/lec_$1.log" 2>&1
  grep -q '"verdict": *"proven-full"' "$W/lec_$1.json" || fail "$1: the mapped netlist did not PROVE: $(cat "$W/lec_$1.json")"
}

# ---- 1. shared enables become gates ------------------------------------------------------------------------------------------
synth off "$SHARE" clock_gate_share --set synth.clock.gate=false
grep -q "clock gating inferred" "$W/off.log" && fail "synth.clock.gate=false must infer nothing"
check_share off off
prove off clock_gate_share
for mapper in abc usyn; do
  tag="on_$mapper"
  synth "$tag" "$SHARE" clock_gate_share --set "synth.mapper=$mapper" --set synth.clock.gate_min_bits=8
  grep -q "clock gating inferred 4 gate(s) over 4 register(s) (32 bit(s); 4 enable(s) absorbed)" "$W/$tag.log" || fail "$tag: expected four complete enables"
  grep -q "spelled 4 clock gate(s)" "$W/$tag.log" || fail "$tag: the four gates must reach the mapper as clk & latch"
  check_share "$tag" full
  prove "$tag" clock_gate_share
  tag="shared_$mapper"
  synth "$tag" "$SHARE" clock_gate_share --set "synth.mapper=$mapper" --set synth.clock.gate_min_bits=16
  grep -q "clock gating inferred 1 gate(s) over 2 register(s) (16 bit(s); 0 enable(s) absorbed)" "$W/$tag.log" || fail "$tag: missing common factor"
  check_share "$tag" shared
  prove "$tag" clock_gate_share
done
echo "ok: complete enables and shared factors, mapped netlists proven"

# ---- 2. the minimum bits -----------------------------------------------------------------------------------------------------
synth big "$SHARE" clock_gate_share --set synth.clock.gate=true --set synth.clock.gate_min_bits=64
grep -q "clock gating inferred [1-9]" "$W/big.log" && fail "clock_gate_min_bits=64 must infer nothing"
echo "ok: clock_gate_min_bits"

# The default counts bits across a shared enable. Two 2-bit words qualify together, a separate 3-bit word does not.
cat >"$W/gate_min.v" <<'RTL'
module gate_min(input clk, load, small_load, input [6:0] d, output reg [1:0] lo, hi, output reg [2:0] other);
  always @(posedge clk) begin
    if (load) lo <= d[1:0];
    if (load) hi <= d[3:2]; else hi <= hi;
    if (small_load) other <= d[6:4];
  end
endmodule
RTL
for mapper in abc usyn; do
  tag="minimum_$mapper"
  synth "$tag" "$W/gate_min.v" gate_min --set "synth.mapper=$mapper"
  python3 - "$W/$tag/synth/pcrs_clock_structure.json" <<'PY' || fail "$mapper: expected one shared four-bit gate"
import json
import sys
from pathlib import Path

report = json.loads(Path(sys.argv[1]).read_text())
gate, = report["gating_functions"]
assert report["flop_clock_pins"] == 7 and gate["flop_clock_pins"] == 4, report
assert len(gate["gates"]) == 1 and gate["enable"]["pin"] == "load", gate
PY
  prove "$tag" gate_min
done
echo "ok: default four-bit threshold and shared enable"

# Nested holds can survive folding as a direct Q, a masked Q, or Q AND
# a mux of masks. Check both the absence of feedback and the mapped ICGs.
cat >"$W/nested.v" <<'RTL'
module nested(input clk, rst, a, b, c, d, input [7:0] x, y, output reg [7:0] q, r);
  reg [7:0] tq, tr;
  always @* begin
    tq = 0;
    tr = 0;
    if (a) begin
      if (!b) begin
        if (c) tq = x; else tq = q;
        if (d) tr = r;
      end else if (c) begin
        tq = q;
        tr = r;
      end
    end else begin
      if (!d) tq = y;
      if (c) tr = x; else if (d) tr = y;
    end
  end
  always @(posedge clk) begin
    if (rst) begin q <= 0; r <= 0; end
    else begin q <= tq; r <= tr; end
  end
endmodule
RTL
cat >"$W/nested_ref.v" <<'RTL'
module nested(input clk, rst, a, b, c, d, input [7:0] x, y, output reg [7:0] q, r);
  always @(posedge clk) begin
    if (rst) begin q <= 0; r <= 0; end
    else begin
      if (!(a && (b == c))) q <= a ? (c ? x : 0) : (d ? 0 : y);
      if (!(a && (b ? c : d))) r <= a ? 0 : (c ? x : (d ? y : 0));
    end
  end
endmodule
RTL
"$LHD" compile "$W/nested_ref.v" --reader slang --top nested --emit-dir lg:"$W/ref_nested" --workdir "$W/golden" >"$W/golden.log" 2>&1 || fail "nested reference"
for mapper in abc usyn; do
  tag="nested_$mapper"
  synth "$tag" "$W/nested.v" nested --set "synth.mapper=$mapper"
  "$LHD" tool cat lg:"$W/$tag/synth/lg" >"$W/$tag.graph" || fail "$tag: graph dump"
  python3 - "$W/$tag.graph" "$W/$tag/synth/pcrs_clock_structure.json" <<'PY' || fail "$tag: residual feedback or missing gates"
import json
import sys
from pathlib import Path

edges = [json.loads(line) for line in Path(sys.argv[1]).read_text().splitlines()]
assert sorted(e["to"] for e in edges if e.get("from", "").startswith("flop_")) == ["$q", "$r"]
gates = json.loads(Path(sys.argv[2]).read_text())["gating_functions"]
assert len(gates) == 2 and all(g["enable"]["kind"] == "wire" and g["flop_clock_pins"] == 8 for g in gates), gates
PY
  "$LHD" lec --impl lg:"$W/net_$tag" --ref lg:"$W/ref_nested" --lib lg:"$W/models" --top nested --set formal.effort=proof \
    --workdir "$W/lec_$tag" --result-json "$W/lec_$tag.json" >"$W/lec_$tag.log" 2>&1 || fail "$tag: nested LEC"
  grep -q '"verdict": *"proven-full"' "$W/lec_$tag.json" || fail "$tag: nested hold proof"
done
echo "ok: nested feedback removed and mapped gates proven against explicit enables"

# Priority expressions with implicit holds, a hold before a lower priority
# write, and arithmetic conversions both outside and inside the decision tree.
cat >"$W/priority.sv" <<'RTL'
module warp(input clk, load, a, b, c, d, e, input [7:0] x, y, z, output logic [7:0] q, r, s, t);
  always_ff @(posedge clk) begin
    q <= a && b ? x : c ? y + 1 : d ? z : e ? 0 : q;
    if (load) r <= a && b ? y : c ? x : d ? z + 1 : e ? y : r;
    if (a && b) t <= x;
    else if (load) t <= c ? y + 1 : d ? z : e ? y : t;
    if (load) begin
      if (a && b) s <= 0;
      else s <= c ? 1 : d ? s : e ? 0 : s;
    end
  end
endmodule
RTL
cat >"$W/priority_ref.sv" <<'RTL'
module warp(input clk, load, a, b, c, d, e, input [7:0] x, y, z, output logic [7:0] q, r, s, t);
  always_ff @(posedge clk) begin
    if ((a && b) || c || d || e) q <= a && b ? x : c ? y + 1 : d ? z : 0;
    if (load && ((a && b) || c || d || e)) r <= a && b ? y : c ? x : d ? z + 1 : y;
    if ((a && b) || (load && (c || d || e))) t <= a && b ? x : c ? y + 1 : d ? z : y;
    if (load && ((a && b) || c || (!d && e))) s <= !(a && b) && c;
  end
endmodule
RTL
"$LHD" compile "$W/priority_ref.sv" --top warp --emit-dir lg:"$W/ref_priority" --workdir "$W/gold_priority" >"$W/gold_priority.log" 2>&1 || fail "priority reference"
for mapper in abc usyn bsyn; do
  tag="priority_$mapper"
  synth "$tag" "$W/priority.sv" warp --set "synth.mapper=$mapper"
  "$LHD" tool cat --max 0 lg:"$W/$tag/synth/lg" >"$W/$tag.graph" || fail "$tag: graph dump"
  python3 - "$W/$tag.graph" "$W/$tag/synth/pcrs_clock_structure.json" <<'PY' || fail "$tag: priority holds or clocks"
import json
import sys
from pathlib import Path

edges = [json.loads(line) for line in Path(sys.argv[1]).read_text().splitlines()]
assert sorted(e["to"] for e in edges if e.get("from", "").startswith("flop_")) == ["$q", "$r", "$s", "$t"]
# s needs only one bit after constant reduction, below the default threshold.
gates = json.loads(Path(sys.argv[2]).read_text())["gating_functions"]
assert len(gates) == 3 and all(g["enable"]["kind"] == "wire" and g["flop_clock_pins"] == 8 for g in gates), gates
PY
  "$LHD" lec --impl lg:"$W/net_$tag" --ref lg:"$W/ref_priority" --lib lg:"$W/models" --top warp --set formal.effort=proof \
    --workdir "$W/lec_$tag" --result-json "$W/lec_$tag.json" >"$W/lec_$tag.log" 2>&1 || fail "$tag: priority LEC"
  grep -q '"verdict": *"proven-full"' "$W/lec_$tag.json" || fail "$tag: priority proof"
done
echo "ok: priority holds extracted and mapped gates proven against explicit enables"

# Same hold a && (b == c), opposite nesting order. Neither word alone
# meets the 32-bit threshold. A single gate must feed the entire tree.
cat >"$W/bank.v" <<'RTL'
module bank(input clk, rst, a, b, c, input [39:0] d, output reg [19:0] q, r);
  reg [19:0] tq, tr;
  always @* begin
    tq = 0;
    tr = 0;
    if (a) begin
      if (b) begin
        if (c) tq = q;
      end else begin
        if (c) tq = d[19:0]; else tq = q;
      end
      if (c) begin
        if (b) tr = r; else tr = d[39:20];
      end else if (!b) tr = r;
    end
  end
  always @(posedge clk)
    if (rst) begin q <= 0; r <= 0; end
    else begin q <= tq; r <= tr; end
endmodule
RTL
cat >"$W/bank_ref.v" <<'RTL'
module bank(input clk, rst, a, b, c, input [39:0] d, output reg [19:0] q, r);
  always @(posedge clk)
    if (rst) {r,q} <= 0;
    else if (!(a && (b == c))) {r,q} <= a && !b && c ? d : 0;
endmodule
RTL
"$LHD" compile "$W/bank_ref.v" --top bank --emit-dir lg:"$W/ref_bank" --workdir "$W/gold_bank" >"$W/gold_bank.log" 2>&1 || fail "bank reference"
for mapper in abc usyn bsyn; do
  tag="bank_$mapper"
  synth "$tag" "$W/bank.v" bank --set "synth.mapper=$mapper" --set synth.clock.gate_min_bits=32 --set synth.fanout.audit=true
  python3 - "$W/$tag/synth" <<'PY' || fail "$tag: expected clk -> one gate -> two buffers -> 40 flops"
import json
import sys
from pathlib import Path

root = Path(sys.argv[1])
group, = json.loads((root / "pcrs_clock_structure.json").read_text())["gating_functions"]
assert len(group["gates"]) == 1 and group["flop_clock_pins"] == 40 and group["enable"]["kind"] == "wire", group
nets = [n for n in json.loads((root / "fanout.json").read_text())["nets"] if n["role"] == "clock"]
clk, = [n for n in nets if n["kind"] == "input"]
gate, = [n for n in nets if n["kind"] == "icg"]
buffers = [n for n in nets if n["kind"] == "buffer"]
assert clk["loads"] == 1 and clk["sinks"][0]["pin"] == gate["driver"].rsplit(".", 1)[0] + ".CLK", clk
leaves = [n for n in buffers if all(s["clock"] for s in n["sinks"])]
assert [n["loads"] for n in leaves] == [20] * 2, buffers
# The gate drives the leaves itself or through one stem.
pins = {n["driver"].rsplit(".", 1)[0] + ".A" for n in leaves}
stem = [n for n in buffers if n not in leaves]
if stem:
    assert len(stem) == 1 and {s["pin"] for s in stem[0]["sinks"]} == pins, buffers
    pins = {stem[0]["driver"].rsplit(".", 1)[0] + ".A"}
assert {s["pin"] for s in gate["sinks"]} == pins, gate
PY
  "$LHD" lec --impl lg:"$W/net_$tag" --ref lg:"$W/ref_bank" --lib lg:"$W/models" --top bank --set formal.effort=proof \
    --workdir "$W/lec_$tag" --result-json "$W/lec_$tag.json" >"$W/lec_$tag.log" 2>&1 || fail "$tag: bank LEC"
  grep -q '"verdict": *"proven-full"' "$W/lec_$tag.json" || fail "$tag: bank proof"
done

# Keep the gate and its loads in one region so the ICG drive ladder sees all
# 40 sinks. With the tree disabled the larger cell must still be selected.
cat >"$W/local_gate.v" <<'RTL'
module local_gate(input clk, en, input [39:0] d, output reg [39:0] q);
  reg en_l;
  always @* if (!clk) en_l <= en;
  wire gclk = clk & en_l;
  always @(posedge gclk) q <= d;
endmodule
RTL
"$LHD" compile "$W/local_gate.v" --top local_gate --emit-dir lg:"$W/local_lg" --workdir "$W/local_c" >"$W/local_c.log" 2>&1 || fail "local ICG"
for cap in 0 4 12; do
  tag=local_$cap
  "$LHD" pass usyn lg:"$W/local_lg" --top local_gate --set synth.liberty="$LIB" --set synth.clock.icg_fanout="$cap" \
    --emit-dir verilog:"$W/v_$tag" --workdir "$W/$tag" >"$W/$tag.log" 2>&1 || fail "$tag: local mapping"
  case $cap in
    0) cell=DLCLKPx2; count=0 ;;
    4) cell=DLCLKPx1; count=13 ;;  # 10 leaf buffers, 3 at the root
    12) cell=DLCLKPx1; count=4 ;;
  esac
  grep -q "^$cell " "$W/v_$tag/local_gate.v" || fail "$tag: expected $cell"
  [ "$(grep -c '^BUFx1 ' "$W/v_$tag/local_gate.v")" = "$count" ] || fail "$tag: expected $count buffers"
done
echo "ok: equivalent enables share a proven gate, sized for the buffered output"

# ---- 3. a cascade of user gates collapses ------------------------------------------------------------------------------------
synth chain "$CHAIN" cg_chain
grep -q "collapsed 2 gate(s)" "$W/chain.log" || fail "the cascade must collapse by 2 gates: $(grep -h 'clock gating' "$W/chain.log" | head -2)"
grep -q "spelled 2 clock gate(s)" "$W/chain.log" || fail "two gates must remain: $(grep -h 'spelled' "$W/chain.log")"
prove chain cg_chain
echo "ok: the cascade collapses to two gates and proves"

# ---- 4. flop banks that appear only during memory lowering -------------------------------------------------------------------
cat >"$W/mem_gate.v" <<'RTL'
module mem_gate(input clk, we, input [1:0] wa, ra, input [7:0] d, output [7:0] q);
  reg [7:0] mem [0:3];
  always @(posedge clk) if (we) mem[wa] <= d;
  assign q = mem[ra];
endmodule
RTL
for mapper in abc usyn; do
  tag="memory_$mapper"
  synth "$tag" "$W/mem_gate.v" mem_gate --set "synth.mapper=$mapper" --set synth.memory=flops
  grep -q "lowered memories: clock gating inferred 4 gate(s)" "$W/$tag.log" || fail "$tag: missing late inference"
  check_share "$tag" memory
  prove "$tag" mem_gate
  for control in gate=false gate_min_bits=64 data_input=we; do
    tag="memory_${mapper}_$control"
    synth "$tag" "$W/mem_gate.v" mem_gate --set "synth.mapper=$mapper" --set synth.memory=flops --set "synth.clock.$control"
    check_share "$tag" off
  done
done
echo "ok: memory word enables reach the ICGs, mapped netlists proven"

# ---- 5. token valids as enables ---------------------------------------------------------------------------------
synth tokens lhd/tests/clock_gate_tokens.prp cg_tokens --set synth.clock.gate=true --set synth.clock.gate_min_bits=8
grep -q "clock gating inferred 4 gate(s) over 4 register(s) (58 bit(s); 4 enable(s) absorbed)" "$W/tokens.log" \
  || fail "tokens: expected 4 gates over 58 bits: $(grep -h 'clock gating' "$W/tokens.log" | head -2)"
grep -q "spelled 4 clock gate(s)" "$W/tokens.log" || fail "tokens: four gates must reach the mapper: $(grep -h 'spelled' "$W/tokens.log")"
prove tokens cg_tokens
echo "ok: token valids gate the payload stages and the empty register"

# Reject malformed and overflowing thresholds consistently in both mapper entry points.
for mapper in abc usyn; do
  for option in clock.gate_min_bits clock.gate_depth; do
    for value in 0 -1 4294967296 999999999999999999999999 2junk; do
      tag="invalid_${mapper}_${option}_${value}"
      if "$LHD" pass "$mapper" lg:"$W/on_abc/synth/lg" --top clock_gate_share \
          --set synth.liberty="$LIB" --set "synth.$option=$value" \
          --workdir "$W/$tag" >"$W/$tag.log" 2>&1; then
        fail "$mapper accepted $option=$value"
      fi
      grep -qE 'positive 32-bit whole number|expects a non-negative integer' "$W/$tag.log" || fail "missing threshold diagnostic: $(tail -3 "$W/$tag.log")"
    done
  done
done

# ---- optional independent oracle ---------------------------------------------------------------------------------------------
if [ -n "${LHD_EXTERNAL_SIM:-}" ]; then
  command -v iverilog >/dev/null 2>&1 && command -v vvp >/dev/null 2>&1 || fail "LHD_EXTERNAL_SIM is set but iverilog/vvp are not on PATH"
  "$LHD" pass liberty gensim "$LIB" --emit verilog:"$W/models.v" --workdir "$W/Wm2" >/dev/null 2>&1 || fail "gensim verilog"
  "$LHD" compile lg:"$W/net_on_abc" --top clock_gate_share --emit-dir verilog:"$W/nv" --workdir "$W/Wnv" >/dev/null 2>&1 || fail "netlist verilog"
  cat >"$W/tb.v" <<'TB'
`timescale 1ns/1ps
module tb;
  reg clk = 0, rst = 0, en_a = 0, en_b = 0, en_c = 0;
  reg [7:0] d = 0;
  wire [7:0] g0, g1, g2, g3, n0, n1, n2, n3;
  clock_gate_share gold (.clk(clk), .rst(rst), .en_a(en_a), .en_b(en_b), .en_c(en_c), .d(d), .q0(g0), .q1(g1), .q2(g2), .q3(g3));
  clock_gate_share_net dut (.clk(clk), .rst(rst), .en_a(en_a), .en_b(en_b), .en_c(en_c), .d(d), .q0(n0), .q1(n1), .q2(n2), .q3(n3));
  integer i, errors = 0;
  always #5 clk = ~clk;
  initial begin
    rst = 1; en_a = 1; en_b = 1; en_c = 1; d = 8'h11;
    repeat (3) @(negedge clk);
    rst = 0;
    for (i = 0; i < 4000; i = i + 1) begin
      @(negedge clk);
      rst = ($urandom % 16) == 0; en_a = $urandom; en_b = $urandom; en_c = $urandom; d = $urandom;
      @(posedge clk); #2;
      if ({g0,g1,g2,g3} !== {n0,n1,n2,n3}) errors = errors + 1;
    end
    $display("ERRORS=%0d", errors);
    $finish;
  end
endmodule
TB
  { cat "$SHARE"; for f in "$W"/nv/*.v; do
      if [ "$(basename "$f")" = clock_gate_share.v ]; then sed 's/^module clock_gate_share(/module clock_gate_share_net(/' "$f"; else cat "$f"; fi
    done; cat "$W/models.v"; } >"$W/all.v"
  iverilog -g2012 -o "$W/sim" "$W/tb.v" "$W/all.v" >/dev/null 2>&1 || fail "iverilog compile"
  vvp "$W/sim" | grep -q "ERRORS=0" || fail "the gated netlist disagrees with the source in iverilog"
  echo "ok: iverilog agrees"
else
  echo "note: external-simulator leg skipped (set LHD_EXTERNAL_SIM=1)"
fi
echo "PASS: synth.clock.gate infers gates from shared enables, collapses user cascades, and proves"
