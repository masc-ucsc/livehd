/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# The toy instance of the commit level's RTL theorem (milestone M3c's self-test)

From `toy_interp` (`CommitToyInterp.lean`): C_toy refines the toy profile's commit spec (`refinesC`,
one to one: `oneToOne`), and **`rtl_streams`**: for every design that passes its refinement-map check
against C_toy, the toy engine's commit records, as C_toy's words, and the design's stream agree on the
common prefix. `pass/lean/tools/tests/rtl_commit_toy_test.sh` applies it to the verdicts of a toy core
with an RVFI-style port. Mathlib-free.
-/
import LIFT.CommitToyInterp

namespace LIFT.CommitToy

open HDLProof HDLProof.Sym HDLProof.Kit HDLProof.Check Compiler Projection Projection.MemProjection
  Projection.Hw Projection.HwMem LIFT.Commit

theorem mkSt_eq (s : St TA 2 2) (h : s.ph ≠ .halt) : ∃ ph pc insn ld acc, s = mkSt ph pc insn ld acc := by
  obtain ⟨p, ⟨pc, acc⟩, insn, ld⟩ := s
  have e : ∀ (x : BitVec 2), x = BitVec.ofFin x.toFin := fun _ => rfl
  cases p with
  | fetch => exact ⟨0, pc.toFin, insn.toFin, ld.toFin, acc.toFin, rfl⟩
  | mem => exact ⟨1, pc.toFin, insn.toFin, ld.toFin, acc.toFin, rfl⟩
  | wb => exact ⟨2, pc.toFin, insn.toFin, ld.toFin, acc.toFin, rfl⟩
  | halt => exact absurd rfl h

/-- C_toy's channel spec at a commit state that is not halted, from `interpretDesign` (`resM_spec`). -/
theorem toy_spec (hA : admitsWB toyC_designCert = true) (hside : specSideOK toyC_designCert toySpec = true)
    (s : St TA 2 2) (h : s.ph ≠ .halt) :
    (specOf toyC_designCert toySpec).en (toyState s) 0 = true
    ∧ (specOf toyC_designCert toySpec).out (toyState s) 0 = ((spec sem).out s ()).ints
    ∧ ∀ rv : BitVec 2, (specOf toyC_designCert toySpec).δ (toyState s) 0 [(rv.toNat : Int)]
        = toyState ((spec sem).δ s () rv) := by
  obtain ⟨ph, pc, insn, ld, acc, rfl⟩ := mkSt_eq s h
  have hσ : SpecSt toySpec (toyState (mkSt ph pc insn ld acc)) := ⟨rfl, rfl⟩
  have hres : ∀ rs, (resM toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan rs)
      (toyState (mkSt ph pc insn ld acc))).denote
      = interpretDesign toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan rs)
          (StateM.denote (toyState (mkSt ph pc insn ld acc))) := fun rs =>
    (resM_spec hA (spec_runtime hside hσ toyChan rs)).2.1
  refine ⟨?_, ?_, fun rv => ?_⟩
  · show propBit (resM toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
      (toyState (mkSt ph pc insn ld acc))).outputs toyChan.allow = true
    rw [show (resM toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
      (toyState (mkSt ph pc insn ld acc))).outputs = _ from congrArg RuntimeResult.outputs (hres [])]
    exact (toy_interp ph pc insn ld acc 0).2.1
  · show outVals (resM toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
      (toyState (mkSt ph pc insn ld acc))).outputs toyChan.obsOut = _
    rw [show (resM toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [])
      (toyState (mkSt ph pc insn ld acc))).outputs = _ from congrArg RuntimeResult.outputs (hres [])]
    exact (toy_interp ph pc insn ld acc 0).2.2
  · show flopSt (((resM toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [(rv.toNat : Int)])
      (toyState (mkSt ph pc insn ld acc))).nextState.flops.toList.take 5).map normBV) = _
    rw [show (resM toyC_designCert (edgesAll toyC_designCert) (specIn [1, 2] toyChan [(rv.toNat : Int)])
      (toyState (mkSt ph pc insn ld acc))).nextState.flops = _
      from congrArg (fun r : RuntimeResult => r.nextState.flops) (hres [(rv.toNat : Int)])]
    have := (toy_interp ph pc insn ld acc rv.toFin).1
    simpa using this

/-- **C_toy refines the toy profile's commit spec**: each event is C_toy's channel-0 event with the
same response word, from the encoded state to the encoding of the next state. -/
def refinesC (hA : admitsWB toyC_designCert = true) (hside : specSideOK toyC_designCert toySpec = true) :
    Theory.SpecRefines (spec sem) (specOf toyC_designCert toySpec) (fun _ => True) where
  π := toyState
  dec _ e := [(0, [(e.2.toNat : Int)])]
  pres := fun _ _ _ _ _ => trivial
  step := fun s c r _ hen => by
    have hh : s.ph ≠ .halt := by intro hp; simp [spec, hp] at hen
    obtain ⟨he, -, hδ⟩ := toy_spec hA hside s hh
    exact ⟨⟨he, trivial⟩, (hδ r).symm⟩

