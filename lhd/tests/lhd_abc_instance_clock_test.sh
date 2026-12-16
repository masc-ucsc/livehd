#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A register clocked by the OUTPUT OF A MODULE INSTANCE (NVDLA's `slcg` clock-gate wrapper, whose output clocks a
# sibling block's registers once that block is flattened into the parent) maps to a Liberty DFF. The instance holds
# state, so synthesis coloring never puts it in the register's region: its clock arrives on a region input, which is an
# admissible clock source whatever synth.clock.derived says. (A clock made by logic inside the region needs
# synth.clock.derived; lhd_abc_icg_test's OR-flavour gate covers it on and off.) A native flop is not a physical cell,
# so the placer would refuse the whole design.
#
# Fixture lhd/tests/abc_instance_clock.v: two instances of a flop-based clock gate (negedge-sampled enable ANDed with
# the clock) whose outputs clock two plain registers of the parent. Checked on the hermetic test.lib, with
# synth.clock.derived on and off:
#   - no derived-clock-native diagnostic, no native `always @` in the netlist, every bit of `ra` and `rb` one DFF;
#   - the independent yosys checker (lgcheck, original RTL vs the Verilog netlist, gensim models appended to both
#     sides) does not refute (its bounded check cannot close two clocks derived from instance outputs: inconclusive);
#   - broken twins of the source must refute: a changed data function and a swapped clock instance (the latter is what
#     a mis-wired clock pin looks like).
set -u

LHD="${LHD:-lhd/lhd}"
LGCHECK="$PWD/inou/yosys/lgcheck"
YOSYS="$PWD/inou/yosys/yosys2"
SRC="$PWD/lhd/tests/abc_instance_clock.v"
LIB="$PWD/inou/prp/tests/abc/test.lib"
TOP=abc_instance_clock
W="${TEST_TMPDIR:-/tmp/lhd_abc_instance_clock_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}
[ -f "$SRC" ] || fail "missing fixture $SRC"
[ -f "$LIB" ] || fail "missing liberty $LIB"
[ -x "$LGCHECK" ] || fail "missing lgcheck ($LGCHECK)"

# lgcheck <impl.v> <ref.v> <dir>: prints proven|refuted|inconclusive|error.
lgcheck() {
  mkdir -p "$3"
  (cd "$3" && LGCHECK_BMC_STEPS=8 "$LGCHECK" --yosys "$YOSYS" --implementation "$1" --reference "$2" --top "$TOP" \
    --gold_reader slang --gate_reader slang > lgcheck.log 2>&1)
  case $? in
    0) echo proven ;;
    1) echo refuted ;;
    2) echo inconclusive ;;
    *) echo error ;;
  esac
}

# Keep the clock-generating instances intact so the clock is an instance output.
# The gate is smaller than the reuse threshold (pass.color.reuse_min_ge, default 64 GE): pin reuse on.
for derived in false true; do
  D="$W/$derived"
  mkdir -p "$D"
  "$LHD" synth --result-json "$D/r.json" --reader slang --top "$TOP" --workdir "$D/W" --emit-dir verilog:"$D/netv" \
    --set synth.flat_sweep=false --set synth.mapper=abc --set synth.liberty="$LIB" --set "synth.clock.derived=$derived" \
    --set pass.color.reuse_min_ge=0 -- "$SRC" > "$D/synth.log" 2>&1 || fail "derived=$derived: synth -> $(cat "$D/r.json" 2>/dev/null)"
  cat "$D/netv/"*.v > "$D/net.v"
  grep -q '^abc_ic_gate ga(' "$D/net.v" && grep -q '^abc_ic_gate gb(' "$D/net.v" || fail "derived=$derived: the gate instances are gone"
  ! grep -q '"derived-clock-native"' "$D/synth.log" \
    || fail "derived=$derived: a register clocked by an instance output stayed native: $(grep -o '"derived-clock-native[^}]*' "$D/synth.log" | head -1)"
  ! grep -q 'always @' "$D/net.v" || fail "derived=$derived: native state survived: $(grep 'always @' "$D/net.v")"
  for bit in 'ra\[0\]' 'ra\[1\]' 'ra\[2\]' 'ra\[3\]' 'rb\[0\]' 'rb\[1\]' 'rb\[2\]' 'rb\[3\]'; do
    [ "$(grep -c "^DFFx1 \\\\$bit " "$D/net.v")" = 1 ] || fail "derived=$derived: $bit is not one DFF"
  done
done

"$LHD" pass liberty gensim "$LIB" --emit verilog:"$D/models.v" --workdir "$D/Wm" -q --result-json "$D/g.json" > "$D/gensim.log" 2>&1 \
  || fail "gensim -> $(cat "$D/g.json")"
{ cat "$D/net.v"; echo; cat "$D/models.v"; } > "$D/impl.v"
{ cat "$SRC"; echo; cat "$D/models.v"; } > "$D/ref.v"
v="$(lgcheck "$D/impl.v" "$D/ref.v" "$D/lgc")"
case "$v" in
  proven | inconclusive) ;;
  *) fail "lgcheck on the Verilog netlist: $v ($(tail -3 "$D/lgc/lgcheck.log"))" ;;
esac

neg() {
  local what="$1" expr="$2" d="$D/neg_$1"
  mkdir -p "$d"
  sed "$expr" "$SRC" > "$d/src.v"
  cmp -s "$SRC" "$d/src.v" && fail "$what: the broken twin changed nothing"
  { cat "$d/src.v"; echo; cat "$D/models.v"; } > "$d/ref.v"
  v="$(lgcheck "$D/impl.v" "$d/ref.v" "$d/lgc")"
  [ "$v" = refuted ] || fail "$what: broken twin was not refuted: $v"
}
neg data "s/d1 ^ 4'd5/d1 ^ 4'd4/"
neg clock_swap "s/posedge gclk_b/posedge gclk_a/"

echo "PASS: registers clocked by instance outputs map to DFF cells wired to the instance's clock net"
