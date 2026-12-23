#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# End-to-end test for the pass.abc arithmetic bit-blast:
# technology-map a colored combinational arithmetic design (2- and 3-operand
# adders + LT/GT/EQ comparators) to a standard-cell netlist with EACH selectable
# adder architecture, and prove every one equivalent to the original logic with
# `lhd lec` (the graph-native cvc5 engine).
#
#   prp -> lg -> pass color synth
#   pass partition --emit-dir lg:re   (the original-logic twin)
#   pass liberty gensim test.lib --emit-dir lg:models   (cell behavioural models)
#   MAPPER=abc: for adder in rca, cska, cla (+ a non-default block_size):
#       pass abc --set synth.adder=<a> [--set synth.block_size=<n>] -> lg:net
#       lhd lec --impl lg:net --ref lg:re --lib lg:models   (per region)
#   MAPPER=bsyn: the same with its own adder set (rca, prefix, cska)
#
# lec flattens the netlist's blackbox standard-cell `Sub` instances inline by
# resolving them against the `--lib` cell-model library (their name-hash gids
# match), so the cvc5 miter compares the mapped gates against the original
# arithmetic directly — no Verilog round-trip. The adder/comparator math itself
# is also proven against reference arithmetic by the graph-free
# //pass/abc:abc_arith_test unit test.
#
# Hermetic: small vendored Liberty (inou/prp/tests/abc/test.lib), not the PDK.

set -u

# One script, both technology mappers: MAPPER=abc (default) runs `lhd pass abc`
# and MAPPER=bsyn runs `lhd pass bsyn`; lhd/tests/BUILD generates the `_bsyn`
# twin from this same file. The equivalence claims (every mapped region, the
# no---lib control, the constant-operand multiply) hold for both.
MAPPER="${MAPPER:-abc}"
case "$MAPPER" in
  abc | bsyn) ;;
  *)
    echo "FAIL: bad MAPPER=$MAPPER (expected abc|bsyn)" >&2
    exit 1
    ;;
esac

LHD=lhd/lhd
LIB=inou/prp/tests/abc/test.lib
PRP=inou/prp/tests/pyrope/abc_arith.prp
TOP=abc_arith.abc_arith
W="${TEST_TMPDIR:-/tmp/lhd_abc_arith_$$}"
mkdir -p "$W"

fail() { echo "FAIL: $*" >&2; exit 1; }
run() { "$LHD" "$@" -q --result-json "$W/r.json" || fail "$* -> $(cat "$W/r.json" 2>/dev/null)"; }

[ -f "$PRP" ] || fail "missing fixture $PRP"
[ -f "$LIB" ] || fail "missing liberty $LIB"

# Shared once: compile + color, the original-logic twin, the cell models.
run compile "$PRP" --top "$TOP" --emit-dir lg:"$W/lg" --workdir "$W/w1"
run pass color synth --top "$TOP" lg:"$W/lg" --workdir "$W/w2"
run pass partition --top "$TOP" lg:"$W/lg" --emit-dir lg:"$W/re" --workdir "$W/w4"
run pass liberty gensim "$LIB" --emit-dir lg:"$W/models" --workdir "$W/w5"

# The synth-colored design decomposes into region modules -- a def with several
# colors becomes `<def>__c<id>` regions under a wrapper, and a def that is one
# whole region is emitted directly under its own name. Either way, every module
# in the partition twin is mapped by abc and lec-checked against its twin.
REGIONS=$(grep -oE '^graph_io [0-9]+ [A-Za-z0-9_.]+' "$W/re/library.txt" | awk '{print $3}' | sort -u)
[ -n "$REGIONS" ] || fail "no region modules in the partition twin: $(cat "$W/re/library.txt")"

# lec_regions <net_dir> <tag> : prove every region of <net_dir> equivalent to re.
lec_regions() {
  local net="$1" tag="$2" r
  for r in $REGIONS; do
    run lec --set formal.effort=proof --impl lg:"$net" --ref lg:"$W/re" --lib lg:"$W/models" --top "$r" --workdir "$W/wlec_${tag}"
  done
}

