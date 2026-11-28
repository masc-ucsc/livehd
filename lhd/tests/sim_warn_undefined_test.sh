#!/usr/bin/env bash
# This file is distributed under the BSD 3-Clause License. See LICENSE for details.
#
# sim.warn_undefined (default on): the first time each site computes a value the
# source leaves undefined, `lhd sim` prints ONE warning naming the site and the
# cycle; later hits at the same site are silent, and
# --set sim.warn_undefined=false prints none. The power-on evaluation (inputs
# not yet driven) never warns.
#
# 3f-fluid C (decision Q4): an invalid-read check (a commit point tolg could
# not prove valid) reports through the same path but is an ERROR that fails the
# test; --set sim.warn_undefined=false silences it too, and the recipe label
# counts the residual checks (`pass.lnast_sim ... invalid_checks:N`).
#
# Usage: sim_warn_undefined_test.sh [<case>]
#   case: div | mem | vmem | invalid    (default: all four)
# Each bazel target (sim_warn_undefined_<case>, grouped by the sim_warn_undefined_test suite) runs one case.
set -euo pipefail

LHD="${LHD:-lhd/lhd}"
[ -x "$LHD" ] || LHD="./bazel-bin/lhd/lhd"
D=lhd/tests/sim_warn_undefined
cases="${1:-div mem vmem invalid}"
W=$(mktemp -d "${TEST_TMPDIR:-/tmp}/simwarn.XXXXXX")
trap 'rm -rf "$W"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
has_case() { [[ " $cases " == *" $1 "* ]]; }

for c in $cases; do
  case "$c" in div | mem | vmem | invalid) ;; *) fail "unknown case '$c' (div|mem|vmem|invalid)" ;; esac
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
    # The loop keeps the carried value's valid (the loop is not rolled), so the
    # write after it is still checked.
    if "$LHD" sim "$D/invalid_read_loop.prp" --workdir "$W/l$be" >"$W/l$be.out" 2>"$W/l$be.err"; then
      cat "$W/l$be.err"; fail "$be: invalid_read_loop.prp must fail (the loop must keep the valid)"
    fi
    grep -q 'invalid read (value written into .total.) at .*invalid_read_loop.prp:10 (cycle 3)' "$W/l$be.err" ||
      { cat "$W/l$be.err"; fail "$be: invalid-read site after a loop"; }
    grep -q 'invalid_checks:1' "$W/l$be.out" || { cat "$W/l$be.out"; fail "$be: expected invalid_checks:1 after a loop"; }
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
  echo "($cases) - success"
}
