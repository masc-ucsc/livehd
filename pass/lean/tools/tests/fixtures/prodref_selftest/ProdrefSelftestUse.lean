import ProdToy

/-!
The prodref toy's verdict used: `RefMapF1.ProdToy.checked` (emitted by `sym_refmap prodref
toy.prodref emit:f1:ProdToy.lean lit`) says that the product check passed. `ProdRefPasses.toRef`
turns it into a guarded refinement with outputs of the two-place FIFO by the wired product of the
two buffers' specs, and `prodRef_exec` into the end spec's run: a run of the product refines the
FIFO through the map, and its visible events are a hidden trace of the FIFO.
-/

open Compiler Projection HDLProof HDLProof.Check

namespace ProdrefSelftestUse

/-- The wired product of the two buffers' specs refines the two-place FIFO (guarded, with outputs). -/
theorem toy_prod : Nonempty (Theory.SpecRefinesOG (prodSpec RefMapF1.ProdToy.DSs RefMapF1.ProdToy.ps)
    (specOf RefMapF1.ProdToy.DE RefMapF1.ProdToy.ps.E.rm) (P1Of RefMapF1.ProdToy.DG RefMapF1.ProdToy.ps)
    (GOf RefMapF1.ProdToy.ps)) :=
  ⟨RefMapF1.ProdToy.checked.passes.toRef⟩

/-- A run of the product from its initial state refines the FIFO through the map. -/
theorem toy_exec {X : Theory.Exec (Nat → StateM) Nat (List Int)}
    (hX : X.Refines (prodSpec RefMapF1.ProdToy.DSs RefMapF1.ProdToy.ps))
    (h0 : ∀ i, i < RefMapF1.ProdToy.ps.comps.length →
      SpecNorm (RefMapF1.ProdToy.ps.comps.getD i default).rm (X.arch X.R0 i)
        ∧ InitC (RefMapF1.ProdToy.ps.comps.getD i default) (X.arch X.R0 i))
    (hG : X.Admitted (GOf RefMapF1.ProdToy.ps)) :
    (Theory.Exec.mapG RefMapF1.ProdToy.checked.passes.toRef X).Refines
      (specOf RefMapF1.ProdToy.DE RefMapF1.ProdToy.ps.E.rm) :=
  (prodRef_exec RefMapF1.ProdToy.checked.passes hX h0 hG).1

end ProdrefSelftestUse

#print axioms ProdrefSelftestUse.toy_prod
#print axioms ProdrefSelftestUse.toy_exec
