/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# Route 1 and an RTL design: `lift_run`'s engines (milestone M3a)

`LIFT.fast_rtl_streams` at route 1's reference, `archRef` (`RV32_Arch_Model`'s driver loop), for every engine
`lift_run engine:<name>` selects (`selectEngine`: `arch` and the six knob engines). The model's
side (`hP`, `hEP`) is stated about `RV32_Arch_Model`'s run from the image (`archStart`) only; the selector's contract and
the loaded state's invariant (`selectEngine_loaded`) carry it to the selected engine. The spec, the
map of `RV32_Arch_Model`'s runs into it and the design stay quantified: an instance (a bus-level spec of a
core, or the commit-level spec through RVFI, `LIFT/Commit.lean`) supplies `hP` once per spec and `hD`
per design, in the repository that verifies the design.
-/
import LIFTRV32Sail.EngineSound
import LIFT.RTL

namespace LIFTRV32Sail

open LIFT HDLProof HDLProof.Sym HDLProof.Check Compiler Projection Projection.MemProjection

/-- **`lift_run`'s streams equal an RTL design's**: for every engine the selector returns, loaded
from any image, `LIFT.fast_rtl_streams` with the model's side proved about `RV32_Arch_Model`'s run. -/
theorem lift_rtl_streams {name : String} {b : AnyEngine RefState} (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat)
    {DS : DesignCert} {spF : RefMapSpec} {sfF wfF : Nat} (hF : SpecFactsChecked sfF wfF DS spF)
    (M : EventMap RefState StateM Nat (List Int))
    (hP : (archRef.exec M (archStart img tohost)).Refines (specOf DS spF))
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI DS sp s0) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (archStart img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEP : (archRef.exec M (archStart img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E) :
    ∀ n m x, Theory.PrefixAgree ((b.engine.exec M (b.engine.load img tohost)).stream (specOf DS spF) x n)
      (implStreamR DI sp (StateM.denote s0) ins x m) := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_loaded hsel
  exact fast_rtl_streams hs img tohost (hl img tohost) hF M hP hD hfa hins hg hstart hEP hED

end LIFTRV32Sail
