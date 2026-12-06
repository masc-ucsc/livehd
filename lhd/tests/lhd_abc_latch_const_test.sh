#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Latches whose reset, enable or data is constant (lhd/tests/abc_latch_const.v; the constants
# arrive through instance tie-offs) are simplified before mapping
# (pass/synth/region_blast.cpp rewrite_unplaceable_latches, run by prepare_design):
#   reset always asserted -> the reset value; reset never asserted -> a plain latch cell;
#   enable always open -> a buffer or rst ? initial : din; enable never open -> the reset /
#   power-on value, or a latch on the reset that loads a variable reset value; constant data
#   equal to the reset value -> that constant.
# No latch may stay native (no latch-native diagnostic, no always_latch in the netlist), the
# constant outputs must be constants, the latch cells must be exactly the expected plain and
# reset cells, and the netlist must be equivalent to the source RTL: lgcheck (yosys, source vs
# netlist with the gensim cell models) on both tops, the graph LEC on the active-high top.
# The graph LEC is not run on latch_const_ctrl_n: pass/lec/encode.cpp reads a CONSTANT reset pin
# as the asserted predicate and ignores negreset, so it misreads a specialized active-low reset
# held high (lgcheck against the source RTL is the oracle there). A broken twin (one constant
# output changed) must refute, so the lgcheck verdict is not vacuous.
set -u

MAPPER="${MAPPER:-abc}"
LHD="${LHD:-lhd/lhd}"
LGCHECK="$PWD/inou/yosys/lgcheck"
YOSYS="$PWD/inou/yosys/yosys2"
SRC="$PWD/lhd/tests/abc_latch_const.v"
LIB="$PWD/lhd/tests/abc_latch_q.lib"
W="${TEST_TMPDIR:-/tmp/lhd_abc_latch_const_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}
[ -x "$LGCHECK" ] || fail "missing lgcheck ($LGCHECK)"

# lgcheck <impl.v> <ref.v> <top> <dir> <bmc steps>: proven|refuted|inconclusive|error
lgcheck() {
  mkdir -p "$4"
  (cd "$4" && LGCHECK_BMC_STEPS="$5" "$LGCHECK" --yosys "$YOSYS" --implementation "$1" --reference "$2" --top "$3" \
    --gold_reader slang --gate_reader slang > lgcheck.log 2>&1)
  case $? in
    0) echo proven ;;
    1) echo refuted ;;
    2) echo inconclusive ;;
    *) echo error ;;
  esac
}

"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --emit verilog:"$W/models.v" --workdir "$W/Wm" -q \
  --result-json "$W/g.json" > "$W/gensim.log" 2>&1 || fail "gensim -> $(cat "$W/g.json")"

FIVE="{1'b0,1'b1,1'b0,1'b1}"
# check <top> <graph-lec: prove|skip> <expected DLXTPx1> <expected DLRTPx1+DLSTPx1> <constant outputs...>
check() {
  local top="$1" glec="$2" plain="$3" reset="$4"
  shift 4
  local d="$W/$top"
  mkdir -p "$d"
  "$LHD" synth --result-json "$d/r.json" --workdir "$d/W" --emit-dir lg:"$d/net" --emit-dir verilog:"$d/netv" \
    --set synth.flat_sweep=false --set synth.mapper="$MAPPER" --set synth.liberty="$LIB" --reader slang --top "$top" \
    -- "$SRC" > "$d/synth.log" 2>&1 || fail "$top: synth -> $(cat "$d/r.json" 2>/dev/null)"
  ! grep -q '"latch-native"' "$d/synth.log" || fail "$top: a latch stayed native: $(grep -o '"message":"[^"]*kept native[^"]*"' "$d/synth.log" | head -1)"
  cat "$d/netv/"*.v > "$d/net.v"
  ! grep -q 'always_latch' "$d/net.v" || fail "$top: native latch in the netlist"
  local o
  for o in "$@"; do
    grep -qF "assign $o = $FIVE;" "$d/net.v" || fail "$top: $o is not the constant 5: $(grep "assign $o " "$d/net.v")"
  done
  local n_plain n_reset
  n_plain=$(grep -cE '^DLXTPx1 ' "$d/net.v")
  n_reset=$(grep -cE '^DL[RS]TPx1 ' "$d/net.v")
  [ "$n_plain" = "$plain" ] || fail "$top: $n_plain plain latch cells, expected $plain"
  [ "$n_reset" = "$reset" ] || fail "$top: $n_reset reset latch cells, expected $reset"
  if [ "$glec" = prove ]; then
    "$LHD" lec --set formal.effort=proof --impl lg:"$d/net" --ref lg:"$d/W/synth/lg" --lib lg:"$W/models" --top "$top" \
      --workdir "$d/Wlec" -q --result-json "$d/lec.json" > "$d/lec.log" 2>&1
    grep -qE '"verdict":"proven-(full|bounded)"' "$d/lec.json" || fail "$top: graph LEC did not prove: $(cat "$d/lec.json")"
  fi
  { cat "$d/net.v"; echo; cat "$W/models.v"; } > "$d/impl.v"
  { cat "$SRC"; echo; cat "$W/models.v"; } > "$d/ref.v"
  local v
  v="$(lgcheck "$d/impl.v" "$d/ref.v" "$top" "$d/lgc" 8)"
  [ "$v" = proven ] || fail "$top: lgcheck on the netlist: $v ($(tail -3 "$d/lgc/lgcheck.log"))"
  # Broken twin: the first constant output reads 4 instead of 5.
  sed "s/assign $1 = $FIVE;/assign $1 = 4'd4;/" "$d/impl.v" > "$d/broken.v"
  ! cmp -s "$d/impl.v" "$d/broken.v" || fail "$top: the broken twin is identical"
  v="$(lgcheck "$d/broken.v" "$d/ref.v" "$top" "$d/lgc_broken" 4)"
  [ "$v" = refuted ] || fail "$top: the broken twin was not refuted: $v"
}

# u_off and u_shutv become plain latch cells (8), u_keep keeps its clear/preset cells (4).
check latch_const_ctrl prove 8 4 q_on q_shut q_dc
grep -q 'assign q_onv = r;' "$W/latch_const_ctrl/net.v" || fail "q_onv is not the wire r"
# u_noff becomes a plain latch cell (4).
check latch_const_ctrl_n skip 4 0 q_non q_nshut
echo PASS
