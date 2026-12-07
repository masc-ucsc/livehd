/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT and an RTL design: one theorem for every design that passes its check (milestone M3a)

An RTL design refines a spec when it passes the refinement-map check (`sym_refmap`, verified LRAT
proofs; `HDLProof.Check`). That check is the only per-design fact. This file states, once for every
spec, ISA reference (profile), engine, design and observation map, what follows when LIFT's model
refines the same spec: the engine's event streams and the design's agree.

- `EventMap Ref S C R`: how the reference's runs are seen by a channel spec
  (`HDLProof.Theory.Spec S C O R`): the spec state a reference state stands for, and the spec
  events of the step taken from it (a bus request, a commit record; none for an internal step).
- `IsaRef.exec R M r`, `IsaEngine.exec E M s`: a run as a run of the spec (`HDLProof.Theory.Exec`):
  step `n` is cycle `n`; once the run has stopped (the program's end, a step the engine does not
  model), every further cycle is a stutter.
- `IsaEngine.SoundWith.exec_eq`: an engine with the contract has the reference's events, seen
  through its view. So the model's side is proved about the reference only, once per profile and
  spec, and holds for every engine (`fast`, `generated`, `arch`, ...).
- `IsaRef.exec_refines`: the model's refinement of the spec from one obligation per reference step.
- **`fast_rtl_streams`** (`fast_rtl_streams_any` for verdicts of any route): the engine's streams
  and the design's agree on every channel, on the common prefix, at any step count and any cycle
  count. Hypotheses: the engine's contract and its loaded state's invariant; the spec's facts (a
  check, once per spec); the reference's refinement of the spec (`hP`, once per profile and spec);
  the design's check (`hD`, once per design); the same start; one environment answering both.
- `fast_rtl_prefix`, `fast_rtl_result`: when the design has shown at least as many events on a
  channel as the engine's run, the engine's stream is a prefix of the design's; as many, they are
  equal, and so is every result read off them (an exit code, a console output).

The proof is `HDLProof.Check.refmap_compose_exec_any` after `exec_eq`. Mathlib-free, no ISA.
-/
import LIFT.Engine
import HDLProof.Check.RefMapExec

namespace LIFT

open HDLProof HDLProof.Sym HDLProof.Check Compiler Projection Projection.MemProjection

variable {Ref σ S C O Rs : Type}

/-- How an ISA reference's runs are seen by a channel spec: the spec state of a reference state,
and the spec events of the step taken from it. -/
structure EventMap (Ref S C Rs : Type) where
  st  : Ref → S
  evs : Ref → List (Theory.Ev C Rs)

/-- A run, given by its state and stop reason after `n` steps for every `n`, as a run of a channel
spec: cycle `n` is step `n`, with the events of the state it starts from; a step the run did not
take (it had stopped) is a stutter. -/
def runExec (run : Nat → Ref × Stop × Nat) (M : EventMap Ref S C Rs) : Theory.Exec S C Rs where
  R0 := 0
  arch n := M.st (run n).1
  evs n := if (run (n + 1)).2.1 = .fuel then M.evs (run n).1 else []

/-- The reference's run from `r`, as a run of the spec. -/
def IsaRef.exec (R : IsaRef Ref) (M : EventMap Ref S C Rs) (r : Ref) : Theory.Exec S C Rs :=
  runExec (fun n => R.runN n r) M

/-- An engine's run from `s`, seen through its view, as a run of the spec. -/
def IsaEngine.exec (Eng : IsaEngine Ref σ) (M : EventMap Ref S C Rs) (s : σ) : Theory.Exec S C Rs :=
  runExec (fun n => (Eng.view (Eng.run s n).1, (Eng.run s n).2)) M

