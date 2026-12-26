#!/usr/bin/env bash
set -uo pipefail
# Adversarial controls for pass/lean/scripts/axiom_audit.py.
#
# A gate nobody has tried to defeat is a gate nobody knows the strength of. The
# original audit was a LINE COUNT and passed controls 1-8; controls 9-13 are
# holes found in the replacement after it shipped. Each is a way an artifact
# could claim a proof it does not have, and each must be refused FOR ITS OWN
# REASON: a control refused for another one (a fresh export's report without
# --artifact is refused by the R13.1 guard whatever else it says) tests nothing.
#
# Usage: axiom_audit_controls.sh <verified.log> <VerifiedTop> <verified.lean>
#                                [<legacy.log> <LegacyTop> <legacy.lean>]
# run_tier.sh full gives it a fresh verified_compiler export and a fresh legacy
# export with its bridge and chunked well-formedness proof, each with its log.

R="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
AUDIT="$R/pass/lean/scripts/axiom_audit.py"
GOOD="${1:?usage: axiom_audit_controls.sh <verified.log> <Top> <artifact.lean> [<legacy.log> <Top> <artifact.lean>]}"
TOP="${2:?}"
ART="${3:?}"
LGOOD="${4:-}"; LTOP="${5:-}"; LART="${6:-}"
TD="${TMPDIR:-$R/generated/pass_lean_runtime_tmp}"
mkdir -p "$TD" && T="$(mktemp -d "$TD/axctl.XXXXXX")" || { echo "FAIL: no scratch folder under $TD"; exit 2; }
trap 'rm -rf "$T"' EXIT
rc=0

reject() {  # <name> <needle: what the refusal must say> <log> [extra args...]
  local n="$1" want="$2" l="$3" out; shift 3
  if out="$(python3 -I "$AUDIT" "$l" "$@" 2>&1)"; then
    echo "FAIL: control '$n' was ACCEPTED; the auditor does not catch it"; rc=1
  elif ! grep -qF -- "$want" <<<"$out"; then
    echo "FAIL: control '$n' was refused for another reason: $(grep -m1 '^FAIL' <<<"$out")"; rc=1
  else
    echo "ok: $n rejected"
  fi
}
accept() {  # <name> <log> [extra args...]
  local n="$1" l="$2"; shift 2
  if python3 -I "$AUDIT" "$l" "$@" >/dev/null 2>&1; then
    echo "ok: $n accepted"
  else
    echo "FAIL: genuine '$n' was REJECTED -- the auditor is too strict"; rc=1
    python3 -I "$AUDIT" "$l" "$@" 2>&1 | head -3 | sed 's/^/      /'
  fi
}

# --- 1-8: report-level attacks ------------------------------------------
head -1 "$GOOD"                                   > "$T/c1_missing.log"
sed "s/${TOP}_step_correct/foo_bar/"      "$GOOD" > "$T/c2_wrongname.log"
sed "s/Quot.sound/MyEvilAxiom/"           "$GOOD" > "$T/c3_customax.log"
sed "s/Quot.sound/sorryAx/"               "$GOOD" > "$T/c4_importedsorry.log"
grep -v 'clock_bounds._native'            "$GOOD" > "$T/c6_nobounds.log"
# A native fact of an unexpected proposition, added to every report (a fresh export
# cites no native fact, so renaming `_compiles._native` would change nothing).
sed "s/Quot\.sound/Quot.sound, ${TOP}_arbitrary_false._native.native_decide.ax_1_1/" \
                                          "$GOOD" > "$T/c7_fakenative.log"
sed "s/Quot.sound/Lean.trustCompiler/"    "$GOOD" > "$T/c8_trustaxiom.log"
{
  echo "'${TOP}_step_correct' depends on axioms: [propext, Classical.choice,"
  echo "  Quot.sound, ${TOP}_compiles._native.native_decide.ax_1_1]"
  echo "'${TOP}_step_legacy_correct' depends on axioms: [propext, Classical.choice,"
  echo "  Quot.sound, ${TOP}_compiles._native.native_decide.ax_1_1,"
  echo "  ${TOP}_clock_bounds._native.native_decide.ax_1_1, SmuggledAxiom]"
} > "$T/c5_wrapped.log"
# Report only (no --artifact): without the source, `_step_legacy_correct` must cite the
# `_clock_bounds` native fact (R13.1), which is what c6 removes.
while IFS='|' read -r c want; do
  reject "$c" "$want" "$T/$c.log" "$TOP" --mode verified
