#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# 06d "Protocol checks": a payload presented under `valid and retry` must be
# stable across cycles. A `mod` (or a raw fluid block) builds its handshake by
# hand, so `lhd sim` checks every request it presents to a fluid callee and
# every fluid output of a raw block: a held token still presented in the next
# cycle carries the same payload (withdrawing it is the ignored-retry rule). The check is simulation-only: compiled Verilog carries none of it.

set -u

LHD=lhd/lhd
W="${TEST_TMPDIR:-/tmp/lhd_fluid_stable_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

"$LHD" sim lhd/tests/fluid_stable_good.prp --workdir "$W/good" >"$W/good.log" 2>&1 \
  || fail "a request held while retried failed the check: $(tail -c 600 "$W/good.log")"

for t in bad raw; do
  if "$LHD" sim "lhd/tests/fluid_stable_$t.prp" --workdir "$W/$t" >"$W/$t.log" 2>&1; then
    fail "fluid_stable_$t: a token that changed while retried passed"
  fi
  grep -q "changed while retried" "$W/$t/sim/sim_tests.json" \
    || fail "fluid_stable_$t failed for another reason: $(tail -c 600 "$W/$t.log")"
done

# validcheck=false opts out, as for every invalid-read check.
sed -e 's/^pub mod fluid_stable_bad(/pub mod fluid_stable_bad::[validcheck=false](/' lhd/tests/fluid_stable_bad.prp >"$W/optout.prp"
grep -q 'validcheck=false' "$W/optout.prp" || fail "the opt-out edit did not apply"
"$LHD" sim "$W/optout.prp" --workdir "$W/optout" >"$W/optout.log" 2>&1 \
  || fail "validcheck=false did not silence the check: $(tail -c 600 "$W/optout.log")"

# Simulation-only: the compiled design has no check state.
"$LHD" compile lhd/tests/fluid_stable_bad.prp --top fluid_stable_bad --emit verilog:"$W/bad.v" --workdir "$W/cbad" -q \
  >"$W/cbad.log" 2>&1 || fail "compile failed: $(tail -c 600 "$W/cbad.log")"
grep -q "_v1" "$W/bad.v" && fail "the check's delay flops reached the compiled Verilog"

echo "PASS: lhd_fluid_stable_test"
