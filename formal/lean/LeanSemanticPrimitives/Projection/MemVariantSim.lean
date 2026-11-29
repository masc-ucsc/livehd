/-
# The checked memory simulator, specialized through the `env0`-inlined variant

`MemProjection.runMemSim_correct` and `HardwareMemWriteAdmit.runMemSimW_correct`
hold for a bundle whose residual came from `projectMemDesignAt`. The
execution function `runMemSim`, the bundle constructors `mkMemSimOf` /
`mkMemSimOfW` and the production checker `checkResidual` do not mention the
specializer, so they are REUSED unchanged here. Only the honesty predicate
names a different specializer: `projectMemVarDesignAt`, whose correctness
(`MemVariant.projectMemVarDesignAt(W)_correct`) has the same conclusion. The
predicates are `MemProjection.MemSimWFBy` at that specializer, and the theorems
are `MemSimWFBy.of_parts` and `runMemSimBy_correct` at it.
-/
import LeanSemanticPrimitives.Projection.MemVariant

namespace Projection
namespace MemVariant

open Surface Compiler Projection.Hw Projection.HwMem Projection.MemProjection

/-- The honest bundle, original admission, variant specializer. -/
abbrev MemSimWFAtV (sf wf : Nat) (sim : MemSimulator) : Prop :=
  MemSimWFBy projectMemVarDesignAt admitsB sf wf sim

/-- The honest bundle, plain-write admission, variant specializer. -/
abbrev MemSimWFAtWV (sf wf : Nat) (sim : MemSimulator) : Prop :=
  MemSimWFBy projectMemVarDesignAt admitsWB sf wf sim

theorem mkMemSimOf_wfV {sf wf : Nat} {D : DesignCert} {R : Program}
    {sim : MemSimulator} (hproj : projectMemVarDesignAt sf wf D = .ok R)
    (h : mkMemSimOf D R = some sim) : MemSimWFAtV sf wf sim :=
  MemSimWFBy.of_parts hproj (mkMemSimOf_parts h)

theorem mkMemSimOfW_wfV {sf wf : Nat} {D : DesignCert} {R : Program}
    {sim : MemSimulator} (hproj : projectMemVarDesignAt sf wf D = .ok R)
    (h : mkMemSimOfW D R = some sim) : MemSimWFAtWV sf wf sim :=
  MemSimWFBy.of_parts hproj (mkMemSimOfW_parts h)

/-- **`runMemSim_correct`, through the variant.** -/
theorem runMemSimV_correct {sf wf : Nat} {sim : MemSimulator} (hw : MemSimWFAtV sf wf sim)
    {i : RuntimeInput} {st : StateM} {e : ClockEdges}
    (hR : runtimeFullOKB sim.design i st e = true) :
    ∃ r : StateM.ResultM,
      runMemSim sim e i st = some r
      ∧ r.denote = Compiler.interpretDesign sim.design e i (StateM.denote st)
      ∧ stateFullOKB sim.design r.nextState = true :=
  runMemSimBy_correct projectMemVarDesignAt_correct hw hR

/-- **`runMemSimW_correct`, through the variant.** -/
theorem runMemSimWV_correct {sf wf : Nat} {sim : MemSimulator} (hw : MemSimWFAtWV sf wf sim)
    {i : RuntimeInput} {st : StateM} {e : ClockEdges}
    (hR : runtimeFullOKB sim.design i st e = true) :
    ∃ r : StateM.ResultM,
      runMemSim sim e i st = some r
      ∧ r.denote = Compiler.interpretDesign sim.design e i (StateM.denote st)
      ∧ stateFullOKB sim.design r.nextState = true :=
  runMemSimBy_correct projectMemVarDesignAtW_correct hw hR

#audit_axioms mkMemSimOf_wfV
#audit_axioms mkMemSimOfW_wfV
#audit_axioms runMemSimV_correct
#audit_axioms runMemSimWV_correct

end MemVariant
end Projection
