/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT: one interface for an ISA's simulators (`IsaEngine`)

An ISA has several simulators: a reference model written for proofs, a fast interpreter, later a
decode cache, basic blocks, generated code. Each is an engine, `IsaEngine Ref σ`:
- `σ` is the engine's own state (a fast interpreter keeps machine words and pages);
- `Ref` is the ISA's reference state, the one the proofs speak about (RISC-V route 1: `Arch_Model`'s
  machine and the driver's tick count).

A driver (`lift_run`), a lockstep harness and the proofs use only these fields:
- `name`: the word that selects the engine (`engine:<name>`);
- `load img tohost`: the start state for a program image (`HDLProof.Run.Image`) and the address
  of the program's exit device (RISC-V: HTIF's `tohost` symbol);
- `run s n`: at most `n` steps; the state, why the run stopped (`Stop`) and the steps left;
- `runStats s n`: the same run, with the engine's counters (for example the steps on each path);
- `view s`: the reference state that `s` stands for;
- `commitLine s s'`: the commit-log line of the step from `s` to `s'`, if it retired an instruction;
- `save?`, `restore?`: checkpoints, when the engine has them.

One step is `run s 1`. `logRun` writes a commit log on top of it (`runStats s 1`, step by step),
for every engine.

**The contract** (`IsaEngine.SoundWith E R Inv`) says that `E` runs as the reference `R` does,
seen through `view`:
- the loaded state stands for the reference's start state;
- from a state with the invariant `Inv`, a run of `n` steps keeps `Inv` and is `n` steps of the
  reference's loop (`IsaRef.runN`), with the same stop reason and the same steps left;
- the counting run is the run;
- a restored checkpoint stands for the saved state.

`IsaRef.runN` is `runByStep` on the reference's step: the same loop every engine's run is compared
with. `runByStep_view` proves the contract's run part for any engine whose run is `runByStep` on
a step that commutes with `view` (`IsaEngine.ofStep`, `ofStep_sound`). `SoundWith.agree`: two engines
with the contract, loaded from the same image, run to the same reference state.

What follows from the contract is proved once, here or per ISA, not per engine. For RISC-V route
1, every engine with the contract equals Sail's model on ClassI runs
(`LIFTRVSail.Sail_Bridge.engine_eq_sail_on_classI`).

Every engine is also a core engine (`IsaEngine.toEngineCore`: `Sim.Engine_Core`,
`LeanSemanticPrimitives/Sim/Engine_Core.lean`, the structure the RTL routes' engines map into too), one
step at a time; the contract gives the core's, with exact stops (`IsaEngine.SoundWith.toEngineCore`,
`IsaEngine.SoundWith.halts_as`), so the core's theorems and its lockstep harness apply to every engine.

`select engines name` picks an engine by its name. An engine's state type is part of the engine,
so `AnyEngine` lives in `Type 1`; a driver matches on `select`'s result and passes the engine to a
function that is generic in `σ`.

Format and use: `pass/ISA/formats/isa_engine.md`.
-/
import HDLProof.Run.Image
import LeanSemanticPrimitives.Sim.Engine_Core

namespace LIFT

