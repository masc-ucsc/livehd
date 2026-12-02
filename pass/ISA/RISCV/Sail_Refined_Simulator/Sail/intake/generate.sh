#!/usr/bin/env bash
# generate.sh: regenerate the Lean RV32IMC model (../model) from Sail RISC-V with Sail's Lean backend.
#
#   generate.sh OUT_DIR             generate into OUT_DIR/LeanRV32IMC{.lean,/}, with patches/model applied
#   generate.sh OUT_DIR --install   the same, then replace ../model's tree with it
#
# Needs (INTAKE.md says how to build each):
#   SAIL_ROOT   a build of Sail at 0f70ee47 with patches/sail applied (`dune build` done)
#   SAIL_RISCV  a checkout of sail-riscv at e4e8d7d (unpatched; patches/sail-riscv is applied to a copy)
#   z3 on PATH  (5.4.1 was used; the queries of this configuration are memoized in sail_smt_cache.db)
#
# The generated model is executable Lean: no --lean-noncomputable, no --lean-partial-function.
# Writes only under OUT_DIR (and ../model with --install). Exit 0 on success, 2 when an input is
# missing (check_intake.sh reports that as SKIP), 1 on any other failure.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${1:?usage: generate.sh OUT_DIR [--install]}"
INSTALL="${2:-}"
SAIL_ROOT="${SAIL_ROOT:-}"
SAIL_RISCV="${SAIL_RISCV:-}"
SAIL_BIN="$SAIL_ROOT/_build/default/src/bin/sail.exe"
PLUGIN="$SAIL_ROOT/_build/default/src/sail_lean_backend/sail_plugin_lean.cmxs"
[[ -n "$SAIL_ROOT" && -x "$SAIL_BIN" && -f "$PLUGIN" ]] || { echo "generate: no Sail build (SAIL_ROOT)"; exit 2; }
[[ -n "$SAIL_RISCV" && -f "$SAIL_RISCV/model/riscv.sail_project" ]] || { echo "generate: no sail-riscv (SAIL_RISCV)"; exit 2; }
command -v z3 > /dev/null || { echo "generate: no z3 on PATH"; exit 2; }

MODULES=(I_insts M_insts Zicsr_insts Zicntr Zifenci Zca lift_ext_off postlude termination_lift main)
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
rm -rf "$OUT/sail-riscv" "$OUT/gen" "$OUT/tmp"
mkdir -p "$OUT/gen" "$OUT/tmp"
cp -r "$SAIL_RISCV" "$OUT/sail-riscv"
for p in "$HERE"/patches/sail-riscv/*.patch; do patch -s -p1 -d "$OUT/sail-riscv" < "$p"; done
# the memo cache is updated by Sail: work on a copy, so the tracked file never changes
cp "$HERE/sail_smt_cache.db" "$OUT/tmp/sail_smt_cache.db"
export SAIL_DIR="$SAIL_ROOT" TMPDIR="$OUT/tmp"
COMMON=(--strict-var --strict-bitvector --strict-exponentials --require-version 0.19.1
        --config "$HERE/configs/rv32imc_lift.json" --memo-z3 --memo-z3-path "$OUT/tmp/sail_smt_cache.db")
(
  cd "$OUT/sail-riscv/model"
  "$SAIL_BIN" "${COMMON[@]}" riscv.sail_project --variable "TERMINATION_FILE = false" "${MODULES[@]}" \
    --list-files > "$OUT/selected_files.txt"
  "$SAIL_BIN" --plugin "$PLUGIN" "${COMMON[@]}" --lean --lean-output-dir "$OUT/gen" --lean-force-output \
    --lean-non-beq-type instruction --lean-lib-path "$OUT/lean-sail-unused" \
    --lean-import-file "$HERE/RiscvExtrasLIFT.lean" -o LeanRV32IMC \
    riscv.sail_project --variable "TERMINATION_FILE = false" "${MODULES[@]}"
)
cmp -s "$OUT/selected_files.txt" "$HERE/selected_files.txt" ||
  echo "generate: NOTE the selected Sail files differ from selected_files.txt"
G="$OUT/gen/LeanRV32IMC"
for p in "$HERE"/patches/model/*.patch; do patch -s -p1 -d "$G" < "$p"; done
echo "generated $(find "$G/LeanRV32IMC" -name '*.lean' | wc -l) modules under $G"
if [[ "$INSTALL" == "--install" ]]; then
  M="$(cd "$HERE/.." && pwd)/model"
  rm -rf "$M/LeanRV32IMC"
  mkdir -p "$M"
  cp "$G/LeanRV32IMC.lean" "$M/"
  cp -r "$G/LeanRV32IMC" "$M/"
  echo "installed into $M"
fi
