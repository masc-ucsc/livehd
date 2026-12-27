#!/usr/bin/env bash
set -euo pipefail
# isa_desc_selftest.sh [OUT]: the ISA description format (pass/ISA/Shared/LIFT/Desc) on its toy fixtures
# (LIFT.Desc.Fixture: the toy ISA, its extension, a clashing module and ten programs assembled in Lean;
# tests/fixtures/isa_desc: the three as text, and each program's known trace). Needs no lhd and no
# toolchain but Lean.
#
#   1. isa_desc_selftest.lean (interpreted): each text fixture is the render of its Lean term and reads
#      back to it; the toy is well-formed and the extension fits it; the clashing module and 23 mutants of
#      the toy and of the extension are each refused by the fault named for them; the ten programs run to
#      their traces on the toy, the toy read from text, and the toy with the extension (Lean and text),
#      from their images and from the `$readmemh` files it writes to OUT
#   2. isa_ref_run (the reference simulator's driver, interpreted) on the text fixtures: each program's
#      output is its trace, on the toy alone and composed with the extension (the irq program with
#      set:irq=1); the MAC program on the toy with the extension and on the toy without it
#   3. controls: the clashing module is refused (exit 2, clashEncoding); a description whose body names an
#      undeclared state element is refused (exit 2, undeclared); a truncated description is refused
#      (exit 2); the trace comparison fails on a trace with one value changed
# The kernel checks of the fixtures (toy_wf, toyMac_ok, toyWithMac_wf, toyClash_faults, toy_exits,
# toyWithMac_exits, toy_text, toyMac_text, toyClash_text) run when .build-proj.sh builds
# LIFT.Desc.Fixture.Toy.
#
# Runs against formal/lean/.olean-dev (formal/lean/.build-proj.sh). OUT: the work folder.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
OUT="${1:-${OUT:-$ROOT/generated/isa_desc_selftest}}"
FX="$SCRIPT_DIR/fixtures/isa_desc"
DRV="$SCRIPT_DIR/../sim/isa_ref_run.lean"
bash "$ROOT/pass/lean/tools/tests/check_fresh.sh" "$ROOT" || exit 1
rm -rf -- "$OUT"
mkdir -p "$OUT"
lean_run() { (cd "$ROOT/formal/lean" && LEAN_PATH="$PWD/.olean-dev" lean --run "$@"); }

# 1. the Lean self-test
lean_run "$SCRIPT_DIR/isa_desc_selftest.lean" "$FX" "$OUT" > "$OUT/selftest.log" 2>&1 || true
grep -q '^PASS isa_desc_selftest: ' "$OUT/selftest.log" \
  || { tail -20 "$OUT/selftest.log"; echo "FAIL: isa_desc_selftest.lean (log $OUT/selftest.log)"; exit 1; }
echo "ok: $(grep '^PASS isa_desc_selftest: ' "$OUT/selftest.log" | sed 's/^PASS isa_desc_selftest: //') (isa_desc_selftest.lean)"

# 2. the driver on the text fixtures
N=0
drive() { # <expected trace> <expected exit> <args...>: the driver's output is the trace, with the exit code
  local want=$1 rc_want=$2 rc; shift 2
  N=$((N + 1))
  lean_run "$DRV" "$@" > "$OUT/run_$N.out" 2> "$OUT/run_$N.err" && rc=0 || rc=$?
  if [[ "$rc" != "$rc_want" ]] || ! cmp -s "$OUT/run_$N.out" "$want"; then
    head -5 "$OUT/run_$N.err"; diff "$want" "$OUT/run_$N.out" | head -5 || true
    echo "FAIL: isa_ref_run $* -- expected $(basename "$want") and exit $rc_want, got exit $rc"; exit 1
  fi
}
for p in p_arith p_loop p_sys p_mem p_illegal p_nopattern p_fetchfault p_jump; do
  drive "$FX/$p.trace" 0 "$FX/toy_isa.sexp" "$OUT/$p.hex" fuel:50
  drive "$FX/$p.trace" 0 "$FX/toy_isa.sexp" "$FX/toy_mac.sexp" "$OUT/$p.hex" fuel:50
done
drive "$FX/p_irq.trace" 0 "$FX/toy_isa.sexp" "$OUT/p_irq.hex" fuel:50 set:irq=1
drive "$FX/p_irq.trace" 0 "$FX/toy_isa.sexp" "$FX/toy_mac.sexp" "$OUT/p_irq.hex" fuel:50 set:irq=1
drive "$FX/p_mac.trace" 0 "$FX/toy_isa.sexp" "$FX/toy_mac.sexp" "$OUT/p_mac.hex" fuel:50
drive "$FX/p_mac_base.trace" 0 "$FX/toy_isa.sexp" "$OUT/p_mac.hex" fuel:30
RUNS=$N
echo "ok: isa_ref_run gives the known trace on $RUNS runs"

# 3. controls
refused() { # <what> <pattern> <args...>: the driver exits 2 and says <pattern>
  local what=$1 pat=$2 rc; shift 2
  N=$((N + 1))
  lean_run "$DRV" "$@" > "$OUT/run_$N.out" 2> "$OUT/run_$N.err" && rc=0 || rc=$?
  if [[ "$rc" != 2 ]] || ! grep -q -- "$pat" "$OUT/run_$N.err"; then
    cat "$OUT/run_$N.err" | head -5; echo "FAIL: control ($what): expected exit 2 and '$pat', got exit $rc"; exit 1
  fi
  echo "ok: control ($what) refused: $(grep -m1 -- "$pat" "$OUT/run_$N.err" | sed 's/^ *//')"
}
refused "the clashing module" "clashEncoding:" "$FX/toy_isa.sexp" "$FX/toy_clash.sexp" "$OUT/p_arith.hex"
sed 's/(wsreg f (call flags/(wsreg g (call flags/' "$FX/toy_isa.sexp" > "$OUT/undeclared.sexp"
cmp -s "$FX/toy_isa.sexp" "$OUT/undeclared.sexp" && { echo "FAIL: the undeclared-name mutant did not change the text"; exit 1; }
refused "a body naming an undeclared state element" "undeclared:" "$OUT/undeclared.sexp" "$OUT/p_arith.hex"
head -c -3 "$FX/toy_isa.sexp" > "$OUT/truncated.sexp"
refused "a truncated description" "is never closed" "$OUT/truncated.sexp" "$OUT/p_arith.hex"
sed 's/r\[3\]=0x000c/r[3]=0x000d/' "$FX/p_arith.trace" > "$OUT/wrong.trace"
cmp -s "$FX/p_arith.trace" "$OUT/wrong.trace" && { echo "FAIL: the wrong-trace control did not change the trace"; exit 1; }
if (drive "$OUT/wrong.trace" 0 "$FX/toy_isa.sexp" "$OUT/p_arith.hex" fuel:50) > "$OUT/wrong.log" 2>&1; then
  echo "FAIL: control (a wrong trace) passed the comparison"; exit 1
fi
echo "ok: control (a wrong trace) fails the comparison"
echo "PASS isa_desc_selftest: the Lean self-test, $RUNS driver runs, 4 controls"
