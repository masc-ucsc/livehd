#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# synth.state_sweep: registers nothing observes are deleted from the mapper's private
# copy, registers read in part keep only what is read (a prefix is narrowed, scattered
# bits become single-bit registers named after the source bits), across the instance
# hierarchy; the graph-native LEC proves the mapped netlist against the source. The
# explicit off case maps every register. synth.mapper=bsyn honors the option too.
# synth.merge_registers merges twin registers.
set -u

LHD="${LHD:-lhd/lhd}"
SRC="$PWD/lhd/tests/state_sweep.v"
LIB="$PWD/lhd/tests/abc_arst_q.lib"
W="${TEST_TMPDIR:-/tmp/lhd_state_sweep_$$}"
mkdir -p "$W"
part="${1:-all}"
case "$part" in
  all | registers | compile_sweep | both | flat | bsyn | validation | merge | memory | memory_reset | memory_compile) ;;
  *) echo "FAIL: unknown test part $part" >&2; exit 1 ;;
esac

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

count() { grep -h "$2" "$1" | wc -l | tr -d ' '; }

# Disable the separate flat sweep so it cannot remove state before the pass under test.
synth() { # <tag> <state_sweep> [extra --set ...]
  local d="$W/$1" sweep="$2"
  shift 2
  mkdir -p "$d"
  "$LHD" synth -d pass.abc,pass.bsyn --result-json "$d/r.json" --reader slang --top sweep --workdir "$d/W" --emit-dir lg:"$d/net" \
    --emit-dir verilog:"$d/netv" --set synth.liberty="$LIB" --set synth.flat_sweep=false --set synth.state_sweep="$sweep" "$@" \
    -- "$SRC" > "$d/synth.log" 2>&1 || fail "$1: synth -> $(cat "$d/r.json" 2>/dev/null)"
  cat "$d/netv/"*.v > "$d/net.v"
}

lec() { # <tag>
  "$LHD" lec --set formal.effort=proof --impl lg:"$W/$1/net" --ref lg:"$W/$1/W/synth/lg" --lib lg:"$W/models" --top sweep \
    --workdir "$W/$1/lec" -q --result-json "$W/$1/lec.json" > "$W/$1/lec.log" 2>&1 || fail "$1: LEC -> $(cat "$W/$1/lec.json" 2>/dev/null)"
  python3 - "$W/$1/lec.json" <<'CHECK' || exit 1
import json, sys
lec = json.load(open(sys.argv[1])).get('lec', {})
if lec.get('verdict') != 'proven-full' or lec.get('bounded'):
    raise SystemExit('FAIL: expected an unbounded LEC proof, got {}'.format(lec))
CHECK
}

"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/Wm" -q --result-json "$W/g.json" > "$W/gensim.log" 2>&1 \
  || fail "gensim -> $(cat "$W/g.json")"

OFF=184
ON=99
MEM_SRC="$PWD/lhd/tests/state_sweep_mem.v"

if [ "$part" = all ] || [ "$part" = registers ]; then
# With both sweeps off, every register of the source is mapped (184 bits: 32+32+8 in the child, 16, 64, 32 here).
synth off false
OFF=$(count "$W/off/net.v" '^DFF')
[ "$OFF" = 184 ] || fail "off: expected the 184 register bits of the source, got $OFF"
grep -q '"state-swept"' "$W/off/synth.log" && fail "off: the sweep reported work although it is off"
lec off

# On: the dead counter and the child's `sink` register go, the child's pipe keeps the 14 bits the parent
# reads (low byte, nibble 11:8 and bit 24 through the shifting stages), status keeps 13, taps 8 and the
# shift register all 64 (reading its far end needs every stage).
synth on true
ON=$(count "$W/on/net.v" '^DFF')
[ "$ON" = 99 ] || fail "on: expected 99 register bits, got $ON"
grep -q '"state-swept"' "$W/on/synth.log" || fail "on: the sweep did not report what it removed"
for r in 'lonely' 'sink'; do
  ! grep -q "^DFF[A-Za-z0-9]* \\\\*[A-Za-z0-9_.]*$r" "$W/on/net.v" || fail "on: the unobserved register $r is still mapped"
done
grep -q '^DFF[A-Za-z0-9]* \\.*pipe\[24\] ' "$W/on/net.v" || fail "on: bit 24 of the child's pipe lost its name"
lec on

# The sweep removes the cells behind the registers too: the mapped netlist gets smaller.
CELLS='^[A-Z][A-Za-z0-9]*x[0-9][0-9]* '
[ "$(count "$W/on/net.v" "$CELLS")" -lt "$(count "$W/off/net.v" "$CELLS")" ] || fail "on: the swept netlist is not smaller"

fi

# compile.sweep edits the flat compile graphs, synth.state_sweep the mapper's private copy: they overlap and compose. Alone,
# compile.sweep (no flatten, so no hierarchy to see through) leaves the child's dead bits, which the private-copy sweep takes;
# together, flat or not, the netlist is the same 99 register bits and the LEC proof against the source still holds.
if [ "$part" = all ] || [ "$part" = compile_sweep ]; then
synth csweep false --set compile.sweep=true
CSWEEP=$(count "$W/csweep/net.v" '^DFF')
[ "$CSWEEP" -lt "$OFF" ] && [ "$CSWEEP" -gt "$ON" ] || fail "compile.sweep alone: expected between $ON and $OFF register bits, got $CSWEEP"
lec csweep
fi