# map_and_lec <adder> <bstag> <set-args...>
map_and_lec() {
  local adder="$1" bstag="$2"; shift 2
  local tag="${adder}_${bstag}"
  rm -rf "$W/net_$tag"
  run pass "$MAPPER" --top "$TOP" lg:"$W/lg" --emit-dir lg:"$W/net_$tag" --set synth.liberty="$LIB" "$@" --workdir "$W/wa_$tag"
  # the netlist really is a standard-cell netlist (Sub instances of Liberty cells)
  ls "$W/net_$tag"/graph_* >/dev/null 2>&1 || fail "$tag: no mapped netlist emitted"
  lec_regions "$W/net_$tag" "$tag"
  if [ "$MAPPER" = abc ]; then
    echo "LEC PASS (lhd lec): adder=$adder block_size=$bstag"
  else
    echo "LEC PASS (lhd lec): bsyn $bstag"
  fi
}

if [ "$MAPPER" = abc ]; then
  # Default (rca; block_size ignored). Fully-qualified flag.
  map_and_lec rca default --set synth.adder=rca
  # Carry-skip, auto block_size and an explicit one.
  map_and_lec cska auto --set synth.adder=cska
  map_and_lec cska 4 --set synth.adder=cska --set synth.block_size=4
  # Carry-lookahead, auto and explicit. Also exercise the --set path abbreviation
  # (`--set adder=cla` after `pass <mapper>` resolves to synth.adder).
  map_and_lec cla auto --set adder=cla
  map_and_lec cla 3 --set synth.adder=cla --set synth.block_size=3
  # Fixed Brent-Kung implementation, with every arithmetic trial selector pinned.
  map_and_lec brent fixed --set synth.adder=brent --set synth.multiplier=array --set synth.barrel=log
  NET_CTRL="$W/net_rca_default"
else
  map_and_lec bsyn default
  map_and_lec bsyn rca --set synth.adder=rca
  # The --set path abbreviation resolves to synth.adder.
  map_and_lec bsyn prefix --set adder=prefix
  map_and_lec bsyn cska4 --set synth.adder=cska --set block_size=4
  # An unregistered flag is a usage error (exit 2) naming the flag, with no netlist emitted.
  rm -rf "$W/net_bad"
  rc=0
  "$LHD" pass bsyn --top "$TOP" lg:"$W/lg" --emit-dir lg:"$W/net_bad" --set synth.liberty="$LIB" \
    --set not_a_flag=4 --workdir "$W/wa_bad" -q --result-json "$W/rr.json" 2>/dev/null || rc=$?
  [ "$rc" = 2 ] || fail "bsyn: unknown option exited $rc (expected usage error 2)"
  grep -q "unknown flag 'not_a_flag'" "$W/rr.json" || fail "bsyn: no unknown-flag diagnostic: $(cat "$W/rr.json")"
  [ ! -e "$W/net_bad" ] || fail "bsyn: an unknown option still emitted a netlist"
  NET_CTRL="$W/net_bsyn_default"
fi

# Control: the PROVEN results are load-bearing on the cell models. Without
# --lib, the netlist's blackbox cell `Sub`s are unresolved, so lec must NOT
# prove equivalence (sound Unknown / fail), never a vacuous pass. The impl-only
# box obligations gate the miter to INCONCLUSIVE (an incomplete correspondence
# can neither prove nor refute), which exits 0 unless strict — so run the
# control strict, where any non-Proven outcome is a hard failure exit.
one_region=$(echo "$REGIONS" | head -1)
if "$LHD" lec --set formal.effort=proof --impl lg:"$NET_CTRL" --ref lg:"$W/re" --top "$one_region" \
    --workdir "$W/wlec_nolib" -q --result-json "$W/rn.json" 2>/dev/null; then
  fail "lec proved equivalence with no --lib (unresolved cells must not vacuously pass)"
fi

if [ "$MAPPER" = abc ]; then
  echo "PASS: pass.abc adders (rca/cska/cla) all lhd-lec-equivalent to original arithmetic"
