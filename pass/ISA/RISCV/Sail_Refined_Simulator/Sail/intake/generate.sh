#!/usr/bin/env bash
# generate.sh: regenerate a Lean RISC-V model (../model) from Sail RISC-V with Sail's Lean backend.
#
#   generate.sh OUT_DIR [--install] [--profile P]
#     generate into OUT_DIR/gen/<NAME>{.lean,/}, with the profile's model patches applied; with --install,
#     then replace ../model's tree of that model with it.
#
# Profiles (the default is rv32imc, so the command lines of LIFT's RV32 route are unchanged):
#   rv32imc   the RV32IMC model LeanRV32IMC (configs/rv32imc_lift.json)
#   rv64imac  the RV64IMAC model LeanRV64IMAC (configs/rv64imac_lift.json; LIFT G5c stage 1)
# Each profile names its configuration, its Sail modules, its import file, its extra sail-riscv patches
# (patches/sail-riscv-<P>, applied after patches/sail-riscv), its model patches (patches/model for rv32imc,
# patches/model-<P> otherwise), its list of selected Sail files and its SMT memo cache.
#
# Needs (INTAKE.md says how to build each):
#   SAIL_ROOT   a build of Sail at 0f70ee47 with patches/sail applied (`dune build` done)
#   SAIL_RISCV  a checkout of sail-riscv at e4e8d7d (unpatched; the patches are applied to a copy)
#   z3 on PATH  (5.4.1 was used; the queries of each configuration are memoized in its cache)
#
# The generated model is executable Lean: no --lean-noncomputable, no --lean-partial-function.
# Writes only under OUT_DIR (and ../model with --install). Exit 0 on success, 2 when an input is
# missing (check_intake.sh reports that as SKIP), 1 on any other failure.
set -euo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT=""; INSTALL=""; PROFILE=rv32imc
while [[ $# -gt 0 ]]; do
  case "$1" in
    --install) INSTALL=--install ;;
    --profile) PROFILE="${2:?--profile needs a name}"; shift ;;
    *) [[ -z "$OUT" ]] || { echo "usage: generate.sh OUT_DIR [--install] [--profile P]"; exit 1; }; OUT="$1" ;;
  esac
  shift
done
[[ -n "$OUT" ]] || { echo "usage: generate.sh OUT_DIR [--install] [--profile P]"; exit 1; }
case "$PROFILE" in
  rv32imc)
    NAME=LeanRV32IMC; CONFIG=rv32imc_lift.json; EXTRAS=RiscvExtrasLIFT.lean
    MODULES=(I_insts M_insts Zicsr_insts Zicntr Zifenci Zca lift_ext_off postlude termination_lift main)
    SELECTED=selected_files.txt; CACHE=sail_smt_cache.db; MPATCH=model ;;
  rv64imac)
    NAME=LeanRV64IMAC; CONFIG=rv64imac_lift.json; EXTRAS=RiscvExtrasLIFT64.lean
    MODULES=(I_insts M_insts Zaamo Zalrsc Zicsr_insts Zicntr Zifenci Zca lift_ext_off postlude termination_lift main)
    SELECTED=selected_files_rv64imac.txt; CACHE=sail_smt_cache_rv64imac.db; MPATCH=model-rv64imac ;;
  *) echo "generate: unknown profile $PROFILE (rv32imc, rv64imac)"; exit 1 ;;
esac
SAIL_ROOT="${SAIL_ROOT:-}"
SAIL_RISCV="${SAIL_RISCV:-}"
SAIL_BIN="$SAIL_ROOT/_build/default/src/bin/sail.exe"
PLUGIN="$SAIL_ROOT/_build/default/src/sail_lean_backend/sail_plugin_lean.cmxs"
[[ -n "$SAIL_ROOT" && -x "$SAIL_BIN" && -f "$PLUGIN" ]] || { echo "generate: no Sail build (SAIL_ROOT)"; exit 2; }
[[ -n "$SAIL_RISCV" && -f "$SAIL_RISCV/model/riscv.sail_project" ]] || { echo "generate: no sail-riscv (SAIL_RISCV)"; exit 2; }
command -v z3 > /dev/null || { echo "generate: no z3 on PATH"; exit 2; }

mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
rm -rf "$OUT/sail-riscv" "$OUT/gen" "$OUT/tmp"
mkdir -p "$OUT/gen" "$OUT/tmp"
cp -r "$SAIL_RISCV" "$OUT/sail-riscv"
shopt -s nullglob
for p in "$HERE"/patches/sail-riscv/*.patch "$HERE"/patches/sail-riscv-"$PROFILE"/*.patch; do
  patch -s -p1 -d "$OUT/sail-riscv" < "$p"
done
shopt -u nullglob
# the memo cache is updated by Sail: work on a copy, so the tracked file never changes
if [[ -f "$HERE/$CACHE" ]]; then cp "$HERE/$CACHE" "$OUT/tmp/sail_smt_cache.db"; fi
export SAIL_DIR="$SAIL_ROOT" TMPDIR="$OUT/tmp"
COMMON=(--strict-var --strict-bitvector --strict-exponentials --require-version 0.19.1
        --config "$HERE/configs/$CONFIG" --memo-z3 --memo-z3-path "$OUT/tmp/sail_smt_cache.db")
(
  cd "$OUT/sail-riscv/model"
  "$SAIL_BIN" "${COMMON[@]}" riscv.sail_project --variable "TERMINATION_FILE = false" "${MODULES[@]}" \
    --list-files > "$OUT/selected_files.txt"
  "$SAIL_BIN" --plugin "$PLUGIN" "${COMMON[@]}" --lean --lean-output-dir "$OUT/gen" --lean-force-output \
    --lean-non-beq-type instruction --lean-lib-path "$OUT/lean-sail-unused" \
    --lean-import-file "$HERE/$EXTRAS" -o "$NAME" \
    riscv.sail_project --variable "TERMINATION_FILE = false" "${MODULES[@]}"
)
cmp -s "$OUT/selected_files.txt" "$HERE/$SELECTED" ||
  echo "generate: NOTE the selected Sail files differ from $SELECTED"
G="$OUT/gen/$NAME"
for p in "$HERE"/patches/"$MPATCH"/*.patch; do patch -s -p1 -d "$G" < "$p"; done
echo "generated $(find "$G/$NAME" -name '*.lean' | wc -l) modules under $G"
if [[ "$INSTALL" == "--install" ]]; then
  M="$(cd "$HERE/.." && pwd)/model"
  rm -rf "${M:?}/$NAME"
  mkdir -p "$M"
  cp "$G/$NAME.lean" "$M/"
  cp -r "$G/$NAME" "$M/"
  echo "installed into $M"
fi
