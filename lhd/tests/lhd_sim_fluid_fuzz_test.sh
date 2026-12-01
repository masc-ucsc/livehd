#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# 3f-fluid subtask I: `lhd sim --set sim.fuzz.lambda=NAME`, the randomized harness for a fluid or pipe lambda
# (lhd/lhd_sim_fuzz.hpp). fluid_fuzz.prp holds the fixtures. Checks: a correct two-stage fluid pipeline passes against
# a second instance of itself and against its comb reference; a pipe[2] passes against its comb; a stage that ignores
# retry is caught with the output, token index and cycle of the first mismatch; the harness is reproducible from the
# seed; and the option errors are usage errors.

set -u

LHD=lhd/lhd
P=lhd/tests/fluid_fuzz.prp
W="${TEST_TMPDIR:-/tmp/lhd_sim_fluid_fuzz_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

# sim WORKDIR ARGS...: run the harness, the pretty log in WORKDIR.log, the exit code in $rc.
sim() {
  local wd=$1
  shift
  "$LHD" sim "$P" --workdir "$W/$wd" --diag-fmt pretty "$@" >"$W/$wd.log" 2>&1
  rc=$?
}

# 1. A correct fluid pipeline (a join of a tuple and a scalar, two fluid flops) against a second instance of itself.
sim self --set sim.fuzz.lambda=fpipe
[ $rc -eq 0 ] || fail "fpipe vs itself failed: $(cat "$W/self.log")"
grep -q 'output `r` of `fpipe`: 200 token(s) matched `fpipe`' "$W/self.log" || fail "no token summary: $(cat "$W/self.log")"
grep -q 'input `y` of `fpipe` took 200 of 200' "$W/self.log" || fail "not every token went in: $(cat "$W/self.log")"
[ -f "$W/self/fuzz/fuzz_fpipe.prp" ] || fail "the generated harness is not in <workdir>/fuzz/"

# 2. The same against its combinational reference, another seed and rates.
sim comb --set sim.fuzz.lambda=fpipe --set sim.fuzz.golden=fpipe_ref --set sim.fuzz.valid=80 --set sim.fuzz.retry=60 \
  --set sim.fuzz.tokens=300 --seed 11
[ $rc -eq 0 ] || fail "fpipe vs fpipe_ref failed: $(cat "$W/comb.log")"
grep -q '300 token(s) matched `fpipe_ref` (seed 11)' "$W/comb.log" || fail "no comb summary: $(cat "$W/comb.log")"

# 3. A pipe[2] against its comb, two cycles behind.
sim pipe --set sim.fuzz.lambda=pmul --set sim.fuzz.golden=cmul
[ $rc -eq 0 ] || fail "pmul vs cmul failed: $(cat "$W/pipe.log")"
grep -q 'matched `cmul` 2 cycle(s) later' "$W/pipe.log" || fail "no pipe summary: $(cat "$W/pipe.log")"

# 4. A stage that ignores retry loses tokens: caught, with the first mismatch located (against the comb and against
#    itself, where the reference instance sees another retry pattern).
sim drop --set sim.fuzz.lambda=drop_retry --set sim.fuzz.golden=id8
[ $rc -ne 0 ] || fail "the retry-dropping stage passed: $(cat "$W/drop.log")"
grep -q 'first mismatch on output `r` of `drop_retry`: token [0-9]* (cycle [0-9]*): r design=[0-9]* reference=[0-9]*' \
  "$W/drop.log" || fail "no located mismatch: $(cat "$W/drop.log")"
grep -q 'FAIL fuzz.drop_retry' "$W/drop.log" || fail "the harness test did not fail: $(cat "$W/drop.log")"
sim drop_self --set sim.fuzz.lambda=drop_retry
[ $rc -ne 0 ] || fail "the retry-dropping stage passed against itself: $(cat "$W/drop_self.log")"
grep -q 'first mismatch on output `r` of `drop_retry`' "$W/drop_self.log" || fail "no located mismatch: $(cat "$W/drop_self.log")"

# 5. Reproducible: the same seed writes the same harness, another seed another one.
sim seed_a --set sim.fuzz.lambda=fpipe --seed 5 --set sim.compile_only=true
sim seed_b --set sim.fuzz.lambda=fpipe --seed 5 --set sim.compile_only=true
sim seed_c --set sim.fuzz.lambda=fpipe --seed 6 --set sim.compile_only=true
cmp -s "$W/seed_a/fuzz/fuzz_fpipe.prp" "$W/seed_b/fuzz/fuzz_fpipe.prp" || fail "the same seed wrote two harnesses"
cmp -s "$W/seed_a/fuzz/fuzz_fpipe.prp" "$W/seed_c/fuzz/fuzz_fpipe.prp" && fail "two seeds wrote the same harness"

# 6. Option errors.
sim e_golden --set sim.fuzz.golden=fpipe_ref
[ $rc -ne 0 ] && grep -q 'sim.fuzz.golden needs --set sim.fuzz.lambda' "$W/e_golden.log" || fail "golden alone: $(cat "$W/e_golden.log")"
sim e_valid --set sim.fuzz.lambda=fpipe --set sim.fuzz.valid=0
[ $rc -ne 0 ] && grep -q 'sim.fuzz.valid expects a whole number in \[1, 100\]' "$W/e_valid.log" || fail "valid=0: $(cat "$W/e_valid.log")"
sim e_pipe --set sim.fuzz.lambda=pmul
[ $rc -ne 0 ] && grep -q 'needs a combinational reference' "$W/e_pipe.log" || fail "pipe alone: $(cat "$W/e_pipe.log")"
sim e_name --set sim.fuzz.lambda=nosuch
[ $rc -ne 0 ] || fail "an unknown lambda passed: $(cat "$W/e_name.log")"
sim e_ports --set sim.fuzz.lambda=fpipe --set sim.fuzz.golden=id8
[ $rc -ne 0 ] && grep -q 'does not match the ports' "$W/e_ports.log" || fail "a wrong golden: $(cat "$W/e_ports.log")"

echo PASS
