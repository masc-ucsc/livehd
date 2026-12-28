#!/usr/bin/env bash
# audit_controls_test.sh static_gate_policy|axiom_audit_controls: the adversarial controls of the
# verified_compiler static gates and of the axiom audit, on fresh exports (run_tier.sh full, one test
# each).
#
# lhd exports the toys in fixtures/audit_controls_test/ as the emitter writes them today:
#   ram_reg_test    a register, a memory and an adder: verified_compiler, and legacy with its bridge
#                   and the chunked well-formedness proof (formal.lean.cert_wf=chunked)
#   const_out_test  every output an input or a constant: sources and no nodes (verified_compiler)
#
#   static_gate_policy    Lgraph_IR_Semantics_Simulator/tests/d4/static_gate_policy_controls.sh with both
#                         verified exports: every control refused for its reason, and each export
#                         passing vc_gates.py and failing it once a theorem naming <Top>_residual is
#                         appended
#   axiom_audit_controls  scripts/axiom_audit_controls.sh with ram_reg_test's verified and legacy exports,
#                         each typechecked by lake (the modules they import built first, incrementally):
#                         every control refused for its reason, both exports accepted, and no control
#                         skipped (c11 and c12 need the legacy export, c13 kernel-proved clock bounds)
#
# The last line is `PASS audit_controls_test <which>: ...` or `FAIL audit_controls_test <which>: ...`.
# Environment: LHD (default bazel-bin/lhd/lhd), OUT (default generated/audit_controls_test/<which>),
# LAKE (default lake). Lean runs in formal/lean, where the Lean pin is.
set -uo pipefail
WHICH="${1:-}"
case "$WHICH" in
  static_gate_policy|axiom_audit_controls) ;;
  *) echo "usage: audit_controls_test.sh static_gate_policy|axiom_audit_controls" >&2; exit 2 ;;
esac
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$SCRIPT_DIR/../../../.." && pwd)"
L="$ROOT/formal/lean"
FIX="$SCRIPT_DIR/fixtures/audit_controls_test"
OUT="${OUT:-$ROOT/generated/audit_controls_test/$WHICH}"
LHD="${LHD:-$ROOT/bazel-bin/lhd/lhd}"
LAKE="${LAKE:-lake}"
fail() { echo "FAIL audit_controls_test $WHICH: $*"; exit 1; }
[[ -x "$LHD" ]] || fail "no lhd at $LHD"
rm -rf -- "$OUT"
mkdir -p "$OUT/tmp"
export TMPDIR="$OUT/tmp"

# export_toy <top> <name> <lhd --set ...>: lhd's Lean export of fixtures/audit_controls_test/<top>.sv,
# into $OUT/<name>/<top>_Lgraph.lean
export_toy() {
  local top=$1 name=$2
  shift 2
  if [[ ! -d "$OUT/lg_$top" ]]; then
    "$LHD" compile "$FIX/$top.sv" --reader yosys-slang --top "$top" --set yosys.setundef=zero --set yosys.split_registers=false \
      --emit-dir "lg:$OUT/lg_$top" --workdir "$OUT/cw_$top" > "$OUT/compile_$top.log" 2>&1 \
      || { tail -5 "$OUT/compile_$top.log"; fail "lhd compile of $top.sv (log $OUT/compile_$top.log)"; }
  fi
  "$LHD" compile "lg:$OUT/lg_$top" --top "$top" --workdir "$OUT/w_$name" --emit-dir "lean:$OUT/$name" "$@" \
    > "$OUT/$name.log" 2>&1 \
    || { grep -o '"message":"[^"]*' "$OUT/$name.log" | head -3; fail "the Lean export $name (log $OUT/$name.log)"; }
  [[ -s "$OUT/$name/${top}_Lgraph.lean" ]] || fail "the Lean export $name wrote no ${top}_Lgraph.lean"
  echo "exported $name: $OUT/$name/${top}_Lgraph.lean"
}

VC=(--set formal.lean.mode=verified_compiler)
export_toy ram_reg_test vc_ram "${VC[@]}"
V="$OUT/vc_ram/ram_reg_test_Lgraph.lean"