/-- Why a run stopped. -/
inductive Stop where
  /-- the program reported its end (RISC-V: HTIF's `tohost`) -/
  | done
  /-- a step the engine does not model (RISC-V route 1: a compressed instruction, until M4) -/
  | unsupported
  /-- the step budget ran out -/
  | fuel
  deriving Repr, DecidableEq, Inhabited

/-- At most `n` steps of `step` from `s`: stop when `done s` holds, or when `step` gives `none`.
Returns the state, why it stopped and the steps left of the budget. -/
def runByStep {α : Type} (step : α → Option α) (done : α → Bool) : Nat → α → α × Stop × Nat
  | 0, s => (s, .fuel, 0)
  | n + 1, s =>
    if done s then (s, .done, n + 1)
    else match step s with
      | some s' => runByStep step done n s'
      | none => (s, .unsupported, n + 1)

/-- The reference an ISA's engines are proved against: its start state for a program image, its
step (`none`: a step it does not model) and when the program has ended. -/
structure IsaRef (Ref : Type) where
  start : HDLProof.Run.Image → Option Nat → Ref
  step  : Ref → Option Ref
  done  : Ref → Bool

/-- The reference's loop: at most `n` steps. -/
def IsaRef.runN {Ref : Type} (R : IsaRef Ref) (n : Nat) (r : Ref) : Ref × Stop × Nat :=
  runByStep R.step R.done n r

/-- An engine's counters: a name and a count each (for example the steps on each path). -/
abbrev Counters := Array (String × Nat)

/-- One simulator of an ISA, as a driver runs it (see the module header). -/
structure IsaEngine (Ref : Type) (σ : Type) where
  name       : String
  load       : HDLProof.Run.Image → Option Nat → σ
  run        : σ → Nat → σ × Stop × Nat
  runStats   : σ → Nat → (σ × Stop × Nat) × Counters
  view       : σ → Ref
  commitLine : σ → σ → Option String
  save?      : Option (σ → ByteArray) := none
  restore?   : Option (ByteArray → Except String σ) := none

/-- **The contract**: `E` runs as `R`, seen through `view`, from every state with `Inv` (module
header). -/
structure IsaEngine.SoundWith {Ref σ : Type} (E : IsaEngine Ref σ) (R : IsaRef Ref) (Inv : σ → Prop) :
    Prop where
  load  : ∀ img tohost, E.view (E.load img tohost) = R.start img tohost
  run   : ∀ s, Inv s → ∀ n, Inv (E.run s n).1 ∧ (E.view (E.run s n).1, (E.run s n).2) = R.runN n (E.view s)
  stats : ∀ s n, (E.runStats s n).1 = E.run s n
  ckpt  : ∀ sv rs, E.save? = some sv → E.restore? = some rs → ∀ s, Inv s →
    ∃ s', rs (sv s) = .ok s' ∧ Inv s' ∧ E.view s' = E.view s

/-! ## Runs from a step -/

/-- **A run of a step that commutes with `view` is the reference's run.** If `step` keeps `Inv` and
is the reference's step on the view, and `done` is the reference's on the view, then `runByStep`
keeps `Inv` and is the reference's loop on the view. -/
theorem runByStep_view {α Ref : Type} (step : α → Option α) (done : α → Bool) (view : α → Ref)
    (R : IsaRef Ref) (Inv : α → Prop)
    (hstep : ∀ s, Inv s → (∀ s', step s = some s' → Inv s') ∧ (step s).map view = R.step (view s))
    (hdone : ∀ s, done s = R.done (view s)) :
    ∀ n s, Inv s → Inv (runByStep step done n s).1 ∧
      (view (runByStep step done n s).1, (runByStep step done n s).2) = R.runN n (view s) := by
  intro n
  induction n with
  | zero => intro s h; exact ⟨h, rfl⟩
  | succ n ih =>
    intro s h
    obtain ⟨hinv, hv⟩ := hstep s h
    simp only [IsaRef.runN, runByStep, ← hdone s]
    split
    · exact ⟨h, rfl⟩
    · cases hs : step s with
      | none =>
        rw [hs, Option.map_none] at hv
        rw [← hv]
        exact ⟨h, rfl⟩
      | some s' =>
        rw [hs, Option.map_some] at hv
        rw [← hv]
        exact ih s' (hinv s' hs)

/-- The engine of a step: its run is `runByStep`, and its one counter, named after the engine,
counts the steps run. -/
def IsaEngine.ofStep {Ref σ : Type} (name : String) (load : HDLProof.Run.Image → Option Nat → σ)
    (step : σ → Option σ) (done : σ → Bool) (view : σ → Ref) (commitLine : σ → σ → Option String) :
    IsaEngine Ref σ where
  name := name
  load := load
  run s n := runByStep step done n s
  runStats s n :=
    let r := runByStep step done n s
    (r, #[(name, n - r.2.2)])
  view := view
  commitLine := commitLine

/-- The engine of a step has the contract when its step and its end test are the reference's on
the view, and its load is the reference's start. -/
theorem IsaEngine.ofStep_sound {Ref σ : Type} (name : String) (load : HDLProof.Run.Image → Option Nat → σ)
    (step : σ → Option σ) (done : σ → Bool) (view : σ → Ref) (commitLine : σ → σ → Option String)
    (R : IsaRef Ref) (Inv : σ → Prop)
    (hload : ∀ img tohost, view (load img tohost) = R.start img tohost)
    (hstep : ∀ s, Inv s → (∀ s', step s = some s' → Inv s') ∧ (step s).map view = R.step (view s))
    (hdone : ∀ s, done s = R.done (view s)) :
    (IsaEngine.ofStep name load step done view commitLine).SoundWith R Inv where
  load := hload
  run s h n := runByStep_view step done view R Inv hstep hdone n s h
  stats _ _ := rfl
  ckpt _ _ h := by simp [IsaEngine.ofStep] at h

/-! ## What follows from the contract -/

/-- From a loaded state with the invariant, a run is the reference's loop from its start state. -/
theorem IsaEngine.SoundWith.run_load {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref}
    {Inv : σ → Prop} (h : E.SoundWith R Inv) (img : HDLProof.Run.Image) (tohost : Option Nat)
    (hl : Inv (E.load img tohost)) (n : Nat) :
    (E.view (E.run (E.load img tohost) n).1, (E.run (E.load img tohost) n).2) =
      R.runN n (R.start img tohost) := by
  rw [(h.run _ hl n).2, h.load]

/-- **Two engines with the contract agree**: loaded from the same image, `n` steps of each end in
the same reference state, with the same stop reason and the same steps left. -/
theorem IsaEngine.SoundWith.agree {Ref σ₁ σ₂ : Type} {E₁ : IsaEngine Ref σ₁} {E₂ : IsaEngine Ref σ₂}
    {R : IsaRef Ref} {I₁ : σ₁ → Prop} {I₂ : σ₂ → Prop} (h₁ : E₁.SoundWith R I₁) (h₂ : E₂.SoundWith R I₂)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (l₁ : I₁ (E₁.load img tohost))
    (l₂ : I₂ (E₂.load img tohost)) (n : Nat) :
    (E₁.view (E₁.run (E₁.load img tohost) n).1, (E₁.run (E₁.load img tohost) n).2) =
      (E₂.view (E₂.run (E₂.load img tohost) n).1, (E₂.run (E₂.load img tohost) n).2) := by
  rw [h₁.run_load img tohost l₁, h₂.run_load img tohost l₂]

/-! ## The engine as a core engine (`Sim.Engine_Core`)

Every Lean simulation engine maps into one core structure (`LeanSemanticPrimitives/Sim/Engine_Core.lean`), the
RTL routes' engines too (`Compiler.Engine.toEngineCore`). An ISA engine is a core engine one step at a time:
its start is an image and the address of the exit device; its step takes no input and gives no output: it is
`run s 1`, which either took the step (`fuel`: the budget of one is spent) or stopped (`done`, `unsupported`);
its counting step is `runStats s 1`; its log line is its commit line; its checkpoints are its own. The
reference's step is one step of its loop (`R.runN 1`). The run contract at `n = 1` gives the core's contract,
with exact stops (`IsaEngine.SoundWith.toEngineCore`, `IsaEngine.SoundWith.halts_as`). The fast `run` with a
budget, and what follows from its contract (`run_load`, `agree`), stay this structure's own: the core has no
run with a budget. -/

/-- One step as the core sees it, from `run s 1`: `fuel` means the step was taken. -/
def stepResultOf {σ : Type} : σ × Stop × Nat → Except (Stop × σ) (Unit × σ)
  | (s', .fuel, _) => .ok ((), s')
  | (s', st, _) => .error (st, s')

/-- The engine as a core engine (section header). -/
@[inline] def IsaEngine.toEngineCore {Ref σ : Type} (E : IsaEngine Ref σ) :
    Sim.Engine_Core (HDLProof.Run.Image × Option Nat) Unit Unit Stop Ref σ where
  name := E.name
  load x := E.load x.1 x.2
  step _ s := stepResultOf (E.run s 1)
  stepStats _ s :=
    let r := E.runStats s 1
    (stepResultOf r.1, r.2)
  view := E.view
  logLine := E.commitLine
  save? := E.save?
  restore? := E.restore?

/-- The reference as a core reference: its start, and one step of its loop. -/
def IsaRef.toEngineReference {Ref : Type} (R : IsaRef Ref) :
    Sim.Engine_Reference (HDLProof.Run.Image × Option Nat) Unit Unit Stop Ref where
  start x := R.start x.1 x.2
  step _ r :=
    match R.runN 1 r with
    | (r', .fuel, _) => .ok ((), r')
    | (_, st, _) => .error st

/-- One step of the reference's loop that stops leaves the state as it was. -/
theorem IsaRef.runN_one_stop {Ref : Type} (R : IsaRef Ref) {r r' : Ref} {st : Stop} {k : Nat}
    (h : R.runN 1 r = (r', st, k)) (hst : st ≠ .fuel) : r' = r := by
  simp only [IsaRef.runN, runByStep] at h
  split at h
  · cases h; rfl
  · split at h
    · cases h; exact absurd rfl hst
    · cases h; rfl

/-- **An engine with the contract is a core engine with the core's contract** against the reference as a
core reference. -/
theorem IsaEngine.SoundWith.toEngineCore {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref}
    {Inv : σ → Prop} (h : E.SoundWith R Inv) : E.toEngineCore.SoundWith R.toEngineReference Inv where
  load x := h.load x.1 x.2
  step s hs _ o s' hst := by
    obtain ⟨hinv, hrun⟩ := h.run s hs 1
    simp only [IsaEngine.toEngineCore] at hst ⊢
    simp only [IsaRef.toEngineReference]
    generalize E.run s 1 = r at hinv hrun hst
    obtain ⟨s1, st, k⟩ := r
    rw [← hrun]
    cases st with
    | fuel =>
      simp only [stepResultOf, Except.ok.injEq, Prod.mk.injEq] at hst
      obtain ⟨-, rfl⟩ := hst
      exact ⟨hinv, rfl⟩
    | done => simp [stepResultOf] at hst
    | unsupported => simp [stepResultOf] at hst
  stats _ s := by
    simp only [IsaEngine.toEngineCore]
    rw [h.stats s 1]
  ckpt sv rs hsv hrs s hs := h.ckpt sv rs hsv hrs s hs

/-- **An engine with the contract stops exactly as the reference does**, seen as a core engine: where it
stops, the reference stops for the same reason, and the state it hands back has the invariant and the
same view. -/
theorem IsaEngine.SoundWith.halts_as {Ref σ : Type} {E : IsaEngine Ref σ} {R : IsaRef Ref}
    {Inv : σ → Prop} (h : E.SoundWith R Inv) : E.toEngineCore.Halts_As R.toEngineReference Inv where
  halt s hs _ st s' hst := by
    obtain ⟨hinv, hrun⟩ := h.run s hs 1
    simp only [IsaEngine.toEngineCore] at hst ⊢
    simp only [IsaRef.toEngineReference]
    generalize E.run s 1 = r at hinv hrun hst
    obtain ⟨s1, st1, k⟩ := r
    have hv := IsaRef.runN_one_stop R hrun.symm
    rw [← hrun]
    cases st1 with
    | fuel => simp [stepResultOf] at hst
    | done =>
      simp only [stepResultOf, Except.error.injEq, Prod.mk.injEq] at hst
      obtain ⟨rfl, rfl⟩ := hst
      exact ⟨hinv, hv (by decide), rfl⟩
    | unsupported =>
      simp only [stepResultOf, Except.error.injEq, Prod.mk.injEq] at hst
      obtain ⟨rfl, rfl⟩ := hst
      exact ⟨hinv, hv (by decide), rfl⟩

/-! ## The commit log -/

/-- Add counters by name. -/
def addCounters (acc c : Counters) : Counters :=
  c.foldl (init := acc) fun acc (k, v) =>
    match acc.findIdx? (·.1 == k) with
    | some i => acc.modify i fun (k, w) => (k, w + v)
    | none => acc.push (k, v)

/-- `logRun`'s loop: the steps one at a time, from the counters so far. -/
def IsaEngine.logLoop {Ref σ : Type} (E : IsaEngine Ref σ) (emit : String → IO Unit) :
    σ → Nat → Counters → IO ((σ × Stop × Nat) × Counters)
  | s, 0, cs => pure ((s, .fuel, 0), cs)
  | s, n + 1, cs =>
    match E.runStats s 1 with
    | ((s', .fuel, _), c) => do
      if let some l := E.commitLine s s' then emit l
      E.logLoop emit s' n (addCounters cs c)
    | ((s', st, _), _) => pure ((s', st, n + 1), cs)

/-- Run at most `n` steps one at a time (`runStats s 1`), and hand each step's commit-log line to
`emit`. It stops where `run s n` stops, and adds up the engine's counters. -/
def IsaEngine.logRun {Ref σ : Type} (E : IsaEngine Ref σ) (emit : String → IO Unit) (s : σ) (n : Nat) :
    IO ((σ × Stop × Nat) × Counters) :=
  let ((s, _, _), cs) := E.runStats s 0
  E.logLoop emit s n cs

/-! ## Choosing an engine -/

/-- An engine with its state type, as a list of engines holds it. -/
structure AnyEngine (Ref : Type) where
  σ      : Type
  engine : IsaEngine Ref σ

/-- The engine called `name`, or a message naming the engines there are. -/
def select {Ref : Type} (engines : List (AnyEngine Ref)) (name : String) : Except String (AnyEngine Ref) :=
  match engines.find? (·.engine.name == name) with
  | some b => .ok b
  | none => .error s!"unknown engine {name} (engines: {", ".intercalate (engines.map (·.engine.name))})"

/-- `select` returns an engine of the list, with the name asked for. -/
theorem select_mem {Ref : Type} {engines : List (AnyEngine Ref)} {name : String} {b : AnyEngine Ref}
    (h : select engines name = .ok b) : b ∈ engines ∧ b.engine.name = name := by
  unfold select at h
  split at h
  · rename_i b' hf
    cases h
    exact ⟨List.mem_of_find?_eq_some hf, by simpa using List.find?_some hf⟩
  · cases h

end LIFT
