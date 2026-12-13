#!/bin/bash
# Run the CVA6 cv64a6_imafdc_sv39 Verilator testharness on one ELF.
#
#   CVA6_WORK=<build folder> run_cva6.sh <elf> <out_dir>
#
# Leaves in <out_dir>:
#   rvfi_trace.txt            one line per RVFI commit (valid or trap), see
#                             rvfi_commit_tracer.sv (this folder) for the format
#   trace_rvfi_hart_00.dasm   stock CVA6 rvfi_tracer output
#   sim.log                   simulator stdout+stderr
#   verdict.txt               "<test> PASS|FAIL(<n>)|TIMEOUT cycles=<n>"
#                             FAIL(<n>): n is what the testbench prints as
#                             "tohost", i.e. tohost>>1 (the failing TESTNUM
#                             for riscv-tests)
#
# Env knobs: TIMEOUT_CYCLES (default 2000000, CVA6's +time_out default),
#            WALL_TIMEOUT seconds (default 1800), SIM (simulator binary).
set -uo pipefail

ROOT=${CVA6_WORK:?CVA6_WORK (the folder build.sh built into) is not set}
SIM=${SIM:-$ROOT/work-ver/Variane_testharness}
TIMEOUT_CYCLES=${TIMEOUT_CYCLES:-2000000}
WALL_TIMEOUT=${WALL_TIMEOUT:-1800}

if [ $# -ne 2 ]; then
  echo "usage: $0 <elf> <out_dir>" >&2
  exit 2
fi
ELF=$(readlink -f "$1")
OUT=$2
TEST=$(basename "$ELF")
[ -f "$ELF" ] || { echo "no such ELF: $ELF" >&2; exit 2; }
[ -x "$SIM" ] || { echo "no simulator: $SIM (run build.sh)" >&2; exit 2; }

export TMPDIR=$ROOT/tmp
mkdir -p "$OUT" "$TMPDIR"
OUT=$(readlink -f "$OUT")
rm -f "$OUT/rvfi_trace.txt" "$OUT/trace_rvfi_hart_00.dasm" "$OUT/sim.log" "$OUT/verdict.txt"

# The stock tracer writes trace_rvfi_hart_00.dasm into the cwd.
cd "$OUT" || exit 2
# As CVA6's verif/sim veri-testharness target: ELF first, plusargs after it.
# +debug_disable=1 keeps the SimDTM from halting the hart; +elf_file lets the
# stock tracer find `tohost` (end of test = RVFI store to tohost with bit 0).
nice -n 10 timeout "$WALL_TIMEOUT" "$SIM" "$ELF" \
  +elf_file="$ELF" +debug_disable=1 +time_out="$TIMEOUT_CYCLES" \
  +rvfi_trace="$OUT/rvfi_trace.txt" > "$OUT/sim.log" 2>&1
RC=$?

LINE=$(grep -a -E '\*\*\* (SUCCESS|FAILED) \*\*\*' "$OUT/sim.log" | tail -1)
CYC=$(echo "$LINE" | sed -n 's/.* after \([0-9]*\) cycles.*/\1/p')
TOHOST=$(echo "$LINE" | sed -n 's/.*(tohost = \([0-9-]*\).*/\1/p')
if echo "$LINE" | grep -q 'SUCCESS'; then
  V=PASS
elif echo "$LINE" | grep -q 'FAILED'; then
  # +time_out expiry: the stock tracer drives exit_o = 0xffffffff
  if [ "$TOHOST" = 2147483647 ]; then V=TIMEOUT; else V="FAIL($TOHOST)"; fi
elif [ $RC -eq 124 ]; then
  V=TIMEOUT; CYC=${CYC:-unknown}
else
  V="FAIL(rc=$RC)"; CYC=${CYC:-unknown}
fi
echo "$TEST $V cycles=${CYC:-unknown}" > "$OUT/verdict.txt"
cat "$OUT/verdict.txt"
