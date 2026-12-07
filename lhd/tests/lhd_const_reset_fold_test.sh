#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# A constant reset is folded at compile (pass/cprop fold_constant_resets, user ruling
# 2026-12-06), polarity applied: asserted = (reset != 0) XOR negreset. The fixture
# (lhd/tests/const_reset_fold.v) ties every flavour of reset off through an instance port, so
# the specialized copies carry reset_pin=<const> next to negreset. A specialized active-low reset
# tied high used to compile to a reset that always fires (cgen read the constant without its
# polarity).
# Checks: no emitted module keeps a reset test, the asserted constant resets are the constant 5,
# the asserted synchronous load of a signal is a register on r, and the compiled Verilog is
# equivalent to the source: graph LEC (proof) and lgcheck (yosys).
set -u

LHD="${LHD:-lhd/lhd}"
LGCHECK="$PWD/inou/yosys/lgcheck"
YOSYS="$PWD/inou/yosys/yosys2"
SRC="$PWD/lhd/tests/const_reset_fold.v"
W="${TEST_TMPDIR:-/tmp/lhd_const_reset_fold_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}
[ -x "$LGCHECK" ] || fail "missing lgcheck ($LGCHECK)"

"$LHD" compile --reader slang --top ff_top --emit-dir verilog:"$W/v" --result-json "$W/c.json" -- "$SRC" > "$W/c.log" 2>&1 \
  || fail "compile -> $(cat "$W/c.json")"
cat "$W/v/"*.v > "$W/impl.v"
! grep -qE '^ *if \(' "$W/impl.v" || fail "a constant reset survived compile: $(grep -E '^ *if \(' "$W/impl.v" | head -3)"
FIVE="assign q = {1'b0,1'b1,1'b0,1'b1};"
n=$(grep -cF "$FIVE" "$W/impl.v")
[ "$n" = 4 ] || fail "$n registers folded to their reset value 5, expected 4 (ua0 ub0 uc0 ue0)"
grep -q '___next_q = r;' "$W/impl.v" || fail "uv0 (asserted synchronous reset loading r) is not a register on r"

"$LHD" lec --set formal.effort=proof --impl verilog:"$W/impl.v" --ref verilog:"$SRC" --top ff_top --reader slang \
  --workdir "$W/Wlec" -q --result-json "$W/lec.json" > "$W/lec.log" 2>&1
grep -qE '"verdict":"proven-(full|bounded)"' "$W/lec.json" || fail "graph LEC did not prove: $(cat "$W/lec.json")"

mkdir -p "$W/lgc"
(cd "$W/lgc" && LGCHECK_BMC_STEPS=8 "$LGCHECK" --yosys "$YOSYS" --implementation "$W/impl.v" --reference "$SRC" --top ff_top \
  --gold_reader slang --gate_reader slang > lgcheck.log 2>&1) || fail "lgcheck did not prove: $(tail -3 "$W/lgc/lgcheck.log")"
echo PASS
