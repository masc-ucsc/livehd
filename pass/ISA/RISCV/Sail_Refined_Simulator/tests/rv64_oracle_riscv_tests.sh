#!/usr/bin/env bash
# rv64_oracle_riscv_tests.sh OUT_DIR: lift_oracle64 (Sail's RV64IMAC model with S, U and Sv39, LIFT G5c) on every riscv-tests
# program of oracle_riscv_tests_rv64.tsv
# ($RISCV_TESTS/<test>, riscv-tests' build/isa), each against its expected verdict, steps and
# minstret. Needs formal/lean/.lake/build/bin/lift_oracle64 (rv64_sail_oracle_test.sh builds it).
# Prints `PASS rv64_oracle_riscv_tests: ...` (exit 0) or one `FAIL ...` line per difference (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: rv64_oracle_riscv_tests.sh OUT_DIR}"
X="$ROOT/formal/lean/.lake/build/bin/lift_oracle64"
T="${RISCV_TESTS:?RISCV_TESTS (riscv-tests build/isa) is not set}"
[[ -x "$X" ]] || { echo "FAIL rv64_oracle_riscv_tests: no $X (run rv64_sail_oracle_test.sh first)"; exit 1; }
mkdir -p "$OUT"
n=0; bad=0; npass=0
while IFS=$'\t' read -r test verdict steps minstret; do
  [[ -z "$test" || "$test" == \#* ]] && continue
  n=$((n + 1))
  if [[ ! -f "$T/$test" ]]; then echo "FAIL rv64_oracle_riscv_tests: no $T/$test"; bad=$((bad + 1)); continue; fi
  line=$("$X" "$T/$test" 2>&1 | tail -1)
  echo "$line" >> "$OUT/runs.txt"
  got=$(awk '{sub("steps=","",$3); sub("minstret=","",$4); print $2, $3, $4}' <<< "$line")
  if [[ "$got" != "$verdict $steps $minstret" ]]; then
    echo "FAIL rv64_oracle_riscv_tests: $test got '$got', expected '$verdict $steps $minstret'"
    bad=$((bad + 1))
  fi
  [[ "$verdict" == PASS ]] && npass=$((npass + 1))
done < "$HERE/oracle_riscv_tests_rv64.tsv"
[[ $n -gt 0 && $bad -eq 0 ]] || { [[ $n -gt 0 ]] || echo "FAIL rv64_oracle_riscv_tests: no test listed"; exit 1; }
echo "PASS rv64_oracle_riscv_tests: $n tests as expected ($npass PASS, $((n - npass)) expected failures)"
