#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
# serialized verify-obligation cache + shared case splitting.

set -u
LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_formal_cache_split_$$}"
mkdir -p "$W/wd"

fail() { echo "FAIL: $*" >&2; exit 1; }

cat >"$W/split.prp" <<'EOF'
mod split(sel:U3, en:Bool) -> (value:U16@[0]) {
  reg onehot:U16 = 0
  value = onehot
  assert((onehot & (onehot - 1)) == 0, "onehot invariant")
  if en {
    onehot = 1 << sel
  }
}
EOF

run() {
  "$LHD" formal verify "$W/split.prp" --top split --workdir "$W/wd" \
    --set formal.bound=5  --set formal.split=sel \
    --set formal.simfail_run=false >"$1" 2>&1
}

run "$W/first.out" || fail "first verify run failed: $(cat "$W/first.out")"
grep -qE "'onehot invariant'\": PROVEN-(full|bounded)" "$W/first.out" || fail "invariant did not prove: $(cat "$W/first.out")"
grep -q 'case-split sel' "$W/first.out" || fail "verify did not use the selected control input: $(cat "$W/first.out")"
[ -s "$W/wd/formal_cache.json" ] || fail "formal_cache.json was not written"
grep -q '"verify:' "$W/wd/formal_cache.json" || fail "cache has no serialized verify-obligation key"

run "$W/second.out" || fail "second verify run failed: $(cat "$W/second.out")"
grep -Eq 'formal\[cache\]: [1-9][0-9]* obligation hit' "$W/second.out" \
  || fail "second run had no obligation cache hits: $(cat "$W/second.out")"

# The key of a cached proof tells C from -C. The first design never holds the
# value its assertion names, the second one does.
signed() {  # NAME, the constant of the assertion
  mkdir -p "$W/$1"
  cat >"$W/$1/signed.sv" <<EOF
module signed_key(input logic clk, input logic s, output logic signed [79:0] y);
  always_comb y = s ? 80'sd600000000000000000000000 : 80'sd3;
  always @(posedge clk) assert (y != $2);
endmodule
EOF
  "$LHD" formal verify "$W/$1/signed.sv" --reader slang --top signed_key --workdir "$W/signed_wd" \
    --set formal.simfail_run=false >"$W/$1/out" 2>&1
}
signed minus "-80'sd600000000000000000000000" || fail "the signed constant did not prove: $(cat "$W/minus/out")"
signed plus "80'sd600000000000000000000000" && fail "an assertion that fails was answered by the proof of the negated constant"

echo "PASS: verify serialized-obligation cache + formal case split"
