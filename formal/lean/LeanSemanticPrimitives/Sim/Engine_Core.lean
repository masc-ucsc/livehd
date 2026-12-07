/-
# The core of every Lean simulation engine (`Sim.Engine_Core`)

LiveHD's Lean simulators come in two families, each with its own engine structure:
- the RTL routes, `Compiler.Engine σ` (`Compiler/Engine.lean`, `pass/lean/tools/formats/engine.md`):
  a clock step on a design's runtime state, with inputs and outputs;
- LIFT's ISA simulators, `LIFT.IsaEngine Ref σ` (`pass/ISA/Shared/LIFT/Engine.lean`,
  `pass/ISA/formats/isa_engine.md`): instruction steps on an ISA's machine, run with a budget.

`Engine_Core` is what the two have in common, and each maps into it (`Compiler.Engine.toEngineCore`,
`LIFT.IsaEngine.toEngineCore`) without changing its own structure. An engine on its own state `σ`:
- `name`: the word that selects it;
- `load x`: the state standing for a start `x` (RTL: a runtime state; LIFT: a program image);
- `step i q`: one step on input `i` (RTL: the clock edges and the inputs; LIFT: none, `Unit`):
  `.ok (o, q')`, the step's output and the state after it, or `.error (h, q')`, why the engine did
  not step (`Halt`: RTL's refusal message; LIFT's `Stop`), with its state;
- `stepStats i q`: the same step, with the engine's counters (a name and a count each);
- `view q`: what `q` stands for (RTL: the runtime state; LIFT: the reference machine);
- `logLine q q'`: the log line of the step from `q` to `q'`, if it has one (LIFT: the commit log);
- `save?`, `restore?`: checkpoints as bytes, when the engine has them.

A driver's loop hands the state from one step to the next as an argument, so each step holds the
only reference to it (`Compiler/Engine.lean`'s loop rule; `isa_engine.md`, "How to hold the
state"). Each family keeps its own faster entry points: RTL's `peek?` and `reload`, LIFT's `run`
(the whole budget in one call). The core is how a harness or a theorem sees any engine one step at
a time.

**The contract**, stated once (`Engine_Core.SoundWith E R Inv`), against a reference
`Engine_Reference` (a start and a step on views):
- the loaded state stands for the reference's start;
- from a state with the invariant `Inv`, a step the engine takes keeps `Inv` and is the reference's
  step on the view, with the same output;
- the counting step is the step;
- a restored checkpoint stands for the saved state.
A stop is not constrained by `SoundWith` (an RTL engine may refuse any step). `Engine_Core.Halts_As`
adds that the engine stops exactly where and why the reference stops (LIFT's engines do).

What follows is proved here, once: a run (`Engine_Core.trace`) from a state with `Inv` is the
reference's run from its view (`trace_inv`, `SoundWith.trace_load`; with exact stops, also its stop:
`trace_halts`, `trace_exact`); two engines with the contract take the same step from states that
view the same (`step_agree`) and run alike from one start (`SoundWith.agree`, `trace_agree_exact`).
What a lockstep harness checks step by step is `step_agree`'s conclusion
(`Sim/Engine_Lockstep.lean`).

Mathlib-free. The native simulator's counterpart: `sim/formats/engine-interfaces.md`.
-/
import LeanSemanticPrimitives.Projection.AxiomGate

namespace Sim

/-- An engine's counters: a name and a count each (for example the steps on each path). -/
abbrev Engine_Counters := Array (String × Nat)

/-- One engine, as a harness or a theorem sees it one step at a time (module header). -/
structure Engine_Core (Start Input Output Halt View : Type) (σ : Type) where
  name      : String
  load      : Start → σ
  step      : Input → σ → Except (Halt × σ) (Output × σ)
  stepStats : Input → σ → Except (Halt × σ) (Output × σ) × Engine_Counters
  view      : σ → View
  logLine   : σ → σ → Option String
  save?     : Option (σ → ByteArray)
  restore?  : Option (ByteArray → Except String σ)

/-- What engines are proved against: the view a start stands for, and one step on views
(`.error h`: the reference stops, for reason `h`). -/
structure Engine_Reference (Start Input Output Halt View : Type) where
  start : Start → View
  step  : Input → View → Except Halt (Output × View)

/-- **The contract**: `E` steps as `R`, seen through `view`, from every state with `Inv` (module
header). -/
structure Engine_Core.SoundWith {Start Input Output Halt View σ : Type}
    (E : Engine_Core Start Input Output Halt View σ) (R : Engine_Reference Start Input Output Halt View)
    (Inv : σ → Prop) : Prop where
  load  : ∀ x, E.view (E.load x) = R.start x
  step  : ∀ q, Inv q → ∀ i o q', E.step i q = .ok (o, q') →
    Inv q' ∧ R.step i (E.view q) = .ok (o, E.view q')
  stats : ∀ i q, (E.stepStats i q).1 = E.step i q
  ckpt  : ∀ sv rs, E.save? = some sv → E.restore? = some rs → ∀ q, Inv q →
    ∃ q', rs (sv q) = .ok q' ∧ Inv q' ∧ E.view q' = E.view q

/-- `E` has the contract with some invariant. -/
def Engine_Core.Sound {Start Input Output Halt View σ : Type}
    (E : Engine_Core Start Input Output Halt View σ) (R : Engine_Reference Start Input Output Halt View) :
    Prop :=
  ∃ Inv : σ → Prop, E.SoundWith R Inv

/-- **Exact stops**: from a state with `Inv`, when `E` does not step, the reference stops for the same
reason, and the state `E` hands back keeps `Inv` and stands for the same view. -/
structure Engine_Core.Halts_As {Start Input Output Halt View σ : Type}
    (E : Engine_Core Start Input Output Halt View σ) (R : Engine_Reference Start Input Output Halt View)
    (Inv : σ → Prop) : Prop where
  halt : ∀ q, Inv q → ∀ i h q', E.step i q = .error (h, q') →
    Inv q' ∧ E.view q' = E.view q ∧ R.step i (E.view q) = .error h

section
variable {Start Input Output Halt View σ : Type}

/-! ## Runs -/

/-- The engine's steps on `ins` from `q`: each step's output and the view of the state after it,
and the state after the last step. The first stop ends the run with its reason. -/
def Engine_Core.trace (E : Engine_Core Start Input Output Halt View σ) :
    σ → List Input → Except Halt (List (Output × View) × σ)
  | q, [] => .ok ([], q)
  | q, i :: rest =>
    match E.step i q with
    | .error (h, _) => .error h
    | .ok (o, q') =>
      match E.trace q' rest with
      | .error h => .error h
      | .ok (rs, qf) => .ok ((o, E.view q') :: rs, qf)

/-- The reference's steps on `ins` from `v`, as `Engine_Core.trace` gives them. -/
def Engine_Reference.trace (R : Engine_Reference Start Input Output Halt View) :
    View → List Input → Except Halt (List (Output × View) × View)
  | v, [] => .ok ([], v)
  | v, i :: rest =>
    match R.step i v with
    | .error h => .error h
    | .ok (o, v') =>
      match R.trace v' rest with
      | .error h => .error h
      | .ok (rs, vf) => .ok ((o, v') :: rs, vf)

/-- One step seen through `view`: its output and the view after it, or why it stopped. -/
def Engine_Core.stepView (E : Engine_Core Start Input Output Halt View σ) (i : Input) (q : σ) :
    Except Halt (Output × View) :=
  match E.step i q with
  | .error (h, _) => .error h
  | .ok (o, q') => .ok (o, E.view q')

variable {E : Engine_Core Start Input Output Halt View σ} {R : Engine_Reference Start Input Output Halt View}
  {Inv : σ → Prop}

/-- **A completed run from a state with the invariant is the reference's run** from its view (from
the contract's step part alone). -/
theorem Engine_Core.trace_inv
    (hstep : ∀ q, Inv q → ∀ i o q', E.step i q = .ok (o, q') →
      Inv q' ∧ R.step i (E.view q) = .ok (o, E.view q')) :
    ∀ (ins : List Input) (q : σ) (rs : List (Output × View)) (qf : σ), Inv q →
      E.trace q ins = .ok (rs, qf) → Inv qf ∧ R.trace (E.view q) ins = .ok (rs, E.view qf)
  | [], q, rs, qf, hq, h => by
    simp only [Engine_Core.trace] at h
    cases h
    exact ⟨hq, rfl⟩
  | i :: rest, q, rs, qf, hq, h => by
    simp only [Engine_Core.trace] at h
    split at h
    · cases h
    · rename_i o q' hs
      split at h
      · cases h
      · rename_i rs' qf' hr
        cases h
        obtain ⟨hq', hR⟩ := hstep q hq i o q' hs
        obtain ⟨hqf, hR'⟩ := Engine_Core.trace_inv hstep rest q' rs' qf hq' hr
        refine ⟨hqf, ?_⟩
        simp only [Engine_Reference.trace, hR, hR']

/-- **A completed run from a loaded state is the reference's run from its start.** -/
theorem Engine_Core.SoundWith.trace_load (h : E.SoundWith R Inv) (x : Start) (hl : Inv (E.load x))
    (ins : List Input) (rs : List (Output × View)) (qf : σ) (hr : E.trace (E.load x) ins = .ok (rs, qf)) :
    Inv qf ∧ R.trace (R.start x) ins = .ok (rs, E.view qf) := by
  have := Engine_Core.trace_inv h.step ins (E.load x) rs qf hl hr
  rwa [h.load] at this

/-- **With exact stops, a stopped run is the reference's stop.** -/
theorem Engine_Core.trace_halts
    (hstep : ∀ q, Inv q → ∀ i o q', E.step i q = .ok (o, q') →
      Inv q' ∧ R.step i (E.view q) = .ok (o, E.view q'))
    (hhalt : E.Halts_As R Inv) :
    ∀ (ins : List Input) (q : σ) (h : Halt), Inv q → E.trace q ins = .error h → R.trace (E.view q) ins = .error h
  | [], q, h, _, hr => by simp only [Engine_Core.trace] at hr; cases hr
  | i :: rest, q, h, hq, hr => by
    simp only [Engine_Core.trace] at hr
    split at hr
    · rename_i h' q' hs
      cases hr
      obtain ⟨_, _, hR⟩ := hhalt.halt q hq i h q' hs
      simp only [Engine_Reference.trace, hR]
    · rename_i o q' hs
      obtain ⟨hq', hR⟩ := hstep q hq i o q' hs
      split at hr
      · rename_i h' hr'
        cases hr
        simp only [Engine_Reference.trace, hR, Engine_Core.trace_halts hstep hhalt rest q' h hq' hr']
      · cases hr

/-- **With exact stops, a run is the reference's run**, seen through `view`: the same results and
last view, or the same stop. -/
theorem Engine_Core.trace_exact
    (hstep : ∀ q, Inv q → ∀ i o q', E.step i q = .ok (o, q') →
      Inv q' ∧ R.step i (E.view q) = .ok (o, E.view q'))
    (hhalt : E.Halts_As R Inv) (ins : List Input) (q : σ) (hq : Inv q) :
    (E.trace q ins).map (fun r => (r.1, E.view r.2)) = R.trace (E.view q) ins := by
  cases hr : E.trace q ins with
  | error h => rw [Engine_Core.trace_halts hstep hhalt ins q h hq hr]; rfl
  | ok r =>
    obtain ⟨rs, qf⟩ := r
    rw [(Engine_Core.trace_inv hstep ins q rs qf hq hr).2]
    rfl

/-- One step, with the contract and exact stops, is the reference's step on the view. -/
theorem Engine_Core.stepView_eq (h : E.SoundWith R Inv) (hhalt : E.Halts_As R Inv) (q : σ) (hq : Inv q)
    (i : Input) : E.stepView i q = R.step i (E.view q) := by
  unfold Engine_Core.stepView
  split
  · rename_i h' q' hs
    exact (hhalt.halt q hq i h' q' hs).2.2.symm
  · rename_i o q' hs
    exact (h.step q hq i o q' hs).2.symm

end

/-! ## Two engines -/

section
variable {Start Input Output Halt View σ₁ σ₂ : Type}
  {E₁ : Engine_Core Start Input Output Halt View σ₁} {E₂ : Engine_Core Start Input Output Halt View σ₂}
  {R : Engine_Reference Start Input Output Halt View} {I₁ : σ₁ → Prop} {I₂ : σ₂ → Prop}

/-- **Two engines with the contract and exact stops take the same step** from states that view the
same: the same output and the same view after it, or the same stop. This is what a lockstep harness
checks at every step. -/
theorem Engine_Core.step_agree (h₁ : E₁.SoundWith R I₁) (x₁ : E₁.Halts_As R I₁) (h₂ : E₂.SoundWith R I₂)
    (x₂ : E₂.Halts_As R I₂) (q₁ : σ₁) (q₂ : σ₂) (hq₁ : I₁ q₁) (hq₂ : I₂ q₂) (hv : E₁.view q₁ = E₂.view q₂)
    (i : Input) : E₁.stepView i q₁ = E₂.stepView i q₂ := by
  rw [Engine_Core.stepView_eq h₁ x₁ q₁ hq₁, Engine_Core.stepView_eq h₂ x₂ q₂ hq₂, hv]

/-- **Two engines with the contract agree**: loaded from one start, two completed runs on the same
inputs give the same results and end in states with the same view. -/
theorem Engine_Core.SoundWith.agree (h₁ : E₁.SoundWith R I₁) (h₂ : E₂.SoundWith R I₂) (x : Start)
    (l₁ : I₁ (E₁.load x)) (l₂ : I₂ (E₂.load x)) (ins : List Input) (rs₁ rs₂ : List (Output × View))
    (qf₁ : σ₁) (qf₂ : σ₂) (r₁ : E₁.trace (E₁.load x) ins = .ok (rs₁, qf₁))
    (r₂ : E₂.trace (E₂.load x) ins = .ok (rs₂, qf₂)) : rs₁ = rs₂ ∧ E₁.view qf₁ = E₂.view qf₂ := by
  have a := (h₁.trace_load x l₁ ins rs₁ qf₁ r₁).2
  have b := (h₂.trace_load x l₂ ins rs₂ qf₂ r₂).2
  rw [a] at b
  injection b with b
  injection b with b₁ b₂
  exact ⟨b₁, b₂⟩

/-- **Two engines with the contract and exact stops run alike**: loaded from one start, their runs on
the same inputs are the same seen through `view`, stops included. -/
theorem Engine_Core.trace_agree_exact (h₁ : E₁.SoundWith R I₁) (x₁ : E₁.Halts_As R I₁)
    (h₂ : E₂.SoundWith R I₂) (x₂ : E₂.Halts_As R I₂) (x : Start) (l₁ : I₁ (E₁.load x)) (l₂ : I₂ (E₂.load x))
    (ins : List Input) :
    (E₁.trace (E₁.load x) ins).map (fun r => (r.1, E₁.view r.2)) =
      (E₂.trace (E₂.load x) ins).map (fun r => (r.1, E₂.view r.2)) := by
  rw [Engine_Core.trace_exact h₁.step x₁ ins _ l₁, Engine_Core.trace_exact h₂.step x₂ ins _ l₂, h₁.load,
    h₂.load]

end

end Sim

#audit_axioms Sim.Engine_Core.trace_inv
#audit_axioms Sim.Engine_Core.SoundWith.trace_load
#audit_axioms Sim.Engine_Core.trace_halts
#audit_axioms Sim.Engine_Core.trace_exact
#audit_axioms Sim.Engine_Core.stepView_eq
#audit_axioms Sim.Engine_Core.step_agree
#audit_axioms Sim.Engine_Core.SoundWith.agree
#audit_axioms Sim.Engine_Core.trace_agree_exact
