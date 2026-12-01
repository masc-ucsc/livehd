#!/bin/bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# 3f-fluid subtask I: `lhd sim --set sim.fluid.jitter=P` randomly holds the token of every fluid flop (each typed fluid
# stage is a ___fflop mod by default; Prp2lnast::Sim_fluid_jitter). Holding is legal fluid behaviour that only adds
# latency: a latency-insensitive pipeline still passes the randomized harness, a design that assumes the fluid flop's
# one-cycle latency passes without jitter and fails with it, the hold really happens (more cycles at full rate), and
# the compile cache never reuses a jittered front end for a run without jitter (or the reverse).

set -u

LHD=lhd/lhd
P=lhd/tests/fluid_fuzz.prp
W="${TEST_TMPDIR:-/tmp/lhd_sim_fluid_jitter_$$}"
mkdir -p "$W"

fail() {
  echo "FAIL: $*" >&2
  exit 1
}

sim() {
  local wd=$1
  shift
  "$LHD" sim "$P" --workdir "$W/$wd" --diag-fmt pretty "$@" >"$W/$wd.log" 2>&1
  rc=$?
}

# 1. The correct pipeline passes under jitter, against itself and against its comb reference.
sim self --set sim.fuzz.lambda=fpipe --set sim.fluid.jitter=30 --seed 7
[ $rc -eq 0 ] || fail "fpipe under jitter (vs itself) failed: $(cat "$W/self.log")"
sim comb --set sim.fuzz.lambda=fpipe --set sim.fuzz.golden=fpipe_ref --set sim.fluid.jitter=40
[ $rc -eq 0 ] || fail "fpipe under jitter (vs fpipe_ref) failed: $(cat "$W/comb.log")"
grep -q 't.jitter_lfsr' "$W/comb/sim/fluid_fuzz.fpipe.dut.json" || fail "the fluid flop t carries no jitter state"

# 2. The jitter holds tokens: at full rate (every input valid, no retry) the run takes longer.
cycles() { sed -n 's/.*"sim_cycles":\([0-9]*\).*/\1/p' "$1" | head -1; }
"$LHD" sim "$P" --workdir "$W/rate0" --set sim.fuzz.lambda=fpipe --set sim.fuzz.golden=fpipe_ref --set sim.fuzz.valid=100 \
  --set sim.fuzz.retry=0 >"$W/rate0.json" 2>&1 || fail "full rate without jitter failed: $(cat "$W/rate0.json")"
"$LHD" sim "$P" --workdir "$W/rate1" --set sim.fuzz.lambda=fpipe --set sim.fuzz.golden=fpipe_ref --set sim.fuzz.valid=100 \
  --set sim.fuzz.retry=0 --set sim.fluid.jitter=50 >"$W/rate1.json" 2>&1 || fail "full rate with jitter failed: $(cat "$W/rate1.json")"
c0=$(cycles "$W/rate0.json")
c1=$(cycles "$W/rate1.json")
[ -n "$c0" ] && [ -n "$c1" ] && [ "$c1" -gt $((c0 + c0 / 4)) ] || fail "jitter 50% did not slow the full-rate run ($c0 -> $c1 cycles)"

# 3. A hidden latency assumption: right at full rate without jitter, caught with jitter.
LAT=(--set sim.fuzz.lambda=lat_assume --set sim.fuzz.golden=lat_ref --set sim.fuzz.valid=100 --set sim.fuzz.retry=0)
sim lat "${LAT[@]}"
[ $rc -eq 0 ] || fail "lat_assume failed without jitter: $(cat "$W/lat.log")"
sim lat "${LAT[@]}" --set sim.fluid.jitter=20
[ $rc -ne 0 ] || fail "lat_assume passed under jitter: $(cat "$W/lat.log")"
grep -q 'first mismatch on output `r` of `lat_assume`' "$W/lat.log" || fail "no located mismatch: $(cat "$W/lat.log")"

# 4. Same workdir, jitter off again: the compile cache does not hand back the jittered fflop mods.
sim lat "${LAT[@]}"
[ $rc -eq 0 ] || fail "a jitter-free rerun in the same workdir failed (stale jittered compile?): $(cat "$W/lat.log")"

# 5. Range check.
sim e_jit --set sim.fluid.jitter=100
[ $rc -ne 0 ] && grep -q 'sim.fluid.jitter expects a whole number in \[0, 99\]' "$W/e_jit.log" || fail "jitter=100: $(cat "$W/e_jit.log")"

echo PASS
