#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# synth.state_sweep (synth.flat_sweep off, the default): constant register bits, and what follows from them, cross instance
# boundaries. `stage` instances register a flit whose upper 30 bits are 0, `thru` passes it on, `wmux` selects between two.
# With the sweep the design maps to fewer gates than without it, and the graph-native LEC proves the netlist against the
# compiled source without a bound.
set -u

LHD="${LHD:-lhd/lhd}"
SRC="$PWD/lhd/tests/synth_const_bits.v"
LIB="$PWD/lhd/tests/abc_arst_q.lib"
W="${TEST_TMPDIR:-/tmp/lhd_synth_const_bits_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

synth() {  # synth <dir> <state_sweep>
  "$LHD" synth --result-json "$W/$1.json" --reader slang --top synth_const_bits --workdir "$W/$1" \
    --emit-dir lg:"$W/$1.net" --emit-dir verilog:"$W/$1.netv" --set synth.mapper=abc --set synth.liberty="$LIB" \
    --set synth.state_sweep="$2" -- "$SRC" > "$W/$1.log" 2>&1 || fail "synth $1 -> $(cat "$W/$1.json" 2>/dev/null)"
}
synth on true
synth off false

python3 - "$W/on.json" "$W/off.json" <<'CHECK' || exit 1
import json, sys
def gates(path):
    total = json.load(open(path))['qor']['abc']['total']
    return total.get('gates', total.get('cells'))
on, off = gates(sys.argv[1]), gates(sys.argv[2])
if on is None or off is None or not on < off:
    raise SystemExit('FAIL: expected fewer gates with the state sweep, got on={} off={}'.format(on, off))
print('gates on={} off={}'.format(on, off))
CHECK

"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/Wm" -q --result-json "$W/g.json" > "$W/gensim.log" 2>&1 \
  || fail "gensim -> $(cat "$W/g.json")"
"$LHD" lec --set formal.effort=proof --impl lg:"$W/on.net" --ref lg:"$W/on/synth/lg" --lib lg:"$W/models" --top synth_const_bits \
  --workdir "$W/lec" -q --result-json "$W/lec.json" > "$W/lec.log" 2>&1 || fail "LEC -> $(cat "$W/lec.json" 2>/dev/null)"
python3 - "$W/lec.json" <<'CHECK' || exit 1
import json, sys
lec = json.load(open(sys.argv[1])).get('lec', {})
if lec.get('verdict') != 'proven-full' or lec.get('bounded'):
    raise SystemExit('FAIL: expected an unbounded LEC proof, got {}'.format(lec))
CHECK
echo PASS