if [[ "$WHICH" == static_gate_policy ]]; then
  export_toy const_out_test vc_const "${VC[@]}"
  C="$OUT/vc_const/const_out_test_Lgraph.lean"
  n=$(grep -c 'origin :=' "$C")
  [[ "$n" -eq 0 ]] || fail "const_out_test's certificate has $n nodes; the source-only case needs none"
  bash "$ROOT/pass/lean/Lgraph_IR_Semantics_Simulator/tests/d4/static_gate_policy_controls.sh" \
    "$V" ram_reg_test "$C" const_out_test > "$OUT/controls.log" 2>&1
  rc=$?
  cat "$OUT/controls.log"
  [[ $rc -eq 0 ]] && grep -q '^ALL CONTROLS PASS$' "$OUT/controls.log" \
    || fail "static_gate_policy_controls.sh: $(grep -m1 -E '^FAIL|FATAL' "$OUT/controls.log")"
  for t in ram_reg_test const_out_test; do
    grep -q "^PASS  $t: the fresh artifact (.*) passes the canonical gate$" "$OUT/controls.log" \
      && grep -q "^PASS  $t: the fresh artifact with a multi-line theorem naming ${t}_residual FAILS$" "$OUT/controls.log" \
      || fail "the controls did not check the fresh export $t"
  done
  echo "PASS audit_controls_test static_gate_policy: $(grep -c '^PASS ' "$OUT/controls.log") checks passed;" \
    "$(grep -o 'ram_reg_test: the fresh artifact ([^)]*)' "$OUT/controls.log" | sed 's/: the fresh artifact / /')," \
    "$(grep -o 'const_out_test: the fresh artifact ([^)]*)' "$OUT/controls.log" | sed 's/: the fresh artifact / /')"
  exit 0
fi

# axiom_audit_controls
export_toy ram_reg_test legacy_ram --set formal.lean.emit_cert=true --set formal.lean.emit_fast_bridge=true \
  --set formal.lean.cert_wf=chunked
G="$OUT/legacy_ram/ram_reg_test_Lgraph.lean"
grep -q '^structure ram_reg_test_state ' "$G" && grep -q '^theorem ram_reg_test_graphCert_wf ' "$G" \
  || fail "the legacy export has no ram_reg_test_state or no ram_reg_test_graphCert_wf"
# the modules the two exports import, built by lake (a no-op when they are current)
mapfile -t mods < <(sed -n 's/^import //p' "$V" "$G" | sort -u)
(cd "$L" && "$LAKE" build "${mods[@]}") > "$OUT/lake.log" 2>&1 \
  || { tail -5 "$OUT/lake.log"; fail "lake build of ${mods[*]} (log $OUT/lake.log)"; }
for n in vc_ram legacy_ram; do
  (cd "$L" && "$LAKE" env lean "$OUT/$n/ram_reg_test_Lgraph.lean") > "$OUT/$n.typecheck.log" 2>&1 \
    || { grep -m3 error "$OUT/$n.typecheck.log"; fail "$n does not typecheck (log $OUT/$n.typecheck.log)"; }
  grep -q 'depends on axioms' "$OUT/$n.typecheck.log" || fail "$n's typecheck printed no axiom report"
done
bash "$ROOT/pass/lean/scripts/axiom_audit_controls.sh" "$OUT/vc_ram.typecheck.log" ram_reg_test "$V" \
  "$OUT/legacy_ram.typecheck.log" ram_reg_test "$G" > "$OUT/controls.log" 2>&1
rc=$?
cat "$OUT/controls.log"
[[ $rc -eq 0 ]] && grep -q '^PASS: every control rejected, every genuine artifact accepted$' "$OUT/controls.log" \
  || fail "axiom_audit_controls.sh: $(grep -m1 -E '^FAIL' "$OUT/controls.log")"
! grep -q '^skip:' "$OUT/controls.log" || fail "a control did not run: $(grep -m1 '^skip:' "$OUT/controls.log")"
echo "PASS audit_controls_test axiom_audit_controls: $(grep -c '^ok: .* rejected$' "$OUT/controls.log") controls" \
  "refused for their reasons, $(grep -c '^ok: .* accepted' "$OUT/controls.log") accepted (the verified and legacy" \
  "exports, the explicit empty scope as typecheck only)"
