#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# lhd synth gives the x of a net with several writers the value that maps best (pass/synth/unknown_choice.cpp):
#   - the nets of unknown_choice.sv and .prp take the data of a writer, a mux of the writers, the complement of the low
#     side or 0, and no other x of the design counts as one,
#   - the graph LEC proves each netlist against the source and against the saved lg:, which keeps the x,
#   - a register that another x would hide stays, and a signed input extends an unsigned output with zeros,
#   - it refutes the netlist of a design that reads one writer where two drive the net, so the proof is not vacuous.
set -u

MAPPER="${MAPPER:-abc}"
LHD="${LHD:-lhd/lhd}"
SRC="$PWD/lhd/tests/unknown_choice.sv"
PRP="$PWD/lhd/tests/unknown_choice.prp"
LIB="$PWD/tech/lhdfake2n/base/cells.lib"
W="${TEST_TMPDIR:?}/unknown_choice"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/Wm" -q > "$W/gensim.log" 2>&1 || fail "gensim: $(cat "$W/gensim.log")"

# synth <name> <top> <source> [option...]: the netlist lg:$W/<name>/net and the saved source lg:$W/<name>/W/synth/lg
synth() {
  local d="$W/$1" top="$2" src="$3"
  shift 3
  mkdir -p "$d"
  "$LHD" synth "$src" "$@" --top "$top" --set synth.liberty="$LIB" --set synth.mapper="$MAPPER" --set lhd.jobs=2 --workdir "$d/W" \
    -d unknown-choice --emit-dir lg:"$d/net" --emit verilog:"$d/net.v" --result-json "$d/r.json" > "$d/synth.log" 2>&1 \
    || fail "$d: synth: $(tail -5 "$d/synth.log")"
}
# lec <impl> <ref> <top> <dir> <verdict> [option...]
lec() {
  local impl="$1" ref="$2" top="$3" d="$4" verdict="$5"
  shift 5
  "$LHD" lec --impl "$impl" --ref "$ref" "$@" --lib lg:"$W/models" --top "$top" --set formal.effort=proof --set formal.simfail_run=false \
    --workdir "$d" -q --result-json "$d.json" > "$d.log" 2>&1
  grep -q "\"verdict\":\"$verdict\"" "$d.json" || fail "$impl against $ref is not $verdict: $(cat "$d.json")"
}
# check <name> <top> <source> <choices> [option...]
check() {
  local d="$W/$1" top="$2" src="$3" choices="$4"
  shift 4
  synth "$(basename "$d")" "$top" "$src" "$@"
  grep -qF "$choices" "$d/synth.log" || fail "$top: expected '$choices': $(grep unknown-choice "$d/synth.log")"
  ! grep -qE "'s?b[01]*[x?]" "$d/net.v" || fail "$top: the netlist holds an x"
  "$LHD" compile lg:"$d/W/synth/lg" --top "$top" --emit verilog:"$d/saved.v" --workdir "$d/Wsaved" -q > "$d/saved.log" 2>&1 \
    || fail "$top: the saved lg: $(cat "$d/saved.log")"
  grep -qE "& \(9'sb0x{8}\)" "$d/saved.v" || fail "$top: the saved lg: lost the x of a net"
  lec lg:"$d/net" lg:"$d/W/synth/lg" "$top" "$d/lec_saved" proven-full
  lec lg:"$d/net" "$src" "$top" "$d/lec_source" proven-full "$@"
}

check sv unknown_choice "$SRC" \
  "11 shared net(s): 2 read 0 where unknown, 2 the data of a writer, 6 a mux of the writers, 1 the complement of the low side" --reader slang
check prp unknown_choice_prp "$PRP" \
  "1 shared net(s): 0 read 0 where unknown, 0 the data of a writer, 1 a mux of the writers, 0 the complement of the low side"

for top in unknown_beside_register signed_input; do
  synth "$top" "$top" "$SRC" --reader slang
  lec lg:"$W/$top/net" lg:"$W/$top/W/synth/lg" "$top" "$W/$top/lec_saved" proven-full
done

sed 's/assign y = one .*/assign y = a;/' "$SRC" > "$W/one_writer.sv"
! cmp -s "$SRC" "$W/one_writer.sv" || fail "the wrong design is the source"
synth wrong unknown_choice "$W/one_writer.sv" --reader slang
lec lg:"$W/wrong/net" lg:"$W/sv/W/synth/lg" unknown_choice "$W/wrong/lec_saved" refuted-cex
lec lg:"$W/wrong/net" "$SRC" unknown_choice "$W/wrong/lec_source" refuted-cex --reader slang

echo "PASS: unknown choice ($MAPPER)"
