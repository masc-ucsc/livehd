#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# Synthesis fanout control before the trees (pass/synth/README.md "Fanout buffering and placement"):
#   1. synth.fanout.replicate=3 copies the Q-critical register `sel` (64 loads) three times, for both mappers, and
#      the mapped netlist is LEC-proven against the source (LEC pairs each replica with the register it copies).
#   2. The default (0) adds no replica.
#   3. A net read by four regions splits synth.fanout.max: each reading region keeps a share of 4 (-d fanout-share),
#      and the netlist is LEC-proven.
set -euo pipefail
LHD="${LHD:-lhd/lhd}"
REP="$PWD/lhd/tests/synth_fanout_replicate.v"
SHARE="$PWD/lhd/tests/synth_fanout_share.v"
LIB="$PWD/lhd/tests/abc_arst_q.lib"
W="${TEST_TMPDIR:-/tmp/lhd_synth_fanout_split_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

"$LHD" pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/Wm" -q --result-json "$W/g.json" >"$W/gensim.log" 2>&1 \
  || fail "gensim -> $(cat "$W/g.json")"

proven() { # json
  python3 - "$1" <<'CHECK'
import json, sys
lec = json.load(open(sys.argv[1])).get('lec', {})
if lec.get('verdict') != 'proven-full' or lec.get('bounded'):
    raise SystemExit('FAIL: expected an unbounded LEC proof, got {}'.format(lec))
CHECK
}

for mapper in abc usyn; do
  "$LHD" synth "$REP" --top fany --result-json "$W/r_$mapper.json" --workdir "$W/W_$mapper" --emit-dir lg:"$W/net_$mapper" \
    --set synth.mapper=$mapper --set synth.liberty="$LIB" --set synth.stop_arith=true --set synth.fanout.replicate=3 \
    -d fanout-replicate >"$W/rep_$mapper.log" 2>&1 || fail "$mapper replicate synth -> $(cat "$W/r_$mapper.json" 2>/dev/null)"
  grep -q "register 'sel' .*: replicate" "$W/rep_$mapper.log" || fail "$mapper: sel was not judged Q-critical: $(grep -i replic "$W/rep_$mapper.log")"
  grep -q "1 replicated with 3 cop(ies)" "$W/rep_$mapper.log" || fail "$mapper: no 3 replicas: $(grep -i replic "$W/rep_$mapper.log")"
  "$LHD" lec --set formal.effort=proof --impl lg:"$W/net_$mapper" --ref verilog:"$REP" --lib lg:"$W/models" --top fany \
    --workdir "$W/lec_$mapper" -q --result-json "$W/lec_$mapper.json" >"$W/lec_$mapper.log" 2>&1 || fail "$mapper LEC -> $(cat "$W/lec_$mapper.json" 2>/dev/null)"
  proven "$W/lec_$mapper.json" || exit 1
  echo "PASS: $mapper replicates sel three times, LEC-proven"
done

"$LHD" synth "$REP" --top fany --result-json "$W/r_off.json" --workdir "$W/W_off" --emit-dir verilog:"$W/v_off" \
  --set synth.liberty="$LIB" --set synth.stop_arith=true >"$W/off.log" 2>&1 || fail "default synth -> $(cat "$W/r_off.json" 2>/dev/null)"
! grep -q "__rep" "$W/v_off/"*.v || fail "the default (synth.fanout.replicate=0) replicated a register"
echo "PASS: no replica by default"

"$LHD" synth "$SHARE" --top fanw --result-json "$W/r_share.json" --workdir "$W/W_share" --emit-dir lg:"$W/net_share" \
  --set synth.mapper=abc --set synth.liberty="$LIB" --set synth.stop_cmp=true --set synth.stop_arith=true -d fanout-share >"$W/share.log" 2>&1 \
  || fail "share synth -> $(cat "$W/r_share.json" 2>/dev/null)"
n=$(grep -c "keep this share of max_fanout 16 (i=input, o=output): i[0-9]*:4," "$W/share.log" || true)
[ "$n" = 4 ] || fail "expected four reading regions with a share of 4, got $n: $(grep fanout-share "$W/share.log")"
"$LHD" lec --set formal.effort=proof --impl lg:"$W/net_share" --ref verilog:"$SHARE" --lib lg:"$W/models" --top fanw \
  --workdir "$W/lec_share" -q --result-json "$W/lec_share.json" >"$W/lec_share.log" 2>&1 || fail "share LEC -> $(cat "$W/lec_share.json" 2>/dev/null)"
proven "$W/lec_share.json" || exit 1
echo "PASS: a net read by four regions keeps a share of 4 in each, LEC-proven"
echo PASS