/-- **An engine with the contract has the reference's events**: from a state with the invariant,
its run as a run of the spec is the reference's from its view. -/
theorem IsaEngine.SoundWith.exec_eq {Eng : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (h : Eng.SoundWith R Inv) (M : EventMap Ref S C Rs) {s : σ} (hs : Inv s) :
    Eng.exec M s = R.exec M (Eng.view s) := by
  have hr : (fun n => (Eng.view (Eng.run s n).1, (Eng.run s n).2)) = fun n => R.runN n (Eng.view s) :=
    funext fun n => (h.run s hs n).2
  unfold IsaEngine.exec IsaRef.exec
  rw [hr]

/-- One more step of `runByStep`: either it was taken (the longer run went through, the shorter
run's state had not ended and stepped to the longer run's), or the run had stopped and the state
stays. -/
theorem runByStep_succ {α : Type} (step : α → Option α) (done : α → Bool) :
    ∀ (n : Nat) (s : α),
      ((runByStep step done (n + 1) s).2.1 = .fuel ∧ done (runByStep step done n s).1 = false
        ∧ step (runByStep step done n s).1 = some (runByStep step done (n + 1) s).1)
      ∨ ((runByStep step done (n + 1) s).2.1 ≠ .fuel
        ∧ (runByStep step done (n + 1) s).1 = (runByStep step done n s).1)
  | 0, s => by
    cases hd : done s with
    | true => right; simp [runByStep, hd]
    | false =>
      cases hs : step s with
      | none => right; simp [runByStep, hd, hs]
      | some s' => left; simp [runByStep, hd, hs]
  | n + 1, s => by
    cases hd : done s with
    | true => right; simp [runByStep, hd]
    | false =>
      cases hs : step s with
      | none => right; simp [runByStep, hd, hs]
      | some s' =>
        have ih := runByStep_succ step done n s'
        have e1 : runByStep step done (n + 1 + 1) s = runByStep step done (n + 1) s' := by
          simp [runByStep, hd, hs]
        have e2 : runByStep step done (n + 1) s = runByStep step done n s' := by
          simp [runByStep, hd, hs]
        rw [e1, e2]
        exact ih

/-- **The model's refinement from one obligation per reference step.** If every step the
reference takes from a state with `I` (not ended, `step` some) keeps `I`, and its events are
allowed and take the spec state of the old reference state to that of the new one, then the
reference's run from a state with `I` refines the spec. -/
theorem IsaRef.exec_refines {sp : Theory.Spec S C O Rs} (R : IsaRef Ref) (M : EventMap Ref S C Rs)
    (I : Ref → Prop)
    (hstep : ∀ r, I r → R.done r = false → ∀ r', R.step r = some r' →
      I r' ∧ sp.Valid (M.st r) (M.evs r) ∧ M.st r' = sp.run (M.st r) (M.evs r))
    {r0 : Ref} (h0 : I r0) : (R.exec M r0).Refines sp := by
  have hI : ∀ n, I (R.runN n r0).1 := by
    intro n
    induction n with
    | zero => exact h0
    | succ n ih =>
      simp only [IsaRef.runN] at ih ⊢
      rcases runByStep_succ R.step R.done n r0 with ⟨_, hd, hs⟩ | ⟨_, he⟩
      · exact (hstep _ ih hd _ hs).1
      · rw [he]; exact ih
  intro n _
  have hIn := hI n
  simp only [IsaRef.runN] at hIn
  simp only [IsaRef.exec, runExec, IsaRef.runN]
  rcases runByStep_succ R.step R.done n r0 with ⟨hf, hd, hs⟩ | ⟨hf, he⟩
  · simp only [hf, ↓reduceIte]; exact (hstep _ hIn hd _ hs).2
  · simp only [hf, ↓reduceIte, he]; exact ⟨trivial, rfl⟩

/-- **LIFT's streams equal an RTL design's, for verdicts of any route.** For every ISA reference `R`
(a profile) and every engine with the contract loaded from an image, every spec certificate `DS`
whose spec facts pass (on its map `spF`), every map of the reference's runs into the spec (`M`)
under which the reference's run refines the spec (`hP`), and every design `DI` that passes the
refinement-map check against `DS` (`hD`, with a map `sp` of the same spec): when the design's run
meets its assumptions, starts in the state the model starts in, and both are answered by one
environment `E`, the engine's stream and the design's agree on every channel, on the common
prefix, at any step count `n` and any cycle count `m`. Stalls are removed on both sides. -/
theorem fast_rtl_streams_any {Eng : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (hEng : Eng.SoundWith R Inv) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (Eng.load img tohost))
    {DS : DesignCert} {spF : RefMapSpec} (hF : SpecFactsPass DS spF)
    (M : EventMap Ref StateM Nat (List Int))
    (hP : (R.exec M (R.start img tohost)).Refines (specOf DS spF))
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM}
    (hD : RefMapPasses DI DS sp s0) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (R.start img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEP : (R.exec M (R.start img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E) :
    ∀ n m x, Theory.PrefixAgree ((Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n)
      (implStreamR DI sp (StateM.denote s0) ins x m) := by
  have hex := hEng.exec_eq M hl
  rw [hEng.load img tohost] at hex
  rw [hex]
  exact refmap_compose_exec_any hD hF hfa hins hg hP hstart hEP hED

/-- **LIFT's streams equal an RTL design's** (milestone M3a): `fast_rtl_streams_any` for the
verdicts `sym_refmap` emits on fp, `RefMapChecked` (the design, once per design) and
`SpecFactsChecked` (the spec, once per spec). -/
theorem fast_rtl_streams {Eng : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (hEng : Eng.SoundWith R Inv) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (Eng.load img tohost))
    {DS : DesignCert} {spF : RefMapSpec} {sfF wfF : Nat} (hF : SpecFactsChecked sfF wfF DS spF)
    (M : EventMap Ref StateM Nat (List Int))
    (hP : (R.exec M (R.start img tohost)).Refines (specOf DS spF))
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI DS sp s0) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (R.start img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEP : (R.exec M (R.start img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E) :
    ∀ n m x, Theory.PrefixAgree ((Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n)
      (implStreamR DI sp (StateM.denote s0) ins x m) :=
  fast_rtl_streams_any hEng img tohost hl hF.passes M hP hD.passes hfa hins hg hstart hEP hED

/-- `fast_rtl_streams` as a prefix: when the design has shown at least as many events on channel
`x` by cycle `m` as the engine's run by step `n`, the engine's stream is a prefix of the design's. -/
theorem fast_rtl_prefix {Eng : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (hEng : Eng.SoundWith R Inv) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (Eng.load img tohost))
    {DS : DesignCert} {spF : RefMapSpec} {sfF wfF : Nat} (hF : SpecFactsChecked sfF wfF DS spF)
    (M : EventMap Ref StateM Nat (List Int))
    (hP : (R.exec M (R.start img tohost)).Refines (specOf DS spF))
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI DS sp s0) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (R.start img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEP : (R.exec M (R.start img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E) (n m x : Nat)
    (hlen : ((Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n).length
      ≤ (implStreamR DI sp (StateM.denote s0) ins x m).length) :
    (Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n
      <+: implStreamR DI sp (StateM.denote s0) ins x m :=
  (fast_rtl_streams hEng img tohost hl hF M hP hD hfa hins hg hstart hEP hED n m x).isPrefix_of_length_le hlen

/-- **The same result**: when the design has shown exactly as many events on channel `x` by cycle
`m` as the engine's run by step `n`, the two streams are equal, and so is anything read off them
(`res`: an exit code, a console output). -/
theorem fast_rtl_result {Eng : IsaEngine Ref σ} {R : IsaRef Ref} {Inv : σ → Prop}
    (hEng : Eng.SoundWith R Inv) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (Eng.load img tohost))
    {DS : DesignCert} {spF : RefMapSpec} {sfF wfF : Nat} (hF : SpecFactsChecked sfF wfF DS spF)
    (M : EventMap Ref StateM Nat (List Int))
    (hP : (R.exec M (R.start img tohost)).Refines (specOf DS spF))
    {DI : DesignCert} {sp : RefMapSpec} {s0 : StateM} {sf wf sfS wfS : Nat}
    (hD : RefMapChecked sf wf sfS wfS DI DS sp s0) (hfa : SameSpec spF sp)
    {ins : Nat → RuntimeInput} (hins : ∀ n, (ins n).toList.map BV.width = sp.inv.inW)
    (hg : ∀ n, GoodR DI sp (StateM.denote s0) ins n)
    (hstart : M.st (R.start img tohost) = alphaSt sp (refOut DI (StateM.denote s0) ins sp.R0))
    {E : Theory.Env Nat (List Int) (List Int)}
    (hEP : (R.exec M (R.start img tohost)).Obeys (specOf DS spF) E)
    (hED : ImplObeysR DI sp (StateM.denote s0) ins E) (n m x : Nat)
    (hlen : ((Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n).length
      = (implStreamR DI sp (StateM.denote s0) ins x m).length)
    {T : Type} (res : List (List Int × List Int) → T) :
    res ((Eng.exec M (Eng.load img tohost)).stream (specOf DS spF) x n)
      = res (implStreamR DI sp (StateM.denote s0) ins x m) := by
  rw [(fast_rtl_streams hEng img tohost hl hF M hP hD hfa hins hg hstart hEP hED n m x).eq_of_length_eq hlen]

end LIFT
