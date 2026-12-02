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

# A comb imported from the unit that defines it converts the same way, bound by
# name (`const inc = import("lib.inc")`) or through the unit (`lib.inc(a)`).
printf 'pub comb inc(a:U8) -> (r:U8) { wrap r = a + 1 }\n' >"$W/lib.prp"
sed -e 's/^comb inc.*$/const inc = import("lib.inc")/' "$SRC" >"$W/imp.prp"
grep -q 'import("lib.inc")' "$W/imp.prp" || fail "the import edit did not apply"
"$LHD" compile "$W/lib.prp" "$W/imp.prp" --top top --emit verilog:"$W/imp.v" --workdir "$W/wi" -q >"$W/imp.log" 2>&1 \
  || fail "an imported comb bound with fluid did not compile: $(tail -5 "$W/imp.log")"
grep -q "p_shadow_valid" "$W/imp.v" || fail "\`fluid p = inc(a)\` with an imported inc has no fluid flop for p"
# the imported inc is emitted in another module order: compare the sorted lines
diff <(sed 's/imp//g' "$W/imp.v" | sort) <(sed 's/bind//g' "$W/bind.v" | sort) >"$W/diff_imp.txt" \
  || fail "the imported comb binding differs from the same-file one: $(head -20 "$W/diff_imp.txt")"
sed -e 's/^comb inc.*$/const lib = import("lib")/' -e 's/fluid p = inc(a)/fluid p = lib.inc(a)/' "$SRC" >"$W/unit.prp"
grep -q 'lib.inc(a)' "$W/unit.prp" || fail "the unit-import edit did not apply"
"$LHD" compile "$W/lib.prp" "$W/unit.prp" --top top --emit verilog:"$W/unit.v" --workdir "$W/wu" -q >"$W/unit.log" 2>&1 \
  || fail "lib.inc bound with fluid did not compile: $(tail -5 "$W/unit.log")"
grep -q "p_shadow_valid" "$W/unit.v" || fail "\`fluid p = lib.inc(a)\` has no fluid flop for p"

# The importer's cached tree must follow the exporter's kind: comb, then a fluid
# inc that fails to compile, then a fixed one; the warm build matches a cold one.
cp "$W/lib.prp" "$W/lib_comb.prp"
printf 'pub fluid inc(a:U8) -> (r:U8) { r = a + 1 }\n' >"$W/lib.prp"
"$LHD" compile "$W/lib.prp" "$W/imp.prp" --top top --emit verilog:"$W/w2.v" --workdir "$W/wi" -q >"$W/w2.log" 2>&1 \
  && fail "the unwrapped fluid inc was expected to fail the width check"
printf 'pub fluid inc(a:U8) -> (r:U8) { wrap r = a + 1 }\n' >"$W/lib.prp"
"$LHD" compile "$W/lib.prp" "$W/imp.prp" --top top --emit verilog:"$W/w3.v" --workdir "$W/wi" -q >"$W/w3.log" 2>&1 \
  || fail "warm compile after the exporter became fluid failed: $(tail -c 400 "$W/w3.log")"
"$LHD" compile "$W/lib.prp" "$W/imp.prp" --top top --emit verilog:"$W/c3.v" --workdir "$W/wc" -q >"$W/c3.log" 2>&1 \
  || fail "cold compile with a fluid exporter failed: $(tail -c 400 "$W/c3.log")"
cmp -s "$W/w3.v" "$W/c3.v" || fail "the warm build kept a stale conversion of the imported inc"
cp "$W/lib_comb.prp" "$W/lib.prp"

# A re-exported comb is not seen through the re-export: the binding is an error
# (fluid-bind-not-fluid), never a silent p without a fluid flop.
printf 'pub const inc = import("lib.inc")\n' >"$W/relib.prp"
sed -e 's/^comb inc.*$/const inc = import("relib.inc")/' "$SRC" >"$W/re.prp"
if "$LHD" compile "$W/lib.prp" "$W/relib.prp" "$W/re.prp" --top top --emit verilog:"$W/re.v" --workdir "$W/wr" >"$W/re.log" 2>&1; then
  grep -q "p_shadow_valid" "$W/re.v" || fail "a re-exported comb bound with fluid compiled without a fluid flop"
else
  grep -q "fluid-bind-not-fluid" "$W/re.log" || fail "the re-exported comb gave no fluid-bind-not-fluid: $(tail -5 "$W/re.log")"
fi

echo "PASS: lhd_fluid_comb_bind_test"
