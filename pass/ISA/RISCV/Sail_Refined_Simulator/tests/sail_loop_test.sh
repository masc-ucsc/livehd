#!/usr/bin/env bash
# sail_loop_test.sh OUT_DIR: Sail's own generated loop against the oracle's step-by-step driver, on
# every riscv-tests program of oracle_riscv_tests.tsv ($RISCV_TESTS).
#   - `lift_oracle <elf>` runs the step driver: `try_step`, then the clock every two steps, as
#     Sail's C emulator does. The other tests (oracle verdicts, lockstep, commit logs) use it.
#   - `lift_oracle <elf> loop:sail` runs Sail's `loop`: `loop.while_0` with fuel 2^62 (the `while`
#     the backend patch 0002 emits as a total loop).
#   - `lift_oracle <elf> loop:fuel` runs `loop.while_0 max (0, 0)`, the definition the bridge's
#     theorems speak of, with the step limit as fuel.
# All three must give the same verdict and the same minstret. The proofs say that `loop` starts
# with `loop.while_0`'s iterations (LIFTRV32Sail/Sail_Bridge/Loop.lean, `loop_prefix`); this test ties
# the step driver, which the tests use, to the loop the proofs use, and runs the generated loop.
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
: > "$OUT/runs.txt"
n=0; bad=0
while IFS=$'\t' read -r test _verdict _steps _minstret; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  if [[ ! -f "$T/$test" ]]; then echo "FAIL sail_loop_test: no $T/$test"; bad=$((bad + 1)); continue; fi
  d=$("$X" "$T/$test" 2>&1 | tail -1)
  a=$("$X" "$T/$test" loop:sail 2>&1 | tail -1)
  b=$("$X" "$T/$test" loop:fuel 2>&1 | tail -1)
  printf '%s\n%s\n%s\n' "$d" "$a" "$b" >> "$OUT/runs.txt"
  kd=$(awk '{print $2, $4}' <<< "$d")
  ka=$(awk '{print $2, $4}' <<< "$a")
  kb=$(awk '{print $2, $4}' <<< "$b")
  if [[ -z "$kd" || "$ka" != "$kd" || "$kb" != "$kd" ]]; then
    echo "FAIL sail_loop_test: $test step driver '$kd', loop:sail '$ka', loop:fuel '$kb'"
    bad=$((bad + 1))
  fi
done < "$HERE/oracle_riscv_tests.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { [[ $n -gt 0 ]] || echo "FAIL sail_loop_test: no test listed"; exit 1; }
echo "PASS sail_loop_test: $n riscv-tests, Sail's generated loop (loop:sail, loop:fuel) gives the step driver's verdict and minstret"
