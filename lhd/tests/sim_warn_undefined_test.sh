#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# sim.warn_undefined (default on): the first time each site computes a value the
# source leaves undefined, `lhd sim` prints ONE warning naming the site and the
# cycle; later hits at the same site are silent, and
# --set sim.warn_undefined=false prints none. The power-on evaluation (inputs
# not yet driven) never warns.
#
# An invalid-read check (a commit point tolg could
# not prove valid) reports through the same path but is an ERROR that fails the
# test; --set sim.warn_undefined=false silences it too, and the recipe label
# counts the residual checks (`pass.lnast_sim ... invalid_checks:N`).
#
# Usage: sim_warn_undefined_test.sh [<case>]
#   case: div | mem | vmem | invalid | pipe | fluidreq | collision | stop    (default: all)
#
# A pipe token that its fluid stage may leave unread is
# checked the same way where the compiler cannot prove it (`pipe`).
#
# The payload of a `fluid mut` request commits where
# the fluid call takes it, while the request is valid, and `and` short-circuits
# validity left to right (`fluidreq`).
#
# A read of an `ordering="none"` memory at an address written in the same cycle
# is an ERROR too (`collision`). Any failure, a test's assert included, stops
# the test sim.stop_after_fail cycles later (`stop`).
# Each bazel target (sim_warn_undefined_<case>, grouped by the sim_warn_undefined_test suite) runs one case.
set -euo pipefail

LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
D=lhd/tests/sim_warn_undefined
cases="${1:-div mem vmem invalid pipe fluidreq collision stop}"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/simwarn.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
has_case() { [[ " $cases " == *" $1 "* ]]; }

for c in $cases; do
  case "$c" in div | mem | vmem | invalid | pipe | fluidreq | collision | stop) ;; *) fail "unknown case '$c' (div|mem|vmem|invalid|pipe|fluidreq|collision|stop)" ;; esac
done

if has_case div; then
  "$LHD" compile "$D/warn_div.v" --top warn_div --emit-dir "lg:$W/lg/" --workdir "$W/c" >"$W/c.log" 2>&1 || { cat "$W/c.log"; fail "compile"; }
fi
if has_case vmem; then
  "$LHD" compile "$D/warn_vmem.v" --top warn_vmem --emit-dir "lg:$W/vlg/" --workdir "$W/vc" >"$W/vc.log" 2>&1 || { cat "$W/vc.log"; fail "verilog compile"; }
