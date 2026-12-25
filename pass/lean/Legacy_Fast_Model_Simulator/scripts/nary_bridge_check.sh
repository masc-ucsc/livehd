#!/usr/bin/env bash
set -euo pipefail

# Self-contained emitter fixtures: no benchmark checkout or external RTL.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../../.." && pwd)"
OUT="${OUT:-$ROOT/generated/nary_bridge_check}"
: "${TEST_BIN:?set TEST_BIN to the built pass/lean legacy_model_test binary}"
LAKE="${LAKE:-lake}"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"
CASE_DIR="$(mktemp -d "$OUT/fixtures.XXXXXXXX")"
export TMPDIR="$CASE_DIR/runtime_tmp" TMP="$CASE_DIR/runtime_tmp" TEMP="$CASE_DIR/runtime_tmp"
mkdir -p "$TMPDIR"
LHD_LEAN_NARY_BRIDGE_OUTPUT="$CASE_DIR" LHD_LEAN_OR_BRIDGE_OUTPUT="$CASE_DIR" LHD_LEAN_MUL_BRIDGE_OUTPUT="$CASE_DIR" \
  LHD_LEAN_SEXT_BRIDGE_OUTPUT="$CASE_DIR" \
  "$TEST_BIN" \
  --gtest_filter=LegacyModel.NaryMixedWidthBridgeFixtures:LegacyModel.LargeOrBridgeFixtures:LegacyModel.MulBridgeFixtures:LegacyModel.SextBridgeFixtures >"$CASE_DIR/generate.log" 2>&1
fixtures=("$CASE_DIR/"*_Lgraph.lean)
if [[ "${#fixtures[@]}" != 22 ]]; then
  echo "FAIL: expected 22 fresh fold fixtures; see $CASE_DIR/generate.log" >&2
  exit 1
fi
cd "$ROOT/formal/lean"
LEAN_NUM_THREADS="${LEAN_NUM_THREADS:-8}" "$LAKE" build \
  LeanSemanticPrimitives.Translation.NaryBridge LeanSemanticPrimitives.Translation.OrBridge \
  LeanSemanticPrimitives.Translation.MulBridge LeanSemanticPrimitives.Translation.SextBridge \
  LeanSemanticPrimitives.Translation.LegacyCertWF LeanSemanticPrimitives.Translation.DenseSlots \
  LeanSemanticPrimitives.Projection.AxiomGate \
  >"$CASE_DIR/library.log" 2>&1
for fixture in "${fixtures[@]}"; do
  base="$(basename "$fixture" _Lgraph.lean)"
  grep -q "^#audit_axioms ${base}_graphCert_wf$" "$fixture"
  grep -q "^#audit_axioms ${base}_comb_refines_fast$" "$fixture"
  if ! /usr/bin/time -v -o "$CASE_DIR/$base.time" "$LAKE" env lean -j 4 "$fixture" \
      >"$CASE_DIR/$base.log" 2>&1; then
    echo "FAIL: $base; see $CASE_DIR/$base.log" >&2
    exit 1
  fi
  if grep -q 'sorry' "$CASE_DIR/$base.log"; then
    echo "FAIL: sorry in $base" >&2
    exit 1
  fi
  for theorem in graphCert_wf comb_refines_fast; do
    grep -q "'${base}_Lgraph.${base}_${theorem}' .*axioms" "$CASE_DIR/$base.log"
  done
  echo "PASS: $base (full WF and all-input bridge)"
done
if grep -q native_decide "${fixtures[@]}"; then
  echo "FAIL: a fixture uses native_decide" >&2
  exit 1
fi
# Control: the same file with one WF decision by native_decide must fail at the axiom gate.
ctl="$CASE_DIR/native_ctl/sum_three_Lgraph.lean"
mkdir -p "$(dirname "$ctl")"
sed 's/\(_wf_aligned : .*\) := by decide +kernel$/\1 := by native_decide/' \
  "$CASE_DIR/sum_three_Lgraph.lean" > "$ctl"
grep -q '_wf_aligned : .* := by native_decide' "$ctl" || { echo "FAIL: control not made from sum_three" >&2; exit 1; }
if "$LAKE" env lean -j 4 "$ctl" > "$CASE_DIR/native_ctl.log" 2>&1; then
  echo "FAIL: control with native_decide elaborated; see $CASE_DIR/native_ctl.log" >&2
  exit 1
fi
grep -q "axiom gate: 'sum_three_Lgraph.sum_three_graphCert_wf' depends on non-admitted axioms" "$CASE_DIR/native_ctl.log" \
  || { echo "FAIL: control failed for another reason; see $CASE_DIR/native_ctl.log" >&2; exit 1; }
echo "control: native_decide in sum_three's WF proof fails the axiom gate"
echo "All 22 fold fixtures passed; logs and time/RSS: $CASE_DIR"
echo "The WF checks and the bridge's graph facts are kernel decisions (decide +kernel), and both pass the axiom gate."