if [ "$part" = all ] || [ "$part" = both ]; then
synth both true --set compile.sweep=true
[ "$(count "$W/both/net.v" '^DFF')" = 99 ] || fail "compile.sweep + state_sweep: expected 99 register bits, got $(count "$W/both/net.v" '^DFF')"
lec both
fi

if [ "$part" = all ] || [ "$part" = flat ]; then
synth flat true --set compile.flatten=true --set compile.sweep=true --set compile.unknown_zero=true
[ "$(count "$W/flat/net.v" '^DFF')" = 99 ] || fail "flatten + sweeps: expected 99 register bits, got $(count "$W/flat/net.v" '^DFF')"
lec flat
fi


# The native mapper shares the sweep: its netlist keeps the same registers.
if [ "$part" = all ] || [ "$part" = bsyn ]; then
synth bsyn_off false --set synth.mapper=bsyn
synth bsyn_on true --set synth.mapper=bsyn
[ "$(count "$W/bsyn_off/net.v" '^DFF')" = 184 ] || fail "bsyn off: expected 184 registers, got $(count "$W/bsyn_off/net.v" '^DFF')"
[ "$(count "$W/bsyn_on/net.v" '^DFF')" = 99 ] || fail "bsyn on: expected 99 registers, got $(count "$W/bsyn_on/net.v" '^DFF')"
lec bsyn_on

fi

if [ "$part" = all ] || [ "$part" = validation ]; then

# A misspelt pass-level switch is an error, not a silent "off" that keeps the dead state.
for spelling in synth.state_sweep synth.merge_registers; do
  if "$LHD" synth --result-json "$W/bad.json" --reader slang --top sweep --workdir "$W/bad" --emit verilog:"$W/bad.v" \
    --set synth.mapper=bsyn --set synth.liberty="$LIB" --set "$spelling=maybe" -- "$SRC" > "$W/bad.log" 2>&1; then
    fail "$spelling=maybe was accepted"
  fi
done

fi

if [ "$part" = all ] || [ "$part" = merge ]; then

# synth.merge_registers: twin registers (same clock, enable, reset and D) merge, and the registers fed by
# them merge in turn; a register with another enable stays. 5 x 8 bits become 3 x 8. The twin of a merged
# register has no counterpart left in the netlist, so the LEC proof is a bounded one.
MERGE_SRC="$PWD/lhd/tests/reg_merge.v"
for mode in false true; do
  d="$W/merge_$mode"
  mkdir -p "$d"
  "$LHD" synth -d pass.abc,pass.bsyn --result-json "$d/r.json" --reader slang --top reg_merge --workdir "$d/W" --emit-dir lg:"$d/net" \
    --emit-dir verilog:"$d/netv" --set synth.liberty="$LIB" --set synth.merge_registers="$mode" -- "$MERGE_SRC" > "$d/synth.log" 2>&1 \
    || fail "merge $mode: synth -> $(cat "$d/r.json" 2>/dev/null)"
  cat "$d/netv/"*.v > "$d/net.v"
done
[ "$(count "$W/merge_false/net.v" '^DFF')" = 40 ] || fail "merge off: expected 40 register bits, got $(count "$W/merge_false/net.v" '^DFF')"
[ "$(count "$W/merge_true/net.v" '^DFF')" = 24 ] || fail "merge on: expected 24 register bits, got $(count "$W/merge_true/net.v" '^DFF')"
grep -q '"registers-merged"' "$W/merge_true/synth.log" || fail "merge on: the merge did not report what it did"
"$LHD" lec --set formal.effort=proof --impl lg:"$W/merge_true/net" --ref lg:"$W/merge_true/W/synth/lg" --lib lg:"$W/models" \
  --top reg_merge --workdir "$W/merge_true/lec" -q --result-json "$W/merge_true/lec.json" > "$W/merge_true/lec.log" 2>&1 \
  || fail "merge on: LEC -> $(cat "$W/merge_true/lec.json" 2>/dev/null)"
python3 - "$W/merge_true/lec.json" <<'CHECK' || exit 1
import json, sys
lec = json.load(open(sys.argv[1])).get('lec', {})
if lec.get('verdict') not in ('proven-full', 'proven-bounded') or (lec.get('bounded') and lec.get('bound', 0) < 4):
    raise SystemExit('FAIL: expected a LEC proof of the merged twins, got {}'.format(lec))
CHECK

fi

if [ "$part" = all ] || [ "$part" = memory ]; then