fi
be=sim
{
  if has_case div; then
    "$LHD" sim "lg:$W/lg/" "$D/warn_div_tb.prp" --workdir "$W/$be" >"$W/$be.out" 2>"$W/$be.err" ||
      { cat "$W/$be.err"; fail "$be: sim"; }
    grep 'lhd sim: warning:' "$W/$be.err" >"$W/$be.warn" || true
    [ "$(wc -l <"$W/$be.warn")" -eq 2 ] || { cat "$W/$be.warn"; fail "$be: expected 2 warnings (one per site)"; }
    grep -q 'division by zero at .*warn_div.v:3 (cycle 1)' "$W/$be.warn" || { cat "$W/$be.warn"; fail "$be: division site"; }
    grep -q 'remainder by zero at .*warn_div.v:4 (cycle 1)' "$W/$be.warn" || { cat "$W/$be.warn"; fail "$be: remainder site"; }
    "$LHD" sim "lg:$W/lg/" "$D/warn_div_tb.prp" --set sim.warn_undefined=false --workdir "$W/$be" \
      >/dev/null 2>"$W/$be.off.err" || { cat "$W/$be.off.err"; fail "$be: sim (off)"; }
    ! grep -q 'lhd sim: warning:' "$W/$be.off.err" || { cat "$W/$be.off.err"; fail "$be: sim.warn_undefined=false still warns"; }
  fi
  if has_case mem; then
    # Pyrope has no run-time out-of-range memory access: pass.bitwidth rejects an
    # address it cannot prove inside [0, size) (mem-address-overflow), so the
    # run-time warning is only reachable from Verilog (the vmem case below).
    if "$LHD" sim "$D/warn_mem.prp" --workdir "$W/m$be" >"$W/m$be.out" 2>"$W/m$be.err"; then
      fail "$be: warn_mem.prp must be rejected at compile time (mem-address-overflow)"
    fi
    grep -q 'mem-address-overflow' "$W/m$be.out" "$W/m$be.err" || { cat "$W/m$be.err"; fail "$be: expected a mem-address-overflow diagnostic"; }
  fi
  if has_case vmem; then
    "$LHD" sim "lg:$W/vlg/" "$D/warn_vmem_tb.prp" --workdir "$W/v$be" >"$W/v$be.out" 2>"$W/v$be.err" ||
      { cat "$W/v$be.err"; fail "$be: verilog memory sim"; }
    grep 'lhd sim: warning:' "$W/v$be.err" >"$W/v$be.warn" || true
    [ "$(wc -l <"$W/v$be.warn")" -eq 2 ] || { cat "$W/v$be.warn"; fail "$be: expected 2 verilog memory warnings"; }
    grep -q 'memory write outside the array at .*warn_vmem.v:7 (cycle 2)' "$W/v$be.warn" || { cat "$W/v$be.warn"; fail "$be: verilog write site"; }
    grep -q 'memory read outside the array at .*warn_vmem.v:8 (cycle 3)' "$W/v$be.warn" || { cat "$W/v$be.warn"; fail "$be: verilog read site"; }
  fi
  if has_case invalid; then
    # The residual check fires once (cycle 3 and 4 hit the same site), names the
    # site, and fails the test.
    if "$LHD" sim "$D/invalid_read.prp" --workdir "$W/i$be" >"$W/i$be.out" 2>"$W/i$be.err"; then
      cat "$W/i$be.err"; fail "$be: invalid_read.prp must fail (an invalid read is a simulation error)"
    fi
    grep 'lhd sim: error:' "$W/i$be.err" >"$W/i$be.e" || true
    [ "$(wc -l <"$W/i$be.e")" -eq 1 ] || { cat "$W/i$be.err"; fail "$be: expected 1 invalid-read error (one per site)"; }
    grep -q 'invalid read (value written into .total.) at .*invalid_read.prp:8 (cycle 3)' "$W/i$be.e" ||
      { cat "$W/i$be.e"; fail "$be: invalid-read site"; }
    grep -q 'invalid_checks:1' "$W/i$be.out" || { cat "$W/i$be.out"; fail "$be: expected invalid_checks:1 in the recipe"; }
    grep -q 'invalid_read.start_drops (fail)' "$W/i$be.out" || { cat "$W/i$be.out"; fail "$be: the test must be reported failing"; }
    # The result JSON points at the site (file and line) and counts the invalid
    # read apart from failed asserts.
    grep -q '"prp_file":"[^"]*invalid_read.prp","line":8,"invalid_reads":1' "$W/i$be/sim/sim_tests.json" ||
      { cat "$W/i$be/sim/sim_tests.json"; fail "$be: the result JSON must name the invalid-read site"; }
    # An instantiated unit's output valid crosses the call port, so
    # the invalid value is reported where the consumer commits it (the top-level
    # output), not inside the instance (whose own check is top-only).
    if "$LHD" sim "$D/invalid_read_hier.prp" --workdir "$W/h$be" >"$W/h$be.out" 2>"$W/h$be.err"; then
      cat "$W/h$be.err"; fail "$be: invalid_read_hier.prp must fail (the consumer checks the internal output)"
    fi
    grep 'lhd sim: error:' "$W/h$be.err" >"$W/h$be.e" || true
    [ "$(wc -l <"$W/h$be.e")" -eq 1 ] || { cat "$W/h$be.err"; fail "$be: expected 1 invalid-read error through the hierarchy"; }
    grep -q 'invalid read (output .o.) at .*invalid_read_hier.prp:13 (cycle 2)' "$W/h$be.e" ||
      { cat "$W/h$be.e"; fail "$be: invalid-read site at the consumer's output"; }
    grep -q 'invalid_checks:1' "$W/h$be.out" || { cat "$W/h$be.out"; fail "$be: expected invalid_checks:1 (the instance's check is top-only)"; }
    # A test that drives the unit directly still checks it (its top-only check).
    if "$LHD" sim "$D/invalid_read_inner_top.prp" --workdir "$W/t$be" >"$W/t$be.out" 2>"$W/t$be.err"; then
      cat "$W/t$be.err"; fail "$be: invalid_read_inner_top.prp must fail (the unit is the top of this test)"
    fi
    grep -q 'invalid read (output .data.) at .*invalid_read_inner_top.prp:8 (cycle 2)' "$W/t$be.err" ||
      { cat "$W/t$be.err"; fail "$be: invalid-read site at the directly driven unit"; }
    # A valid-qualified bundle needs no guard: its residual check never fires.
    "$LHD" sim "$D/invalid_read_bundle.prp" --workdir "$W/b$be" >"$W/b$be.out" 2>"$W/b$be.err" ||
      { cat "$W/b$be.err" "$W/b$be.out"; fail "$be: invalid_read_bundle.prp must pass"; }
    ! grep -q 'lhd sim: error:' "$W/b$be.err" || { cat "$W/b$be.err"; fail "$be: the guarded bundle reported an invalid read"; }
    # The loop keeps the carried value's valid (the loop is not rolled), so the
    # write after it is still checked.
    if "$LHD" sim "$D/invalid_read_loop.prp" --workdir "$W/l$be" >"$W/l$be.out" 2>"$W/l$be.err"; then
      cat "$W/l$be.err"; fail "$be: invalid_read_loop.prp must fail (the loop must keep the valid)"
    fi
    grep -q 'invalid read (value written into .total.) at .*invalid_read_loop.prp:10 (cycle 3)' "$W/l$be.err" ||
      { cat "$W/l$be.err"; fail "$be: invalid-read site after a loop"; }
    grep -q 'invalid_checks:1' "$W/l$be.out" || { cat "$W/l$be.out"; fail "$be: expected invalid_checks:1 after a loop"; }
    # commit points the valid crossing a port must still
    # reach. Each case fails at exactly one site.
    expect_invalid() {  # <fixture> <grep pattern of the one error>
      if "$LHD" sim "$D/$1.prp" --workdir "$W/x$1" >"$W/x$1.out" 2>"$W/x$1.err"; then
        cat "$W/x$1.err"; fail "$be: $1.prp must fail"
      fi
      grep 'lhd sim: error:' "$W/x$1.err" >"$W/x$1.e" || true
      [ "$(wc -l <"$W/x$1.e")" -eq 1 ] || { cat "$W/x$1.err"; fail "$be: expected 1 invalid-read error in $1"; }
      grep -q "$2" "$W/x$1.e" || { cat "$W/x$1.e"; fail "$be: invalid-read site in $1"; }
    }
    # A nil crossing a comb's input and output port, committed into a register.
    expect_invalid invalid_read_through_port 'invalid read (value written into .r.) at .*invalid_read_through_port.prp:10 (cycle 2)'
    # A rolled loop body is a caller, and its carried value's valid rides beside
    # it: the lane's nil crosses into the callee and back, and out of the loop.
    expect_invalid invalid_read_loop_call 'invalid read (output .q.) at .*invalid_read_loop_call.prp:15 (cycle 3)'
    # A value that may be invalid across a port enters a rolled loop body on a
    # hidden valid and leaves it on the carried value's.
    expect_invalid invalid_read_into_loop 'invalid read (value written into .r.) at .*invalid_read_into_loop.prp:16 (cycle 1)'
    # A write into a memory with a reset value commits (not during its reset).
    expect_invalid invalid_read_mem_write 'invalid read (value written into .mem.) at .*invalid_read_mem_write.prp:12 (cycle 1)'
    "$LHD" sim "$D/invalid_read.prp" --set sim.warn_undefined=false --workdir "$W/i$be" >/dev/null 2>"$W/i$be.off.err" ||
      { cat "$W/i$be.off.err"; fail "$be: sim.warn_undefined=false must silence the invalid-read error"; }
    ! grep -q 'lhd sim: error:' "$W/i$be.off.err" || { cat "$W/i$be.off.err"; fail "$be: sim.warn_undefined=false still reports"; }
    # Proven commit points (discarded garbage, the block form) and a
    # `validcheck=false` lambda carry no residual check and pass.
    "$LHD" sim "$D/invalid_read_clean.prp" --workdir "$W/c$be" >"$W/c$be.out" 2>"$W/c$be.err" ||
      { cat "$W/c$be.err" "$W/c$be.out"; fail "$be: invalid_read_clean.prp must pass"; }
    grep -q 'invalid_checks:0' "$W/c$be.out" || { cat "$W/c$be.out"; fail "$be: expected invalid_checks:0 in the recipe"; }
    ! grep -q 'lhd sim: error:' "$W/c$be.err" || { cat "$W/c$be.err"; fail "$be: a proven design reported an invalid read"; }
    # The opt-out survives the Pyrope writer (a write/recompile round trip): the
    # emitted unit keeps `validcheck=false`, and recompiled under a test whose
    # `start` drops on cycle 3 it still carries no check and passes.
    "$LHD" compile "$D/invalid_read_optout.prp" --emit-dir "pyrope:$W/p/" --workdir "$W/p$be" >"$W/p$be.out" 2>&1 ||
      { cat "$W/p$be.out"; fail "$be: emit pyrope"; }
    grep -rqF 'optout::[validcheck=false]' "$W/p/" || { cat "$W/p/"*.prp; fail "$be: the writer dropped validcheck=false"; }
    {
      cat "$W/p/invalid_read_optout.prp"
      printf '\ntest optout.start_drops {\n  mut dut = optout\n  tick 6 {\n    dut.reset = clock == 0\n'
      printf '    dut.start = clock != 3\n    dut.a     = 2\n    step\n  }\n}\n'
    } >"$W/optout_rt.prp"
    "$LHD" sim "$W/optout_rt.prp" --workdir "$W/r$be" >"$W/r$be.out" 2>"$W/r$be.err" ||
      { cat "$W/optout_rt.prp" "$W/r$be.err" "$W/r$be.out"; fail "$be: the recompiled opt-out must pass"; }
    grep -q 'invalid_checks:0' "$W/r$be.out" || { cat "$W/r$be.out"; fail "$be: the recompiled opt-out carries a check"; }
  fi
  if has_case pipe; then
    # A pipe token lost in a fluid body (one credit too many): one error at the
    # statement that reads the result, the test fails; validcheck=false and
    # sim.warn_undefined=false silence it like any invalid read.
    if "$LHD" sim "$D/fluid_pipe_residue.prp" --workdir "$W/fp$be" >"$W/fp$be.out" 2>"$W/fp$be.err"; then
      cat "$W/fp$be.err"; fail "$be: fluid_pipe_residue.prp must fail (a lost pipe token is a simulation error)"
    fi
    grep 'lhd sim: error:' "$W/fp$be.err" >"$W/fp$be.e" || true
    [ "$(wc -l <"$W/fp$be.e")" -eq 1 ] || { cat "$W/fp$be.err"; fail "$be: expected 1 lost-token error (one per site)"; }
    grep -q 'invalid read (pipe token .t. lost: its stage did not take it in the cycle it arrived) at .*fluid_pipe_residue.prp:21' "$W/fp$be.e" ||
      { cat "$W/fp$be.e"; fail "$be: lost pipe token site"; }
    grep -q 'invalid_checks:1' "$W/fp$be.out" || { cat "$W/fp$be.out"; fail "$be: expected invalid_checks:1 for the pipe token"; }
    grep -q 'fluid_pipe_residue.consumer_stalls (fail)' "$W/fp$be.out" || { cat "$W/fp$be.out"; fail "$be: the test must be reported failing"; }
    sed 's/^fluid cpipe(a:U8)/fluid cpipe::[validcheck=false](a:U8)/' "$D/fluid_pipe_residue.prp" >"$W/fp_optout.prp"
    "$LHD" sim "$W/fp_optout.prp" --workdir "$W/fq$be" >"$W/fq$be.out" 2>"$W/fq$be.err" ||
      { cat "$W/fq$be.err" "$W/fq$be.out"; fail "$be: validcheck=false must drop the lost-token check"; }
    grep -q 'invalid_checks:0' "$W/fq$be.out" || { cat "$W/fq$be.out"; fail "$be: validcheck=false still carries a check"; }
  fi
  if has_case fluidreq; then
    # A request valid while its payload is nil: one error at the call.
    if "$LHD" sim "$D/fluid_req_payload.prp" --workdir "$W/fr$be" >"$W/fr$be.out" 2>"$W/fr$be.err"; then
      cat "$W/fr$be.err"; fail "$be: fluid_req_payload.prp must fail (an invalid payload of a valid request)"
    fi
    grep 'lhd sim: error:' "$W/fr$be.err" >"$W/fr$be.e" || true
    [ "$(wc -l <"$W/fr$be.e")" -eq 1 ] || { cat "$W/fr$be.err"; fail "$be: expected 1 invalid-payload error (one per site)"; }
    grep -q 'invalid read (payload of the fluid request .a.) at .*fluid_req_payload.prp:14 (cycle 3)' "$W/fr$be.e" ||
      { cat "$W/fr$be.e"; fail "$be: invalid-payload site"; }
    grep -q 'fluid_req_payload.payload_drops (fail)' "$W/fr$be.out" || { cat "$W/fr$be.out"; fail "$be: the test must be reported failing"; }
    # An unconditional `a = p` (and `fluid mut b = p`) makes the request valid
    # and commits its payload at the call, whatever order the marker lands in.
    if "$LHD" sim "$D/fluid_req_payload_uncond.prp" --workdir "$W/fu$be" >"$W/fu$be.out" 2>"$W/fu$be.err"; then
      cat "$W/fu$be.err"; fail "$be: fluid_req_payload_uncond.prp must fail (an invalid payload of a valid request)"
    fi
    grep 'lhd sim: error:' "$W/fu$be.err" >"$W/fu$be.e" || true
    [ "$(wc -l <"$W/fu$be.e")" -eq 2 ] || { cat "$W/fu$be.err"; fail "$be: expected 2 invalid-payload errors (one per call)"; }
    grep -q 'invalid read (payload of the fluid request .a.) at .*fluid_req_payload_uncond.prp:16 (cycle 3)' "$W/fu$be.e" ||
      { cat "$W/fu$be.e"; fail "$be: unconditional request site"; }
    grep -q 'invalid read (payload of the fluid request .b.) at .*fluid_req_payload_uncond.prp:19 (cycle 3)' "$W/fu$be.e" ||
      { cat "$W/fu$be.e"; fail "$be: declared request site"; }
    # The guard operand of `and` comes first: the reversed order reads the
    # payload of an absent response.
    if "$LHD" sim "$D/and_order.prp" --workdir "$W/ao$be" >"$W/ao$be.out" 2>"$W/ao$be.err"; then
      cat "$W/ao$be.err"; fail "$be: and_order.prp must fail (the payload is read before its guard)"
    fi
    grep -q 'invalid read (output .wrong.) at .*and_order.prp:16 (cycle 2)' "$W/ao$be.err" ||
      { cat "$W/ao$be.err"; fail "$be: reversed-and site"; }
  fi
  if has_case collision; then
    if "$LHD" sim "$D/mem_collision.prp" --workdir "$W/mc" >"$W/mc.out" 2>"$W/mc.err"; then
      cat "$W/mc.err"; fail "mem_collision.prp must fail (a read meets a write)"
    fi
    grep 'lhd sim: error:' "$W/mc.err" >"$W/mc.e" || true
    [ "$(wc -l <"$W/mc.e")" -eq 1 ] || { cat "$W/mc.err"; fail "expected 1 collision error (one per site)"; }
    grep -q 'memory collision (.m. is read at an address it writes in the same cycle) at .*mem_collision.prp:7 (cycle 5)' "$W/mc.e" ||
      { cat "$W/mc.e"; fail "collision site (an idle read or write must not count)"; }
    grep -q 'collision_checks:1' "$W/mc.out" || { cat "$W/mc.out"; fail "expected collision_checks:1 in the recipe"; }
    grep -q '"cycle":5,.*"prp_file":"[^"]*mem_collision.prp","line":7,"memory_collisions":1,"sim_cycles":10,' "$W/mc/sim/sim_tests.json" ||
      { cat "$W/mc/sim/sim_tests.json"; fail "the result JSON must name the collision, and the run must stop 4 cycles later"; }
    "$LHD" sim "$D/mem_collision.prp" --set sim.warn_undefined=false --workdir "$W/mc" >/dev/null 2>"$W/mc.off" ||
      { cat "$W/mc.off"; fail "sim.warn_undefined=false must silence the collision"; }
    "$LHD" sim "$D/mem_collision_clean.prp" --workdir "$W/cc" >"$W/cc.out" 2>"$W/cc.err" ||
      { cat "$W/cc.err" "$W/cc.out"; fail "mem_collision_clean.prp must pass"; }
    grep -q 'collision_checks:2' "$W/cc.out" || { cat "$W/cc.out"; fail "expected collision_checks:2 (one per read)"; }
    if "$LHD" sim "$D/mem_collision_edges.prp" --workdir "$W/ce" >"$W/ce.out" 2>"$W/ce.err"; then
      cat "$W/ce.err"; fail "mem_collision_edges.prp must fail"
    fi
    grep -q 'memory collision .* at .*mem_collision_edges.prp:6 (cycle 6)' "$W/ce.err" || { cat "$W/ce.err"; fail "falling-edge memory"; }
    grep -q 'memory collision .* at .*mem_collision_edges.prp:22 (cycle 9)' "$W/ce.err" || { cat "$W/ce.err"; fail "gated memory"; }
    if "$LHD" sim "$D/mem_collision_loop.prp" --workdir "$W/cl" >"$W/cl.out" 2>"$W/cl.err"; then
      cat "$W/cl.err"; fail "mem_collision_loop.prp must fail (a loop keeps the check of each read)"
    fi
    grep -q 'memory collision .* at .*mem_collision_loop.prp:10 (cycle 7)' "$W/cl.err" || { cat "$W/cl.err"; fail "reads inside a loop"; }
    if "$LHD" sim "$D/mem_collision_clocks.prp" --diag-fmt pretty --workdir "$W/ck" >"$W/ck.out" 2>"$W/ck.err"; then
      cat "$W/ck.err"; fail "mem_collision_clocks.prp must fail"
    fi
    for want in 'FAIL write_clocks.meets .* clock=4)' 'PASS write_clocks.closed' 'FAIL read_clock.meets .* clock=5)' 'PASS read_clock.closed'; do
      grep -q "$want" "$W/ck.out" || { cat "$W/ck.out"; fail "a port behind a closed clock gate: $want"; }
    done
    grep -q 'at .*mem_collision_clocks.prp:4 (cycle 4)' "$W/ck.err" || { cat "$W/ck.err"; fail "the site of a __memory cell"; }
    if "$LHD" sim "$D/mem_collision_reset.prp" --diag-fmt pretty --workdir "$W/cr" >"$W/cr.out" 2>"$W/cr.err"; then
      cat "$W/cr.err"; fail "mem_collision_reset.prp must fail"
    fi
    for want in 'PASS gated_reset.clean' 'PASS or_reset.clean' 'FAIL or_reset.meets .* clock=6)'; do
      grep -q "$want" "$W/cr.out" || { cat "$W/cr.out"; fail "no check during reset: $want"; }
    done
    # The cycle that fails counts, and is in the waveform, when the stop comes before the cycle ends.
    sed 's/^    step$/    step 10/' "$D/mem_collision.prp" >"$W/steps.prp"
    ! "$LHD" sim "$W/steps.prp" --workdir "$W/cs" --vcd-on-fail >"$W/cs.out" 2>"$W/cs.err" || fail "steps.prp must fail"
    grep -q '"sim_cycles":6,' "$W/cs/sim/sim_tests.json" || { cat "$W/cs/sim/sim_tests.json"; fail "cycles 0 to 5 ran"; }
    [ "$(grep -h '^#' "$W"/cs/*.vcd | tail -1)" = "#545" ] || fail "the waveform must hold the failing cycle"
  fi
  if has_case stop; then
    # <workdir> <options...>: the failing asserts of each test, the cycles it ran and its `puts`.
    run_stop() {
      local w="$1"; shift
      if "$LHD" sim "$D/stop_after_fail.prp" --diag-fmt pretty --workdir "$W/$w" "$@" >"$W/$w.out" 2>"$W/$w.err"; then
        cat "$W/$w.out"; fail "stop_after_fail.prp must fail ($*)"
      fi
      grep -q 'PASS stop_after_fail.passes' "$W/$w.out" || { cat "$W/$w.out"; fail "the passing test must run to its end ($*)"; }
    }
    ran() { grep -oE '"sim_cycles":[0-9]+' "$W/$1/sim/sim_tests.json" | grep -oE '[0-9]+' | tr '\n' ' '; }
    run_stop s4 --set sim.checkpoint_every=5
    [ "$(ran s4)" = "28 5 8 " ] || { cat "$W/s4/sim/sim_tests.json"; fail "the default is 4 cycles after the failure"; }
    grep -q 'stop_after_fail.in_a_tick stopped 4 cycles after its first failure' "$W/s4.err" || { cat "$W/s4.err"; fail "the stop must be reported"; }
    grep -q '2 assert(s) failed' "$W/s4.out" || { cat "$W/s4.out"; fail "the asserts of the remaining cycles still count"; }
    grep -q 'five steps' "$W/s4.out" && ! grep -q 'six steps' "$W/s4.out" || { cat "$W/s4.out"; fail "steps written one by one stop too"; }
    run_stop s0 --set sim.stop_after_fail=0
    [ "$(ran s0)" = "24 1 8 " ] || { cat "$W/s0/sim/sim_tests.json"; fail "0 stops at the next step"; }
    run_stop sn --set sim.stop_after_fail=none
    [ "$(ran sn)" = "100 6 8 " ] || { cat "$W/sn/sim/sim_tests.json"; fail "none runs to the end"; }
    grep -q '3 assert(s) failed' "$W/sn.out" || { cat "$W/sn.out"; fail "none counts every failed assert"; }
    ! grep -q 'after its first failure' "$W/sn.err" || { cat "$W/sn.err"; fail "none must not stop"; }
    # A restart between the failure and the stop, a run spread over the checkpoints,
    # and the waveform replay all stop at the same cycle.
    cp -r "$W/s4" "$W/saved"
    run_stop s4 --run-only --restart-cycle 25 --set sim.checkpoint_every=5
    [ "$(ran s4)" = "28 5 8 " ] || { cat "$W/s4/sim/sim_tests.json"; fail "a restart must keep the stop"; }
    # A start after the failure counts from that failure with the option of its own run.
    cp -r "$W/saved" "$W/sm"
    run_stop sm --run-only --restart-cycle 25 --set sim.checkpoint_every=5 --set sim.stop_after_fail=none
    [ "$(ran sm)" = "100 6 8 " ] || { cat "$W/sm/sim/sim_tests.json"; fail "a restart must follow its own sim.stop_after_fail"; }
    run_stop sr --restart-from "$W/saved" --set sim.checkpoint_every=5
    [ "$(ran sr)" = "28 5 8 " ] || { cat "$W/sr/sim/sim_tests.json"; fail "a run from the checkpoints must stop at the same cycle"; }
    grep -q '5 of 5 checkpoints .* agree' "$W/sr.err" || { cat "$W/sr.err"; fail "the checkpoints must agree"; }
    run_stop sv --set sim.vcd=true --set sim.checkpoint_every=5
    [ "$(grep '^#' "$W/sv/stop_after_fail.in_a_tick.vcd" | tail -1)" = "#275" ] || fail "the waveform must end at the last cycle that ran (27)"
  fi
  echo "($cases) - success"
}
