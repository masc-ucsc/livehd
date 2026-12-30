#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# lhd synth writes an array at a run-time index entry by entry (pass/synth/array_writes.cpp):
#   - no shift and no multiplexer as wide as the array of a module of array_write.sv gets into its netlist, whose area would
#     then exceed the limit given here,
#   - the graph LEC and lgcheck prove each netlist against the source,
#   - both refute the netlist of a design that writes another entry, so the proofs are not vacuous.
set -u

MAPPER="${MAPPER:-abc}"
LHD="${LHD:-lhd/lhd}"
SRC="$PWD/lhd/tests/array_write.sv"
CELLS="$PWD/tech/lhdfake2n/base"
LGCHECK="$PWD/inou/yosys/lgcheck"
YOSYS="$PWD/inou/yosys/yosys2"
W="${TEST_TMPDIR:?}/array_write"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# synth <name> <top> <source>: the netlist with its cells $W/<name>/impl.v
synth() {
  local d="$W/$1"
  mkdir -p "$d"
  "$LHD" synth "$3" --reader slang --top "$2" --set synth.liberty="$CELLS/cells.lib" --set synth.mapper="$MAPPER" --set lhd.jobs=2 --workdir "$d/W" \
    -d array-writes --emit verilog:"$d/net.v" --result-json "$d/r.json" > "$d/synth.log" 2>&1 || fail "$1: synth: $(tail -5 "$d/synth.log")"
  cat "$CELLS/cells.v" "$d/net.v" > "$d/impl.v"
}
# lec <name> <top> <verdict>, lgcheck <name> <top>: the netlist against the source
lec() {
  "$LHD" lec --impl verilog:"$W/$1/impl.v" --ref verilog:"$SRC" --reader slang --top "$2" --set formal.effort=proof --set formal.simfail_run=false \
    --set lhd.jobs=2 --workdir "$W/$1/L" -q --result-json "$W/$1/lec.json" > "$W/$1/lec.log" 2>&1
  grep -q "\"verdict\":\"$3\"" "$W/$1/lec.json" || fail "$1: the LEC does not give $3: $(cat "$W/$1/lec.json")"
}
lgcheck() {
  mkdir -p "$W/$1/G"
  (cd "$W/$1/G" && "$LGCHECK" --yosys "$YOSYS" --implementation "$W/$1/impl.v" --reference "$SRC" --top "$2" --gold_reader slang --gate_reader slang) \
    > "$W/$1/lgcheck.log" 2>&1
}

# The area without the split is, for the mapper that does better: 17.4, 12.2, 22.9, 43.8, 15.5, 40.1 and 9.8.
while read -r top writes limit; do
  synth "$top" "$top" "$SRC"
  grep -qF "\"message\":\"$writes write(s) at a run-time index in 1 module(s)" "$W/$top/synth.log" \
    || fail "$top: expected $writes writes: $(grep array-writes "$W/$top/synth.log")"
  area=$(grep -oE '"area":[0-9.]+' "$W/$top/r.json" | head -1 | cut -d: -f2)
  awk -v a="$area" -v l="$limit" 'BEGIN { exit !(a > 0 && a < l) }' || fail "$top: area $area, not below $limit"
  lec "$top" "$top" proven-full
  lgcheck "$top" "$top" || fail "$top: lgcheck: $(tail -3 "$W/$top/lgcheck.log")"
done << EOF
aw_fields 6 12
aw_ports 12 11
aw_nested 5 14
aw_parts 8 15
aw_case 6 13.5
aw_line 6 12
aw_state 6 9
EOF

sed 's/n\[i\] = d;/n[j] = d;/' "$SRC" > "$W/other_entry.sv"
! cmp -s "$SRC" "$W/other_entry.sv" || fail "the wrong design is the source"
synth wrong aw_fields "$W/other_entry.sv"
lec wrong aw_fields refuted-cex
lgcheck wrong aw_fields
[ $? -eq 1 ] || fail "lgcheck does not refute a write to another entry: $(tail -3 "$W/wrong/lgcheck.log")"

echo "PASS: array writes ($MAPPER)"