# A lowered memory is registers behind a read mux: with the sweep, the columns no reader looks at go too
# (2 entries x 16 bits -> the 8 bits of the byte read), with both mappers. The removed columns have no counterpart
# left to pair, so the LEC proof is a bounded one.
for mapper in abc bsyn; do
  for mode in false true; do
    d="$W/mem_${mapper}_$mode"
    mkdir -p "$d"
    "$LHD" synth -d pass.abc,pass.bsyn --result-json "$d/r.json" --reader slang --top sweep_mem --workdir "$d/W" --emit-dir lg:"$d/net" \
      --emit-dir verilog:"$d/netv" --set synth.mapper="$mapper" --set synth.liberty="$LIB" --set synth.memory=flops \
      --set synth.state_sweep="$mode" -- "$MEM_SRC" > "$d/synth.log" 2>&1 || fail "mem $mapper $mode: synth -> $(cat "$d/r.json" 2>/dev/null)"
    cat "$d/netv/"*.v > "$d/net.v"
  done
  off="$W/mem_${mapper}_false"
  on="$W/mem_${mapper}_true"
  [ "$(count "$off/net.v" '^DFF')" = 32 ] || fail "mem $mapper off: expected 32 register bits, got $(count "$off/net.v" '^DFF')"
  [ "$(count "$on/net.v" '^DFF')" = 16 ] || fail "mem $mapper on: expected 16 register bits, got $(count "$on/net.v" '^DFF')"
  grep -q '"state-swept-memory"' "$on/synth.log" || fail "mem $mapper on: the sweep of the lowered memory did not report"
  "$LHD" lec --set formal.effort=proof --impl lg:"$on/net" --ref lg:"$on/W/synth/lg" --lib lg:"$W/models" --top sweep_mem \
    --workdir "$on/lec" -q --result-json "$on/lec.json" > "$on/lec.log" 2>&1 || fail "mem $mapper on: LEC -> $(cat "$on/lec.json" 2>/dev/null)"
  python3 - "$on/lec.json" <<'CHECK' || exit 1
import json, sys
lec = json.load(open(sys.argv[1])).get('lec', {})
if lec.get('verdict') not in ('proven-full', 'proven-bounded') or (lec.get('bounded') and lec.get('bound', 0) < 4):
    raise SystemExit('FAIL: expected a LEC proof of the narrowed memory, got {}'.format(lec))
CHECK
done

fi

if [ "$part" = all ] || [ "$part" = memory_reset ]; then

# Constant bits in the middle of the words of a memory with a reset: the registers are pieces of a word, and the reset value
# of each has to come from its place in the word. 4 of 8 words x 6 of 10 bits stay.
for mapper in abc bsyn; do
  d="$W/reset_$mapper"
  mkdir -p "$d"
  "$LHD" synth --result-json "$d/r.json" --reader slang --top reset_mem --workdir "$d/W" --emit-dir lg:"$d/net" --emit-dir verilog:"$d/netv" \
    --set synth.mapper="$mapper" --set synth.liberty="$LIB" --set synth.memory=flops -- "$MEM_SRC" > "$d/synth.log" 2>&1 \
    || fail "reset $mapper: synth -> $(cat "$d/r.json" 2>/dev/null)"
  cat "$d/netv/"*.v > "$d/net.v"
  [ "$(count "$d/net.v" '^DFF')" = 24 ] || fail "reset $mapper: expected 24 register bits, got $(count "$d/net.v" '^DFF')"
  "$LHD" lec --set formal.effort=proof --impl lg:"$d/net" --ref lg:"$d/W/synth/lg" --lib lg:"$W/models" --top reset_mem \
    --workdir "$d/lec" -q --result-json "$d/lec.json" > "$d/lec.log" 2>&1 || fail "reset $mapper: LEC -> $(cat "$d/lec.json" 2>/dev/null)"
  python3 - "$d/lec.json" <<'CHECK' || exit 1
import json, sys
lec = json.load(open(sys.argv[1])).get('lec', {})
if lec.get('verdict') not in ('proven-full', 'proven-bounded') or (lec.get('bounded') and lec.get('bound', 0) < 4):
    raise SystemExit('FAIL: expected a LEC proof of the memory with constant bits, got {}'.format(lec))
CHECK
done

fi

if [ "$part" = all ] || [ "$part" = memory_compile ]; then

# The lowered memory exists only after the compile step: compile.sweep cannot see its unread columns, the private-copy sweep can.
d="$W/mem_both"
mkdir -p "$d"
"$LHD" synth --result-json "$d/r.json" --reader slang --top sweep_mem --workdir "$d/W" --emit-dir lg:"$d/net" \
  --emit-dir verilog:"$d/netv" --set synth.mapper=abc --set synth.liberty="$LIB" --set synth.memory=flops --set compile.flatten=true \
  --set compile.sweep=true --set synth.state_sweep=true -- "$MEM_SRC" > "$d/synth.log" 2>&1 \
  || fail "mem both: synth -> $(cat "$d/r.json" 2>/dev/null)"
cat "$d/netv/"*.v > "$d/net.v"
[ "$(count "$d/net.v" '^DFF')" = 16 ] || fail "mem both: expected 16 register bits, got $(count "$d/net.v" '^DFF')"

fi

echo "PASS: synth.state_sweep drops unobserved registers and register bits, proven against the source"
