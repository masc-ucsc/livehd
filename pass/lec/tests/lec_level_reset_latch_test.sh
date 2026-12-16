#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A LEVEL-RESET latch mapped onto a reset-less Liberty latch cell.
#
#   always_latch if (rst) g = RV; else if (gclk) g = d;     (gclk: a latch ICG)
#
# lib_cell_prep.lib has no latch with a reset, so both mappers fold the reset
# into the cell's window and data: GATE = !(!gclk & !rst) (rst | gclk) and
# D = d & !rst (RV bit 0) or !(!d & !rst) (RV bit 1), all NAND2/AND2/INV
# cells. The phase schedule matches no gate shape on `rst | gclk` and refused
# the run (REFUTED-unsupported, minion's prim_write_commit_rst_en under usyn).
# lhd lec now splices those latch cells and their window/data cells and lifts
# the reset back onto reset_pin (graph/latch_contract.hpp
# lift_latch_level_resets), the form the RTL side carries natively:
#   * the lg: netlist and its Verilog emission PROVE against the source;
#   * a flipped reset value and a complemented D REFUTE.

set -u

LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD=./bazel-bin/lhd/lhd
[ -x "$LHD" ] || {
  echo "FAIL: could not find the lhd binary in $(pwd)"
  exit 1
}
LIB="$PWD/pass/lec/tests/lib_cell_prep.lib"
[ -f "$LIB" ] || {
  echo "FAIL: missing fixture $LIB"
  exit 1
}
W="${TEST_TMPDIR:-$(mktemp -d)}/lec_level_reset_latch"
mkdir -p "$W"
FAILS="$W/failures"
: >"$FAILS"
bad() {
  echo "FAIL: $*"
  echo "$*" >>"$FAILS"
}

TOP=lrl
cat >"$W/src.v" <<'V'
module lrl(input clk, input rst, input en, input [3:0] d, output [3:0] q);
  logic en_l;
  always_latch if (!clk) en_l = en;
  wire gclk = clk & en_l;
  logic [3:0] g;
  always_latch if (rst) g = 4'b0101; else if (gclk) g = d;
  assign q = g;
endmodule
V
sed "s/4'b0101/4'b0100/" "$W/src.v" >"$W/rv.v"
sed 's/g = d;/g = ~d;/' "$W/src.v" >"$W/notd.v"

"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/Wm" -q >"$W/gensim.log" 2>&1 || {
  echo "FAIL: gensim: $(tail -3 "$W/gensim.log")"
  exit 1
}
for t in rv notd; do
  "$LHD" compile -q --reader slang --top "$TOP" --emit-dir lg:"$W/$t" --workdir "$W/Wc_$t" -- "$W/$t.v" >"$W/c_$t.log" 2>&1 \
    || bad "compile $t: $(tail -3 "$W/c_$t.log")"
done

# lec <dir> <tag> <want: proven|refuted> <lec args...>
lec() {
  local d=$1 tag=$2 want=$3 rc=0 pat code
  shift 3
  "$LHD" lec --set formal.effort=proof "$@" --top "$TOP" --set formal.simfail_run=false --workdir "$d/W_$tag" -q \
    --result-json "$d/$tag.json" >"$d/$tag.log" 2>&1 || rc=$?
  case "$want" in
    proven) pat='"verdict":"proven-(full|bounded)"'; code=0 ;;
    refuted) pat='"verdict":"refuted-cex"'; code=10 ;;
    *) bad "lec(): unknown want '$want'"; return ;;
  esac
  { [ "$rc" -eq "$code" ] && grep -qE "$pat" "$d/$tag.json"; } \
    || bad "$d: $tag is not $want (rc=$rc, want $code): $(head -c 600 "$d/$tag.json")"
}

mapper() {
  local m=$1 d="$W/$1" p=()
  mkdir -p "$d"
  "$LHD" synth --reader slang --top "$TOP" --workdir "$d/W" --emit-dir lg:"$d/net" --emit-dir verilog:"$d/netv" \
    --set synth.mapper="$m" --set synth.liberty="$LIB" -q -- "$W/src.v" >"$d/synth.log" 2>&1 || {
    bad "$m: synth: $(tail -3 "$d/synth.log")"
    return
  }
  cat "$d/netv/"*.v >"$d/net.v"
  [ "$(grep -c '^DLXTPx1 ' "$d/net.v")" -ge 4 ] || bad "$m: g must map onto reset-less DLXTPx1 cells"
  local lib=(--lib lg:"$W/models")
  lec "$d" graph proven --impl lg:"$d/net" --ref lg:"$d/W/synth/lg" "${lib[@]}" &
  p+=($!)
  lec "$d" vnet proven --impl "$d/net.v" --ref lg:"$d/W/synth/lg" "${lib[@]}" &
  p+=($!)
  for t in rv notd; do
    lec "$d" "${t}_lg" refuted --impl lg:"$d/net" --ref lg:"$W/$t" "${lib[@]}" &
    p+=($!)
  done
  wait "${p[@]}"
  grep -q 'lifted the level reset of' "$d/graph.json" || bad "$m graph: no level reset was lifted onto reset_pin"
}

mapper abc &
pa=$!
mapper usyn &
pu=$!
wait "$pa" "$pu"

if [ -s "$FAILS" ]; then
  echo "FAIL: $(wc -l <"$FAILS" | tr -d ' ') check(s) failed"
  exit 1
fi
echo "PASS: ABC and USYN netlists of a level-reset latch on reset-less latch cells PROVE (lg: and Verilog);"
echo "PASS: a flipped reset value and a complemented D REFUTE"