done <<CONTROLS
c1_missing|no axiom report for required obligation \`${TOP}_step_legacy_correct\`
c2_wrongname|no axiom report for required obligation \`${TOP}_step_correct\`
c3_customax|depends on axiom \`MyEvilAxiom\`
c4_importedsorry|\`sorryAx\` appears in the typecheck output
c5_wrapped|depends on axiom \`SmuggledAxiom\`
c6_nobounds|does not cite the \`_clock_bounds\` native fact
c7_fakenative|cites native fact \`${TOP}_arbitrary_false._native
c8_trustaxiom|depends on axiom \`Lean.trustCompiler\`
CONTROLS

# --- 9: the VACUOUS pass -------------------------------------------------
# An artifact proving only `Unrecognized : True`. The queue once audited an
# unrecognized mode with `--required ""`, and every other condition then passed,
# so it could print PROVEN. The queue now derives the scope from the artifact,
# and a DERIVED scope always asks something (c9_vacuous_derived).
#
# An EXPLICIT `--required ""` is a declared scope, on purpose: the replay
# orchestrator's fast-only legacy mode emits no refinement theorem, passes it,
# and records TYPECHECKED, never PROVEN. So the vacuous artifact is accepted
# under it only as that scope, the PASS line saying so (c9_vacuous_explicit),
# and the scope keeps every other check: a non-standard axiom, a `sorryAx` and
# an audit of a theorem the file does not declare are refused (c9_explicit_*).
cat > "$T/c9_vacuous.lean" <<'LEAN'
namespace Unrecognized_Lgraph
theorem Unrecognized_unrelated : True := trivial
#print axioms Unrecognized_unrelated
end Unrecognized_Lgraph
LEAN
echo "'Unrecognized_Lgraph.Unrecognized_unrelated' does not depend on any axioms" > "$T/c9_vacuous.log"
EXPLICIT=(Unrecognized --required "" --witnesses auto)
if out="$(python3 -I "$AUDIT" "$T/c9_vacuous.log" "${EXPLICIT[@]}" --artifact "$T/c9_vacuous.lean" 2>&1)" \
   && grep -q '^PASS: .*typecheck only, declared scope: no required obligations' <<<"$out" \
   && ! grep -q 'obligation(s)' <<<"$out"; then
  echo "ok: c9_vacuous_explicit accepted only as a declared typecheck-only scope"
else
  echo "FAIL: c9_vacuous_explicit: not accepted as a declared typecheck-only scope: $(head -1 <<<"$out")"; rc=1
fi
echo "'Unrecognized_Lgraph.Unrecognized_unrelated' depends on axioms: [propext, MyEvilAxiom]" > "$T/c9_customax.log"
echo "'Unrecognized_Lgraph.Unrecognized_unrelated' depends on axioms: [sorryAx]" > "$T/c9_sorry.log"
sed 's/^#print axioms Unrecognized_unrelated$/#print axioms Unrecognized_ghost/' "$T/c9_vacuous.lean" > "$T/c9_ghost.lean"
reject c9_explicit_customax "depends on axiom \`MyEvilAxiom\`" "$T/c9_customax.log" \
  "${EXPLICIT[@]}" --artifact "$T/c9_vacuous.lean"
reject c9_explicit_sorry "\`sorryAx\` appears" "$T/c9_sorry.log" "${EXPLICIT[@]}" --artifact "$T/c9_vacuous.lean"
reject c9_explicit_undeclared "audits \`Unrecognized_ghost\`, which it does not declare" "$T/c9_vacuous.log" \
  "${EXPLICIT[@]}" --artifact "$T/c9_ghost.lean"
reject c9_vacuous_derived "no axiom report for required obligation \`Unrecognized_comb_refines_fast\`" \
  "$T/c9_vacuous.log" Unrecognized --artifact "$T/c9_vacuous.lean"

# --- 10: a NAMESPACE SPOOF ----------------------------------------------
# A suffix match would accept `evil.<Top>_step_correct`. The namespace is read
# from the artifact, so a report under any other namespace is not the obligation.
sed "s/^'/'evil./" "$GOOD" > "$T/c10_nsspoof.log"
reject c10_nsspoof "no axiom report for required obligation" "$T/c10_nsspoof.log" "$TOP" \
  --mode verified --artifact "$ART"

# --- 11-12: legacy SCOPE, only when a legacy fixture is supplied ---------
if [[ -n "$LGOOD" && -r "$LGOOD" && -r "$LART" ]]; then
  accept c0_legacy_genuine "$LGOOD" "$LTOP" --artifact "$LART"
  # A SEQUENTIAL design missing `_next_refines_fast` must FAIL, not be quietly
  # downgraded to "combinational, so next was never required".
  if grep -q "^structure ${LTOP}_state" "$LART"; then
    grep -v "${LTOP}_next_refines_fast" "$LGOOD" > "$T/c11_partial.log"
    reject c11_partial_sequential "no axiom report for required obligation \`${LTOP}_next_refines_fast\`" \
      "$T/c11_partial.log" "$LTOP" --artifact "$LART"
  else
    echo "skip: c11 needs a SEQUENTIAL legacy fixture (no ${LTOP}_state)"
  fi
  # An artifact with a graph certificate must prove its well-formedness.
  grep -v "${LTOP}_graphCert_wf" "$LGOOD" > "$T/c12_nowf.log"
  reject c12_missing_graphcert_wf "no axiom report for required obligation \`${LTOP}_graphCert_wf\`" \
    "$T/c12_nowf.log" "$LTOP" --artifact "$LART"
else
  echo "skip: c11/c12 need a legacy fixture (pass log, Top, artifact as \$4-\$6)"
fi

# --- 13: a KERNEL-proved clock-bound witness that the legacy theorem does not use ---
# An artifact proving `_clock_bounds` in the kernel (`clock_bounds_of_check`) leaves no native
# fact in the report, so the R13.1 guard reads the source: a `_step_legacy_correct` whose proof
# does not name `<Top>_clock_bounds` must be refused.
if grep -q "clock_bounds_of_check" "$ART"; then
  sed "/^theorem ${TOP}_step_legacy_correct/,/^\$/ s/${TOP}_clock_bounds/${TOP}_bounds_from_compile/g" "$ART" > "$T/c13_unused.lean"
  reject c13_kernel_bounds_unused "does not show its proof using \`${TOP}_clock_bounds\`" \
    "$GOOD" "$TOP" --mode verified --artifact "$T/c13_unused.lean"
else
  echo "skip: c13 needs an artifact whose clock bounds are kernel-proved (clock_bounds_of_check)"
fi

accept genuine_verified "$GOOD" "$TOP" --mode verified --artifact "$ART"
[[ $rc -eq 0 ]] && echo "PASS: every control rejected, every genuine artifact accepted"
exit $rc
