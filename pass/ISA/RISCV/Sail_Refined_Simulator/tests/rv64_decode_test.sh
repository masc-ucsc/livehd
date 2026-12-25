#!/usr/bin/env bash
# rv64_decode_test.sh OUT_DIR: the RV64 RV64_Arch_Model's decoder against Sail's (LIFT G5c).
#   1. Sail/intake/fetch_runtime.sh, then lake builds lift_decode64 (LIFTRV64Sail/Sail_Oracle/Decode.lean);
#   2. `lift_decode64`: every opcode × funct3 × funct7 with four register choices and 200,000 random words, with
#      misa.M and misa.A on and off (S on) and with S off, and every compressed parcel with C on: RV64_Arch_Model's decoder gives Sail's
#      instruction on each.
# Prints `PASS rv64_decode_test: ...` (exit 0) or `FAIL rv64_decode_test: ...` (exit 1).
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/../../../../.." && pwd)"
OUT="${1:?usage: rv64_decode_test.sh OUT_DIR}"
mkdir -p "$OUT"
bash "$HERE/../Sail/intake/fetch_runtime.sh" > "$OUT/fetch_runtime.log" 2>&1 || { echo "FAIL rv64_decode_test: fetch_runtime.sh"; exit 1; }
(cd "$ROOT/formal/lean" && lake build lift_decode64) > "$OUT/build.log" 2>&1 \
  || { echo "FAIL rv64_decode_test: lake build lift_decode64 ($OUT/build.log)"; exit 1; }
"$ROOT/formal/lean/.lake/build/bin/lift_decode64" > "$OUT/decode.txt" 2>&1
line=$(tail -1 "$OUT/decode.txt")
[[ "$line" == "PASS lift_decode64: "* ]] || { cat "$OUT/decode.txt" | head -25; echo "FAIL rv64_decode_test: $line"; exit 1; }
echo "PASS rv64_decode_test: ${line#PASS lift_decode64: }"
