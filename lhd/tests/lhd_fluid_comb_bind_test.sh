#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# `fluid p = f(…)` with a comb f is `fluid stage[1] p = f(…)` (owner ruling
# 2026-12-02): the bound name is the output of one fluid flop. The two spellings
# must give the same Verilog, and that Verilog holds p's fluid flop.

set -u

LHD=lhd/lhd
SRC=lhd/tests/fluid_comb_bind.prp
W="${TEST_TMPDIR:-/tmp/lhd_fluid_comb_bind_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

sed -e 's/fluid p = inc(a)/fluid stage[1] p = inc(a)/' "$SRC" >"$W/explicit.prp"
cmp -s "$SRC" "$W/explicit.prp" && fail "the explicit-stage edit did not apply"
cp "$SRC" "$W/bind.prp"
"$LHD" compile "$W/bind.prp" --top top --emit verilog:"$W/bind.v" --workdir "$W/wb" -q 2>"$W/b.err" \
  || fail "compile of the comb binding failed: $(cat "$W/b.err")"
"$LHD" compile "$W/explicit.prp" --top top --emit verilog:"$W/explicit.v" --workdir "$W/we" -q 2>"$W/e.err" \
  || fail "compile of the explicit stage failed: $(cat "$W/e.err")"
grep -q "p_shadow_valid" "$W/bind.v" || fail "\`fluid p = inc(a)\` has no fluid flop for p"
diff <(sed 's/bind//g' "$W/bind.v") <(sed 's/explicit//g' "$W/explicit.v") >"$W/diff.txt" \
  || fail "the comb binding differs from fluid stage[1]: $(head -20 "$W/diff.txt")"

# A comb defined in another file is not converted yet: the binding is an error
# (fluid-bind-not-fluid), never a silent p without a fluid flop.
printf 'pub comb inc(a:U8) -> (r:U8) { wrap r = a + 1 }\n' >"$W/lib.prp"
sed -e 's/^comb inc.*$/const inc = import("lib.inc")/' "$SRC" >"$W/imp.prp"
grep -q 'import("lib.inc")' "$W/imp.prp" || fail "the import edit did not apply"
if "$LHD" compile "$W/lib.prp" "$W/imp.prp" --top top --emit verilog:"$W/imp.v" --workdir "$W/wi" >"$W/imp.log" 2>&1; then
  fail "an imported comb bound with fluid compiled without a fluid flop"
fi
grep -q "fluid-bind-not-fluid" "$W/imp.log" || fail "the imported comb gave no fluid-bind-not-fluid: $(tail -5 "$W/imp.log")"

echo "PASS: lhd_fluid_comb_bind_test"
