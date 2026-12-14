/-
  Controls for `Projection.AxiomGate` (D3: the axiom audit as a FAILING gate).

  Kept OUTSIDE the library on purpose: the negative cases need a `sorry`, an
  `axiom` and a `native_decide`, and the library must contain none of them.
  Every expected message is pinned with `#guard_msgs`, so this file compiles
  cleanly exactly when the gate behaves as specified:

    * no axioms / standard axioms             -> printed, accepted
    * `sorryAx`, a user axiom, a `_native` one -> printed AND an error
    * `#audit_axioms_native` admits the `_native` axiom and nothing else
    * a user axiom reached only through an imported structure's constructor
      (fixtures/axiom_gate_controls_test/AxGateStruct.lean): `#print axioms` misses
      it (Lean 4.36 reads the structure's incomplete stored axiom set), the
      gate's own walk finds it -> printed AND an error
    * `walkAxioms`, the walk Compiler/ReifyProof's `auditOrThrow`,
      `audit_axioms` and `d3_proof_gate` call, finds that axiom too, and
      throws on a name that is not in the environment

  Run with `pass/lean/specialization/tests/axiom_gate_controls.sh`, which
  compiles the fixture module first.
-/
import LeanSemanticPrimitives.Projection.AxiomGate
import AxGateStruct

namespace AxiomGateControls

theorem ctlNone : (1 : Nat) = 1 := rfl

theorem ctlStd (p : Prop) : p ∨ ¬p := Classical.em p

theorem ctlSorry : (2 : Nat) = 2 := sorry

axiom ctlAx : (3 : Nat) = 4

theorem ctlUser : (3 : Nat) = 4 := ctlAx

theorem ctlNative : (2 : Nat) + 2 = 4 := by native_decide

theorem ctlNativeSorry : (5 : Nat) = 5 ∧ (2 : Nat) + 2 = 4 := ⟨sorry, ctlNative⟩

/-- Mentions only the imported structure `Capsule`, whose constructor's field type uses
`ctlImportAx`. -/
theorem ctlImported (c : Capsule) : c = c := rfl

end AxiomGateControls

open AxiomGateControls

/-- info: 'AxiomGateControls.ctlNone' does not depend on any axioms -/
#guard_msgs in #audit_axioms ctlNone

/-- info: 'AxiomGateControls.ctlStd' depends on axioms: [propext, Classical.choice, Quot.sound] -/
#guard_msgs in #audit_axioms ctlStd

/--
info: 'AxiomGateControls.ctlSorry' depends on axioms: [sorryAx]
---
error: axiom gate: 'AxiomGateControls.ctlSorry' depends on non-admitted axioms [sorryAx]
-/
#guard_msgs in #audit_axioms ctlSorry

/--
info: 'AxiomGateControls.ctlUser' depends on axioms: [ctlAx]
---
error: axiom gate: 'AxiomGateControls.ctlUser' depends on non-admitted axioms [AxiomGateControls.ctlAx]
-/
#guard_msgs in #audit_axioms ctlUser

/--
info: 'AxiomGateControls.ctlNative' depends on axioms: [ctlNative._native.native_decide.ax_1_1]
---
error: axiom gate: 'AxiomGateControls.ctlNative' depends on non-admitted axioms [AxiomGateControls.ctlNative._native.native_decide.ax_1_1]
-/
#guard_msgs in #audit_axioms ctlNative

/-- info: 'AxiomGateControls.ctlNative' depends on axioms: [ctlNative._native.native_decide.ax_1_1] -/
#guard_msgs in #audit_axioms_native ctlNative

/--
info: 'AxiomGateControls.ctlNativeSorry' depends on axioms: [sorryAx, ctlNative._native.native_decide.ax_1_1]
---
error: axiom gate: 'AxiomGateControls.ctlNativeSorry' depends on non-admitted axioms [sorryAx]
-/
#guard_msgs in #audit_axioms_native ctlNativeSorry

/-! What the gate used to print (`collectAxioms`, as `#print axioms`): the imported structure's
stored set is empty, so the axiom is missed. If a Lean release fixes the stored sets, this pin
fails: then the fixture no longer exercises the gap and needs a new look. -/

/-- info: 'AxiomGateControls.ctlImported' does not depend on any axioms -/
#guard_msgs in #print axioms ctlImported

/--
info: 'AxiomGateControls.ctlImported' depends on axioms: [ctlImportAx]
---
error: axiom gate: 'AxiomGateControls.ctlImported' depends on non-admitted axioms [AxiomGateControls.ctlImportAx]
-/
#guard_msgs in #audit_axioms ctlImported

/-! The walk the repository's other axiom checks call (`walkAxioms`, for `auditOrThrow`,
`audit_axioms` and `d3_proof_gate` in Compiler/ReifyProof.lean, which refuse any axiom outside the
standard three) finds the same axiom, and refuses a name that is not in the environment
(`collectAxioms` returns no axioms for one). -/

/-- info: #[`AxiomGateControls.ctlImportAx] -/
#guard_msgs in #eval Projection.AxiomGate.walkAxioms (m := Lean.CoreM) ``ctlImported

/--
error: axiom gate: cannot audit 'AxiomGateControls.ctlMissing': it reaches 'AxiomGateControls.ctlMissing', which is not in the environment, so its declaration cannot be walked
-/
#guard_msgs in #eval Projection.AxiomGate.walkAxioms (m := Lean.CoreM) `AxiomGateControls.ctlMissing