else
  echo "PASS: pass.bsyn adders (default/rca/prefix/cska) all lhd-lec-equivalent to original arithmetic"
fi

# ---------------------------------------------------------------------------
# Constant-operand multiply (const-mult miscompile regression): a Mult fed by a
# bare constant driver (342) used to be read at effective width 1 by the
# bit-blast (constant pins carry no bits attr, so eff_width clamped them),
# collapsing the whole product cone to constant 0 — every mapped output bit a
# _const0_ tie cell, no diagnostic. Oracle: the mapped netlist must LEC-prove
# against the original-logic partition twin (an all-const0 netlist REFUTES).
# No pass color: the whole design folds into the color-0 region, keeping the
# mult inside the bit-blasted cone (synth coloring excludes mult region seeds).
# ---------------------------------------------------------------------------
CPRP=inou/prp/tests/pyrope/abc_constmul.prp
CTOP=abc_constmul.abc_constmul
C="$W/constmul"
mkdir -p "$C"
[ -f "$CPRP" ] || fail "missing fixture $CPRP"
run compile "$CPRP" --top "$CTOP" --emit-dir lg:"$C/lg" --workdir "$C/w1"
# uncolored pass <mapper> warns once (color-0 region) — tolerated by run()'s exit check
run pass "$MAPPER" --top "$CTOP" lg:"$C/lg" --emit-dir lg:"$C/net" --set synth.liberty="$LIB" --workdir "$C/w2"
run pass partition --top "$CTOP" lg:"$C/lg" --emit-dir lg:"$C/re" --workdir "$C/w3"
CREGIONS=$(grep -oE '^graph_io [0-9]+ [A-Za-z0-9_.]+' "$C/re/library.txt" | awk '{print $3}' | sort -u)
[ -n "$CREGIONS" ] || fail "no region modules in the constmul partition twin: $(cat "$C/re/library.txt")"
for r in $CREGIONS; do
  run lec --set formal.effort=proof --impl lg:"$C/net" --ref lg:"$C/re" --lib lg:"$W/models" --top "$r" --workdir "$C/wlec"
done
echo "PASS: pass.$MAPPER constant-operand multiply lhd-lec-equivalent (no const0 collapse)"

# SN multiplier: signed/unsigned rectangles, mixed signs, squaring, constant
# multiplication and a three-factor product, proven after technology mapping.
if [ "$MAPPER" = abc ]; then
  S="$W/sn_mul"
  mkdir -p "$S"
  cat > "$S/sn_mul.prp" <<'PRP'
mod sn_mul(a:S4, b:S5, c:U3) -> (s:S12@[0], u:U12@[0], m:S12@[0], q:S12@[0], k:S12@[0], n:S16@[0]) {
  s = a * b
  u = c * c
  m = a * c
  q = a * a
  k = a * -7
  n = a * b * c
}
PRP
  run compile "$S/sn_mul.prp" --top sn_mul.sn_mul --emit-dir lg:"$S/lg" --workdir "$S/compile"
  run pass abc --top sn_mul.sn_mul lg:"$S/lg" --emit-dir lg:"$S/net" --set synth.liberty="$LIB" \
    --set synth.adder=brent --set synth.multiplier=tdm --set synth.barrel=log --workdir "$S/map"
  run pass partition --top sn_mul.sn_mul lg:"$S/lg" --emit-dir lg:"$S/re" --workdir "$S/partition"
  run lec --set formal.effort=proof --impl lg:"$S/net" --ref lg:"$S/re" --lib lg:"$W/models" --top sn_mul.sn_mul --workdir "$S/lec"
  python3 - "$S/map/qor.json" <<'JSON'
import json, sys
q = json.load(open(sys.argv[1]))
assert q['regions'] and all(r['ware_trials'] == 0 for r in q['regions']), q
JSON
  [ "$?" = 0 ] || fail "SN multiplier unexpectedly ran arithmetic trials"
  echo "PASS: fixed SN multiplier signed/mixed/square/constant/n-ary mapped LEC, zero trials"
fi
