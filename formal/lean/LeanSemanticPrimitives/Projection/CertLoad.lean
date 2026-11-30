/-
# Loading a real certificate, and running it both ways

Phase 6 infrastructure.  Every driver admits DCERT4 only (`Projection/CertLoadAny.lean`,
`Compiler.CertIO`). FP's old DCERT1 codec (`Compiler/CertIOV1.lean`) is kept as FP history
for `Compiler/CertIORoute.lean`; its round-trip and malformed-input checks, which used to sit
here, were removed on 2026-11-30, so no driver builds the DCERT1 codec any more. This file has:

  * a per-field support report -- all six `SupportedByProjection` conjuncts
    reported SEPARATELY, because "supported" is not one fact and a failure in
    one field says something quite different from a failure in another;
  * the small IO helpers (`peakRSS`, `ms`, `say`) the fp tools print with.

The command-line runner that ran `mkSim`'s simulator against `interpretDesign` on one
certificate (`cert_runner`, `run_cert.sh`) was removed on 2026-11-27: nothing called it, and
`dcert2_memroute` checks every design it could, cycle by cycle against the reference.

The theorem boundary does not move.  `stepOf_correct` is still conditional on
`SimWF`, which contains `projectDesign D = .ok R` -- a KERNEL equation that the
specializer does not reduce.  Agreement observed on a run is EXECUTION EVIDENCE about one file, not a
proof about it, and nothing below claims otherwise.
-/

import LeanSemanticPrimitives.Projection.ProjectedStep

namespace Projection
namespace CertLoad

open Compiler Projection.Hw

/-! ## The six support fields, decided separately -/

def slotsInRangeB (D : DesignCert) : Bool :=
  D.outputs.toList.all (fun o => decide (o.slot < D.numSlots)) &&
  D.flops.toList.all (fun f => decide (f.din < D.numSlots)) &&
  D.flops.toList.all (fun f =>
    match f.enable with | none => true | some e => decide (e < D.numSlots)) &&
  D.flops.toList.all (fun f =>
    match f.resetPin with | none => true | some r => decide (r < D.numSlots)) &&
  D.memories.toList.all (fun m => decide (m.nextImg < D.numSlots))

theorem slotsInRange_of_bool {D : DesignCert} (h : slotsInRangeB D = true) :
    DesignCert.SlotsInRange D := by
  simp only [slotsInRangeB, Bool.and_eq_true, List.all_eq_true] at h
  obtain ⟨⟨⟨⟨ho, hd⟩, he⟩, hr⟩, hm⟩ := h
  refine ⟨fun o hoo => of_decide_eq_true (ho o hoo), fun f hff => ⟨?_, ?_, ?_⟩,
          fun m hmm => of_decide_eq_true (hm m hmm)⟩
  · exact of_decide_eq_true (hd f hff)
  · intro e0 h0; have := he f hff; rw [h0] at this; exact of_decide_eq_true this
  · intro r0 h0; have := hr f hff; rw [h0] at this; exact of_decide_eq_true this

/-- All six conjuncts, as a record of `Bool`s.  Reported separately on purpose:
an `ops` failure means the design uses an operator `I_hw` lacks, an `arities`
failure means an operator is given the wrong operand count, and a `memFree`
failure means Phase 7 -- three quite different answers. -/
structure SupportReport where
  wf         : Bool
  memFree    : Bool
  sources    : Bool
  ops        : Bool
  arities    : Bool
  flopClocks : Bool
deriving Repr

def supportReport (D : DesignCert) : SupportReport where
  wf         := DesignCert.depsBoundedB D && slotsInRangeB D
  memFree    := D.memories.size == 0
  sources    := D.sources.toList.all (fun sd => SourceSupported sd)
  ops        := D.nodes.toList.all (fun c => OpSupported c.op)
  arities    := D.nodes.toList.all (fun c => decide (ArityOK c.op c.deps.toList))
  flopClocks := D.flops.toList.all (fun f => decide (f.clock < D.clocks.size))

def SupportReport.allOK (r : SupportReport) : Bool :=
  r.wf && r.memFree && r.sources && r.ops && r.arities && r.flopClocks

/-- …and the report is FAITHFUL: all six true really does give the predicate.
Not used by the runner -- a run cannot produce a proof term -- but without it
the report would be six booleans with no stated meaning. -/
theorem supported_of_report {D : DesignCert} (h : (supportReport D).allOK = true) :
    SupportedByProjection D := by
  simp only [SupportReport.allOK, supportReport, Bool.and_eq_true, beq_iff_eq,
             List.all_eq_true] at h
  obtain ⟨⟨⟨⟨⟨⟨hdb, hsl⟩, hmf⟩, hsr⟩, hop⟩, har⟩, hck⟩ := h
  exact
    { wf := ⟨DesignCert.depsBounded_of_bool D hdb, slotsInRange_of_bool hsl⟩
      memFree := Array.eq_empty_of_size_eq_zero hmf
      sources := hsr
      ops := hop
      arities := fun c hc => of_decide_eq_true (har c hc)
      flopClocks := fun f hf => of_decide_eq_true (hck f (by simpa using hf)) }

/-! ## Residual shape, for the report -/

partial def tsize : Term → Nat
  | .lit _ | .var _ => 1
  | .letIn a b      => 1 + tsize a + tsize b
  | .ite a b c      => 1 + tsize a + tsize b + tsize c
  | .caseT s as     => 1 + tsize s + (as.map (fun a => tsize (Alt.body a))).foldl (·+·) 0
  | .prim _ ts | .ctorT _ ts | .call _ ts =>
      1 + (ts.map tsize).foldl (·+·) 0

partial def tagsOf : Term → List Nat
  | .caseT s as => (as.map Alt.tag) ++ tagsOf s ++ (as.map (fun a => tagsOf (Alt.body a))).flatten
  | .lit _ | .var _ => []
  | .letIn a b => tagsOf a ++ tagsOf b
  | .ite a b c => tagsOf a ++ tagsOf b ++ tagsOf c
  | .prim _ ts | .ctorT _ ts | .call _ ts => (ts.map tagsOf).flatten

def tagsIn (R : Program) : List Nat :=
  ((R.funs.map (fun fd => tagsOf fd.body)).flatten).eraseDups

/-! ## IO helpers -/

def peakRSS : IO String := do
  try
    let txt ← IO.FS.readFile "/proc/self/status"
    match (txt.splitOn "\n").find? (fun l => l.startsWith "VmHWM:") with
    | some l => pure (l.replace "VmHWM:" "")
    | none   => pure "n/a"
  catch _ => pure "n/a"

@[inline] def ms : IO Nat := do pure (← IO.monoMsNow)

def say (s : String) : IO Unit := IO.println s

end CertLoad
end Projection
