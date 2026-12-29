#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# The count rules of pass.aegraph (pass/aegraph/rules/count.cpp) on the spellings Verilog uses (aegraph_count.v):
#  - every rule of the group fires on its spelling,
#  - LEC proves the result equal to a compile with every rule off, and refutes a version with one wrong count,
#  - sums that would not gain from it (aegraph_kept) are left as written.

set -u

LHD=lhd/lhd
SRC=lhd/tests/aegraph_count.v
W="${TEST_TMPDIR:-/tmp/lhd_aegraph_count_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

OFF=compile.aegraph.rules_disable=group:arith+group:div+group:mask+group:mux+group:shift+group:count

compile() {  # compile <tag> <top> <k=v> [slang options ...]
  local tag=$1 top=$2 set=$3
  shift 3
  "$LHD" compile "$SRC" --top "$top" --set lhd.incremental=false --set lhd.stats=true --set "$set" -d aegraph-rule \
    --emit-dir lg:"$W/$tag/lg" --workdir "$W/$tag/w" -- "$@" >"$W/$tag.log" 2>&1 \
    || fail "$tag: compile failed: $(tail -c 800 "$W/$tag.log")"
}

lec() {  # lec <ref tag> <expected exit code>
  "$LHD" lec --ref lg:"$W/$1/lg" --impl lg:"$W/on/lg" --top aegraph_count --set lhd.incremental=false \
    --set formal.effort=proof --workdir "$W/lec_$1" --result-json "$W/lec_$1.json" >"$W/lec_$1.log" 2>&1
  local rc=$?
  [ "$rc" -eq "$2" ] || fail "lec against '$1': rc=$rc, expected $2: $(tail -c 800 "$W/lec_$1.log")"
}

applied() { grep -Eq "aegraph-rule $2 .*applied=[1-9]" "$W/$1.log"; }

compile on aegraph_count compile.aegraph.rules_disable= -GN=16 &
compile off aegraph_count "$OFF" -GN=16 &
compile wrong aegraph_count "$OFF" -GN=16 -DWRONG=1 &
compile kept aegraph_kept compile.aegraph.rules_disable= &
for job in $(jobs -p); do wait "$job" || exit 1; done

RULES="guarded_sum popcount_sum popcount_fields popcount_below_two popcount_is_one popcount_one_of first_one_index"
for rule in $RULES cmp_mux_consts; do
  applied on "$rule" || fail "$rule never fired on its spelling: $(grep -o "aegraph-rule $rule .*extracted=[0-9]*" "$W/on.log")"
  ! applied off "$rule" || fail "$rule fired with its group off"
done
for rule in $RULES; do
  ! grep -Eq "aegraph-rule $rule .*extracted=[1-9]" "$W/kept.log" || fail "$rule: its form was taken for a sum that does not gain from it"
done
! applied kept guarded_sum || fail "guarded_sum rewrote a sum of digits or the enable of a register"

lec off 0 &
lec wrong 10 &
for job in $(jobs -p); do wait "$job" || exit 1; done
grep -q "PROVEN-full" "$W/lec_off.log" || fail "the rules' result is not proven: $(grep '^lec:' "$W/lec_off.log")"
grep -q "REFUTED" "$W/lec_wrong.log" || fail "the wrong count is not refuted: $(grep '^lec:' "$W/lec_wrong.log")"

echo "PASS: every count rule fires on its spelling, keeps the design, and leaves the other sums alone"
