#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Bit facts across a module boundary (pass/synth/bit_facts.cpp): the boundary of a lowered
# memory hides from the mapper what the parent knows about a value.
#
#   mem: two read ports that each observe a narrow window of the word. The bits no reader
#      observes are cleared at the memory module's output, so the read mux of those bits is not built.
#   lanes: a write-masked memory (two partial writes of one entry). The write-enable lane vector
#      of each port reaches the lowered module as its one condition bit.
#   shared: two write ports sharing one enable cell (the parent's cell is dropped once).
# The mapped netlist is LEC-equivalent to the source through the graph-native and the Verilog engines.
set -u

LHD="${LHD:-lhd/lhd}"
LIB=inou/prp/tests/abc/test.lib
SRC=lhd/tests/abc_zero_bits.sv
W="${TEST_TMPDIR:-/tmp/lhd_abc_zero_bits_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}
[ -f "$LIB" ] || fail "missing liberty $LIB"
[ -f "$SRC" ] || fail "missing fixture $SRC"

cells() {  # cells <netlist-dir>: standard-cell instance lines over the whole emitted directory
  cat "$1"/*.v | grep -c "^\s*\(NAND2x1\|NOR2x1\|INVx1\|XOR2x1\|BUFx1\) "
}

# map_design <dir> <top> [extra pass.abc --set ...]: compile, color, tech-map, emit the netlist Verilog.
map_design() {
  local d="$1" top="$2"
  shift 2
  mkdir -p "$d"
  local r="$d/r.json"
  run() { "$LHD" "$@" -q --result-json "$r" || fail "$* -> $(cat "$r" 2>/dev/null)"; }
  "$LHD" compile "$SRC" --reader slang --top "$top" --emit-dir lg:"$d/lg" --workdir "$d/w1" -q --result-json "$r" \
      || fail "compile $top -> $(cat "$r" 2>/dev/null)"
  run pass color synth --top "$top.$top" lg:"$d/lg" --workdir "$d/w2"
  run pass abc --top "$top.$top" lg:"$d/lg" --emit-dir lg:"$d/net" --set synth.liberty="$LIB" \
      --emit diagnostics:"$d/diag.jsonl" --workdir "$d/w3" "$@"
  cp "$r" "$d/abc.json"
  run compile lg:"$d/net" --top "$top.$top" --emit-dir verilog:"$d/netv" --workdir "$d/w6"
}

# lec_both <dir> <top>: the mapped netlist against the source logic (pass partition) with gensim cell models.
lec_both() {
  local d="$1" top="$2"
  local r="$d/r.json"
  run() { "$LHD" "$@" -q --result-json "$r" || fail "$* -> $(cat "$r" 2>/dev/null)"; }
  run pass partition --top "$top.$top" lg:"$d/lg" --emit-dir lg:"$d/re" --workdir "$d/w4"
  run pass liberty gensim "$LIB" --emit-dir lg:"$d/models" --workdir "$d/w5"
  run compile lg:"$d/models" --emit-dir verilog:"$d/modelsv" --workdir "$d/w7"
  run compile lg:"$d/re" --top "$top.$top" --emit-dir verilog:"$d/rev" --workdir "$d/w8"
  cat "$d/netv/"*.v "$d/modelsv/"*.v > "$d/impl.v"
  cat "$d/rev/"*.v > "$d/ref.v"
  "$LHD" lec --set formal.effort=proof --impl lg:"$d/net" --ref lg:"$d/re" --lib lg:"$d/models" --top "$top.$top" \
      --workdir "$d/wc5" -q --result-json "$d/lec_graph.json" &
  local graph_pid=$!
  "$LHD" lec --set formal.effort=proof --impl verilog:"$d/impl.v" --ref verilog:"$d/ref.v" --top "$top" \
      --workdir "$d/wc" -q --result-json "$d/lec_verilog.json" &
  local verilog_pid=$!
  wait "$graph_pid" || fail "$top: graph LEC failed: $(cat "$d/lec_graph.json" 2>/dev/null)"
  grep -qE '"verdict":"proven-(full|bounded)"' "$d/lec_graph.json" \
    || fail "$top: graph LEC did not prove the mapped netlist: $(grep -o '"lec":{[^}]*}' "$d/lec_graph.json")"
  wait "$verilog_pid" || fail "$top: Verilog LEC failed: $(cat "$d/lec_verilog.json" 2>/dev/null)"
  ! grep -q '"verdict":"refuted-' "$d/lec_verilog.json" || fail "$top: Verilog LEC REFUTED the mapped netlist"
}

# Each regression target owns one independent optimization claim. A direct
# invocation still checks all cases, with synthesis serialized as before.
selected="${ZERO_BITS_CASE:-all}"
case "$selected" in all|mem|lanes|shared) ;; *) fail "unknown ZERO_BITS_CASE: $selected" ;; esac
for claim in mem lanes shared; do
  [ "$selected" = all ] || [ "$selected" = "$claim" ] || continue
  top="zb_$claim"
  map_design "$W/$claim" "$top" --set synth.memory=flops
  n=$(cells "$W/$claim/netv")
  [ "$n" -gt 0 ] || fail "$top: no mapped cells"
  # Upper bounds on the cells: building the unobserved read bits or a product per lane exceeds them.
  case "$claim" in
    mem) limit=700 ;;
    lanes) limit=910 ;;
    shared) limit=1000000 ;;
  esac
  [ "$n" -le "$limit" ] || fail "$top: $n cells, expected at most $limit"
  lec_both "$W/$claim" "$top"
  echo "PASS: $top maps to $n cells, graph/Verilog LEC-equivalent"
done
