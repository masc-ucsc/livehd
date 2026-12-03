#!/usr/bin/env bash
# sail_loop_test.sh OUT_DIR: `sailRunN` (LIFTRVSail/Bridge/Loop.lean, the bridge's copy of Sail's
# top-level `loop` with fuel) against the compiled `loop` itself: `lift_oracle <elf> loop:fuel`
# and `lift_oracle <elf> loop:sail` on every riscv-tests program of oracle_riscv_tests.tsv
# ($RISCV_TESTS) give the same verdict and the same minstret. The kernel cannot unfold `loop` (a
# `while`), so this test is what ties the run theorem's `sailRunN` to it.
# Needs formal/lean/.lake/build/bin/lift_oracle (sail_oracle_test.sh builds it).
# Prints `PASS sail_loop_test: ...` (exit 0) or one `FAIL ...` line per difference (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: sail_loop_test.sh OUT_DIR}"
X="$ROOT/formal/lean/.lake/build/bin/lift_oracle"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
[[ -x "$X" ]] || { echo "FAIL sail_loop_test: no $X (run sail_oracle_test.sh first)"; exit 1; }
mkdir -p "$OUT"
n=0; bad=0
while IFS=$'\t' read -r test _verdict _steps _minstret; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  if [[ ! -f "$T/$test" ]]; then echo "FAIL sail_loop_test: no $T/$test"; bad=$((bad + 1)); continue; fi
  a=$("$X" "$T/$test" loop:sail 2>&1 | tail -1)
  b=$("$X" "$T/$test" loop:fuel 2>&1 | tail -1)
  printf '%s\n%s\n' "$a" "$b" >> "$OUT/runs.txt"
  ka=$(awk '{print $2, $4}' <<< "$a")
  kb=$(awk '{print $2, $4}' <<< "$b")
  if [[ "$ka" != "$kb" || -z "$ka" ]]; then
    echo "FAIL sail_loop_test: $test loop:sail '$ka', loop:fuel '$kb'"
    bad=$((bad + 1))
  fi
done < "$HERE/oracle_riscv_tests.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { [[ $n -gt 0 ]] || echo "FAIL sail_loop_test: no test listed"; exit 1; }
echo "PASS sail_loop_test: $n riscv-tests, sailRunN and Sail's loop give the same verdict and minstret"