theorem oneToOne (hA : admitsWB toyC_designCert = true) (hside : specSideOK toyC_designCert toySpec = true) :
    (refinesC hA hside).OneToOne (fun _ => 0) (fun _ o => o.ints) (fun _ r => rsInts r) where
  dec _ _ _ _ _ := rfl
  out s c _ hen := by
    have hh : s.ph ≠ .halt := by intro hp; simp [spec, hp] at hen
    exact (toy_spec hA hside s hh).2.1

/-! ## The toy instance of `fast_rtl_streams` -/

/-- The toy reference's runs, seen through C_toy (the spec facts' map). -/
noncomputable def MC (hA : admitsWB toyC_designCert = true) (hside : specSideOK toyC_designCert toySpec = true) :
    EventMap TState StateM Nat (List Int) :=
  view.map.map (refinesC hA hside)

theorem hstep (s : TState) (_ : True) (hd : toyRef.done s = false) (s' : TState) (hs : toyRef.step s = some s') :
    True ∧ view.StepOK sem s s' :=
  ⟨trivial, step_ok s hd s' hs⟩

/-- A map whose `init` lines start every spec flop at 0 starts the design in the commit spec's start. -/
theorem toy_start {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI toyC_designCert sp s0) (hfa : SameSpec toySpec sp)
    (hinit : sp.init = [.cnst 0, .cnst 0, .cnst 0, .cnst 0, .cnst 0])
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n) :
    toyState ⟨.fetch, ⟨0, 0⟩, 0, 0⟩ = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0) := by
  obtain ⟨-, hFD, hd⟩ := checked_parts hD hins
  obtain ⟨hI, -, hN⟩ := hFD.base ((good_ref hd _).mpr (hg _))
  rw [← hd]
  have hLS : sp.LS = toySpec.LS := hfa.2.2.symm
  have hN0 : SpecNorm sp (toyState ⟨.fetch, ⟨0, 0⟩, 0, 0⟩) := ⟨⟨rfl, by rw [hLS]; rfl⟩, rfl⟩
  refine (specNorm_ext hN hN0 (fun k hk => ?_)).symm
  rw [hLS] at hk
  have hk5 : k < 5 := by simpa [toySpec] using hk
  have hk' : k = 0 ∨ k = 1 ∨ k = 2 ∨ k = 3 ∨ k = 4 := by omega
  obtain ⟨b, hb, hbv⟩ := hI k (.cnst 0) (by rw [hinit]; rcases hk' with rfl | rfl | rfl | rfl | rfl <;> rfl)
  refine ⟨b, OpSpec.enc (0#2 : BitVec 2), hb, ?_, by rw [hbv]; rfl⟩
  rcases hk' with rfl | rfl | rfl | rfl | rfl <;> rfl

/-- **The toy instance of `LIFT.fast_rtl_streams` at commit level.** For every design `DI` that passes
the refinement-map check against C_toy (`hD`, with a map of C_toy whose `init` lines start every spec
flop at 0), with C_toy's spec facts checked (`hF`): on inputs that meet the map's assumptions, with a
design whose responses (the instruction words and load data it reports) are the image's memory's
(`hED`), the toy engine's commit stream and the design's agree on the common prefix. -/
theorem rtl_streams {sfF wfF : Nat} {spF : RefMapSpec}
    (hF : SpecFactsChecked sfF wfF toyC_designCert spF) (hff : SameSpec toySpec spF)
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI toyC_designCert sp s0) (hfa : SameSpec toySpec sp)
    (hinit : sp.init = [.cnst 0, .cnst 0, .cnst 0, .cnst 0, .cnst 0])
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n) (img : HDLProof.Run.Image)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins (envInts memIf (memOf img))) :
    ∀ n m, Theory.PrefixAgree
      (Theory.Spec.chanOf 0 ((toyRef.trace (view.recs sem) (toyRef.start img none) n).map recInts).flatten)
      (implStreamR DI sp (StateM.denote s0) ins 0 m) := by
  have hA : admitsWB toyC_designCert = true := by obtain ⟨_, _, _, hA, _⟩ := hF.passes; exact hA
  have hside := (specFacts_pass hF.passes (RTLToy.sameSpec_symm hff)).1
  intro n m
  have hs := fast_rtl_streams toyEngine_sound img none trivial hF (MC hA hside)
    (by rw [← specOf_same hff]
        exact View.refinesC sem (by decide) toyRef view (refinesC hA hside) (fun _ => True) hstep trivial)
    hD (RTLToy.sameSpec_trans (RTLToy.sameSpec_symm hff) hfa) hins hg
    (toy_start hD hfa hinit hins hg)
    (by rw [← specOf_same hff]
        exact View.obeysC sem (by decide) toyRef view (refinesC hA hside) (oneToOne hA hside) (fun _ => True)
          hstep trivial memIf (memOf img) (recsOK img))
    hED n m 0
  rw [toyEngine_sound.exec_eq (MC hA hside) trivial, toyEngine_sound.load img none, ← specOf_same hff,
    MC, View.streamC sem (by decide) toyRef view (refinesC hA hside) (oneToOne hA hside) (fun _ => True)
      hstep trivial n 0] at hs
  exact hs

end LIFT.CommitToy
