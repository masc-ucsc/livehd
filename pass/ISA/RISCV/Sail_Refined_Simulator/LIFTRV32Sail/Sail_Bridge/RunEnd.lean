/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: runs to the program's end (milestone M4: device accesses)

The run theorems (`Run.lean`, `FastSail.lean`, `EndToEnd.lean`) follow a run while HTIF has not
signalled the end. A program ends with a store to HTIF's `tohost` that sets `done`. This module
follows the run one step further, through that store, to the program's real end, once for any steps
with `StepRun P` and a last step `Q` (each `StepOK`).

**How the two loops end, from the code.**
- Sail's loop body (`Sail/model/LeanRV32IMC/Step.lean`, `loop.while_body_0`) runs `try_step`, and
  then, if `htif_done`, reads the exit code and returns the loop variables unchanged: no tick of the
  clock. Its condition (`loop.while_cond_0`) then stops the loop (`loopBody_end`, `loop_while_done`).
- `RV32_Arch_Model`'s driver step (`RV32_Arch_Model.driverStep`), which the engines run, ticks the clock every second step
  and does not look at `done`; the engines' run (`Fast_Engine.archRunN`) stops at `done` before the next step,
  with the stop reason `.done`.

So after the last step Sail's state is related (`Rel`) to `RV32_Arch_Model`'s machine after the last `try_step`
(`a'` below), and the engine's view is that machine after the driver's last step: `a'` itself, or
`tick_clock a'` when the last step is the second since the last tick (only `mcycle`, `mtime` and
`mip` differ then; HTIF and `minstret` do not: `tick_clock_htif`, `tick_clock_minstret`).

**The theorems.**
- `arch_eq_sail_to_end_run`: `n` steps of `P` and one `Q` step that sets `done`: every number of
  further iterations of Sail's generated loop stays in the same state (`loop.while_0 (n + 1 + r)`).
- `sail_loop_to_end_run`: Sail's own `loop ()` returns, in that state (when `n + 1 ≤ 2 ^ 62`).
- `engine_eq_sail_to_end_run`: every engine with the contract stops there with `.done`, for any fuel
  `n + 2 + r` (`r + 1` steps left).
- `engine_eq_sail_to_end_from_image_run`, `lift_eq_sail_to_end_from_image_run`: the same from a
  program image (the loader, the start, the run); `lift_exit_eq_sail_to_end_run`: `lift_run`'s verdict
  (stop reason `.done`, exit code, `minstret`) is Sail's.

The class with device accesses (`ClassIMD.lean`) instantiates them.

**Steps that may trap** (milestone M4: traps). Each theorem is proved once more generally, for steps
`RV32_Arch_Model` and Sail agree on whatever their result (`StepAgree`, the machine after the step `stepNext`):
`StepRunAny P` for the run, `StepEndAny Q` for the last step (it sets `done`), on the run
`RunEndAny P Q` (`…_to_end_any`). The forms above are their instances, statements unchanged
(`StepRun.toAny`, `StepEndAny.of_ok`, `RunEnd.toAny`); the class with traps (`ClassIMT.lean`) is
another. No proof here unfolds `bind` or `EStateM.bind`: Sail's monad is stepped with `bind_apply`
(`Device.lean`).

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.EndToEnd
import LIFTRV32Sail.Sail_Bridge.Device

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT

variable {a : RV32_Arch_Model.Machine} {s : St} {P Q : RV32_Arch_Model.Machine → Prop}

set_option maxHeartbeats 4000000

/-! ## Facts about `RV32_Arch_Model`'s run -/

theorem tick_clock_minstret : (RV32_Arch_Model.tick_clock a).csr.minstret = a.csr.minstret := by
  unfold RV32_Arch_Model.tick_clock RV32_Arch_Model.clint_dispatch; split <;> rfl

/-- The driver's step on a `StepOK` step. -/
theorem arch_driverStep_ok (hs : StepOK a) (hinv : Inv a) (i : Nat) :
    RV32_Arch_Model.driverStep a i = some (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)) := by
  rw [← stepNext_of hs hinv]
  exact arch_driverStep_agree (hs.agree hinv) i

/-- One more driver step: `archRunN (n + 1)` is `archRunN n`, then one `RV32_Arch_Model.driverStep`. -/
theorem archRunN_succ : ∀ (n : Nat) (p : RV32_Arch_Model.Machine × Nat),
    archRunN (n + 1) p = (archRunN n p).bind (fun q => RV32_Arch_Model.driverStep q.1 q.2)
  | 0, (m, i) => by simp only [archRunN, Option.bind_some]; cases RV32_Arch_Model.driverStep m i <;> rfl
  | n + 1, (m, i) => by
    rw [archRunN, archRunN]
    cases RV32_Arch_Model.driverStep m i with
    | none => rfl
    | some q => simp only [Option.bind_some]; exact archRunN_succ n q

/-- On a run of `P` steps (`StepRunAny`: each may retire or trap) from a state related to Sail's, with
HTIF running, the engines' run (`Fast_Engine.archRunN`) with fuel `n + j` runs the `n` steps and goes on from
where `archRunN` ends. -/
theorem archRunN_agree_add_any (hP : StepRunAny P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ q, archRunN n (a, i) = some q ∧ ∀ j, Fast_Engine.archRunN (n + j) (a, i) = Fast_Engine.archRunN j q
  | 0, a, i, _, _, _, _ => ⟨(a, i), rfl, fun j => by rw [Nat.zero_add]⟩
  | n + 1, a, i, s, h, hd, ⟨hs, hrest⟩ => by
    obtain ⟨s1, _, h1, _⟩ := loopBody_any hP h hs hd i 0
    have hdrv := arch_driverStep_agree (hP.ok hs h.inv) i
    have hd1 : (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)).1.htif.done =
        false := by
      split <;> simp only [tick_clock_htif, hP.done hs h.inv hd]
    generalize (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)) = p
      at h1 hdrv hd1
    obtain ⟨q, hq, hf⟩ := archRunN_agree_add_any hP n p.1 p.2 s1 h1 hd1 (hrest _ hdrv)
    refine ⟨q, ?_, fun j => ?_⟩
    · simp only [archRunN, hdrv, Option.bind_some]; exact hq
    · rw [show n + 1 + j = (n + j) + 1 by omega]
      simp only [Fast_Engine.archRunN, hd, hdrv, Bool.false_eq_true, ite_false]
      exact hf j

/-- On a run of `P` steps (`StepRun`) from a state related to Sail's, with HTIF running, the engines'
run (`Fast_Engine.archRunN`) with fuel `n + j` runs the `n` steps and goes on from where `archRunN` ends. -/
theorem archRunN_agree_add (hP : StepRun P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ q, archRunN n (a, i) = some q ∧ ∀ j, Fast_Engine.archRunN (n + j) (a, i) = Fast_Engine.archRunN j q :=
  archRunN_agree_add_any hP.toAny

/-! ## Sail's loop at the end -/

/-- **Sail's loop stops at HTIF's end**: from a state where `htif_done` holds, every number of
iterations of the generated loop checks the condition and stops, state and loop variables unchanged. -/
theorem loop_while_done (h : Rel a s) (hd : a.htif.done = true) (m : Nat) (iv : Nat × Nat) :
    loop.while_0 m iv s = .ok iv s := by
  have hdone := h.readReg .htif_done _ rfl
  simp only [expect, hd] at hdone
  obtain ⟨i, k⟩ := iv
  cases m with
  | zero => rfl
  | succ m =>
    rw [loop_while_succ]
    sail_rw [loop.while_cond_0, hdone, LeanRV32IMC.Functions.not, Bool.not_true]

/-- **The last iteration, for a step of any result**: on a step `RV32_Arch_Model` and Sail agree on, after which
HTIF has signalled the end, Sail's loop body is `try_step` alone: the loop variables are unchanged, and
the state is related to `RV32_Arch_Model`'s machine after the step. -/
theorem loopBody_end_any (h : Rel a s) (hs : StepAgree a) (hend : (stepNext a).htif.done = true) (i k : Nat) :
    ∃ s', loop.while_body_0 (i, k) s = .ok (i, k) s' ∧ Rel (stepNext a) s' ∧ Frame s s' := by
  obtain ⟨s1, hstep, h1, hf1⟩ := hs.sail s h k
  refine ⟨s1, ?_, h1, hf1⟩
  have hdone := h1.readReg .htif_done _ rfl
  simp only [expect, hend] at hdone
  have hexit := h1.readReg .htif_exit_code _ rfl
  sail_rw [loop.while_body_0, hstep, hdone, hexit]

/-- **The last iteration**: on a `StepOK` step after which HTIF has signalled the end, Sail's loop body
is `try_step` alone (it reads the exit code, and neither counts the step for the clock nor ticks it):
the loop variables are unchanged, and the state is related to `RV32_Arch_Model`'s machine after the step. -/
theorem loopBody_end (h : Rel a s) (hs : StepOK a) (hend : (stepResult a).htif.done = true) (i k : Nat) :
    ∃ s', loop.while_body_0 (i, k) s = .ok (i, k) s' ∧ Rel (stepResult a) s' ∧ Frame s s' := by
  rw [← stepNext_of hs h.inv] at hend ⊢
  exact loopBody_end_any h (hs.agree h.inv) hend i k

/-- `n` steps of `P` and then one `Q` step that ends the program: the run `RV32_Arch_Model` makes to the program's
end (HTIF's `done`), as a predicate on `RV32_Arch_Model`'s run. -/
def RunEnd (P Q : RV32_Arch_Model.Machine → Prop) (n : Nat) (p : RV32_Arch_Model.Machine × Nat) : Prop :=
  RunOf P n p ∧ ∀ q, archRunN n p = some q → Q q.1 ∧ (stepResult q.1).htif.done = true

/-- `n` steps of `P` and then one `Q` step, for steps of any result: the run `RV32_Arch_Model` makes to the
program's end when `Q` is a step that ends it (`StepEndAny`). -/
def RunEndAny (P Q : RV32_Arch_Model.Machine → Prop) (n : Nat) (p : RV32_Arch_Model.Machine × Nat) : Prop :=
  RunOf P n p ∧ ∀ q, archRunN n p = some q → Q q.1

/-- **What the theorems to the end use of the last step, whatever its result**: from a machine with
the invariants, `RV32_Arch_Model` and Sail agree on a `Q` step, and HTIF has signalled the end after it. -/
structure StepEndAny (Q : RV32_Arch_Model.Machine → Prop) : Prop where
  ok : ∀ {a}, Q a → Inv a → StepAgree a
  done : ∀ {a}, Q a → Inv a → (stepNext a).htif.done = true

/-- A last step that retires (`StepOK`) and sets `done`. -/
theorem StepEndAny.of_ok (hQ : ∀ {a}, Q a → Inv a → StepOK a) :
    StepEndAny (fun a => Q a ∧ (stepResult a).htif.done = true) where
  ok := fun hq hinv => (hQ hq.1 hinv).agree hinv
  done := fun hq hinv => by rw [stepNext_of (hQ hq.1 hinv) hinv]; exact hq.2

/-- `RunEnd` is `RunEndAny` with the end condition in the last step. -/
theorem RunEnd.toAny {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : RunEnd P Q n p) :
    RunEndAny P (fun a => Q a ∧ (stepResult a).htif.done = true) n p := hc

/-- **To the program's end, for steps of any result** (`StepRunAny`, and a last step with
`StepEndAny`). If `RV32_Arch_Model`'s run from `(a, i)` is `n` steps of `P` and then a `Q` step (which sets HTIF's
`done`), `Rel a s` holds and HTIF has not signalled the end, then: `RV32_Arch_Model`'s `n` steps end in `(a', i')`;
the last step leaves `stepNext a'`, with `done`, related to Sail's state `s'`, frame kept; `RV32_Arch_Model`'s
`n + 1` driver steps end in that machine after the driver's last step (`tick_clock` on every second
step); and Sail's generated loop, given any fuel beyond `n + 1`, ends in `s'` with the loop variables
`(i', k)`. -/
theorem arch_eq_sail_to_end_any (hP : StepRunAny P) (hQ : StepEndAny Q) (n : Nat)
    (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St) (h : Rel a s) (hd : a.htif.done = false) (hc : RunEndAny P Q n (a, i)) :
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧
      archRunN (n + 1) (a, i) =
        some (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a'), 0) else (stepNext a', i' + 1)) ∧
      ∀ r, loop.while_0 (n + 1 + r) (i, k) s = .ok (i', k) s' := by
  obtain ⟨a1, i1, s1, hrun, hsail, h1, hf1, hd1⟩ := arch_eq_sail_on_any hP n a i k s h hd hc.1
  have hq := hc.2 (a1, i1) hrun
  have hok := hQ.ok hq h1.inv
  have hend := hQ.done hq h1.inv
  obtain ⟨s2, hb, h2, hf2⟩ := loopBody_end_any h1 hok hend i1 k
  refine ⟨a1, i1, s2, hrun, h2, hend, hf1.trans hf2, ?_, fun r => ?_⟩
  · rw [archRunN_succ, hrun, Option.bind_some]
    exact arch_driverStep_agree hok i1
  · have hdone := h1.readReg .htif_done _ rfl
    simp only [expect, hd1] at hdone
    rw [show n + 1 + r = n + (r + 1) by omega, loop_while_add, bind_apply, hsail, bindRes_ok, loop_while_succ]
    sail_rw [loop.while_cond_0, hdone, LeanRV32IMC.Functions.not, Bool.not_false, hb,
      loop_while_done h2 hend r]

/-- **To the program's end, for any steps with `StepRun` and a last step with `StepOK`.** If `RV32_Arch_Model`'s
run from `(a, i)` is `n` steps of `P` and then a `Q` step that sets HTIF's `done`, `Rel a s` holds and
HTIF has not signalled the end, then: `RV32_Arch_Model`'s `n` steps end in `(a', i')`; the last `try_step` leaves
`stepResult a'`, with `done`, related to Sail's state `s'`, frame kept; `RV32_Arch_Model`'s `n + 1` driver steps
end in that machine after the driver's last step (`tick_clock` on every second step); and Sail's
generated loop, given any fuel beyond `n + 1`, ends in `s'` with the loop variables `(i', k)`. -/
theorem arch_eq_sail_to_end_run (hP : StepRun P) (hQ : ∀ {a}, Q a → Inv a → StepOK a) (n : Nat)
    (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St) (h : Rel a s) (hd : a.htif.done = false) (hc : RunEnd P Q n (a, i)) :
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧ Rel (stepResult a') s' ∧ (stepResult a').htif.done = true ∧
      Frame s s' ∧
      archRunN (n + 1) (a, i) =
        some (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a'), 0) else (stepResult a', i' + 1)) ∧
      ∀ r, loop.while_0 (n + 1 + r) (i, k) s = .ok (i', k) s' := by
  obtain ⟨a1, i1, s1, hrun1, -, h1, -, -⟩ := arch_eq_sail_on_run hP n a i k s h hd hc.1
  obtain ⟨a', i', s', hrun, h', hend, hf, hrun', hloop⟩ :=
    arch_eq_sail_to_end_any hP.toAny (StepEndAny.of_ok hQ) n a i k s h hd hc.toAny
  rw [hrun1] at hrun
  cases hrun
  rw [stepNext_of (hQ (hc.2 _ hrun1).1 h1.inv) h1.inv] at h' hend hrun'
  exact ⟨a1, i1, s', hrun1, h', hend, hf, hrun', hloop⟩

/-- **Sail's own `loop` returns at the program's end** (steps of any result). From `(a, 0)` with the
run of `arch_eq_sail_to_end_any`, and `n + 1 ≤ 2 ^ 62` (its fuel), Sail's top-level `loop ()` returns
in the state `s'` related to `RV32_Arch_Model`'s machine after the last step. -/
theorem sail_loop_to_end_any (hP : StepRunAny P) (hQ : StepEndAny Q) (n : Nat) (hn : n + 1 ≤ 2 ^ 62)
    (a : RV32_Arch_Model.Machine) (s : St) (h : Rel a s) (hd : a.htif.done = false) (hc : RunEndAny P Q n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧ loop () s = .ok () s' := by
  obtain ⟨a', i', s', hrun, h', hend, hf, -, hloop⟩ := arch_eq_sail_to_end_any hP hQ n a 0 0 s h hd hc
  refine ⟨a', i', s', hrun, h', hend, hf, ?_⟩
  rw [loop_eq, show 2 ^ 62 = n + 1 + (2 ^ 62 - (n + 1)) by omega, bind_apply, hloop, bindRes_ok]
  rfl

/-- **Sail's own `loop` returns at the program's end.** From `(a, 0)` with the run of
`arch_eq_sail_to_end_run`, and `n + 1 ≤ 2 ^ 62` (its fuel), Sail's top-level `loop ()` returns in the
state `s'` related to `RV32_Arch_Model`'s machine after the last `try_step`. -/
theorem sail_loop_to_end_run (hP : StepRun P) (hQ : ∀ {a}, Q a → Inv a → StepOK a) (n : Nat) (hn : n + 1 ≤ 2 ^ 62)
    (a : RV32_Arch_Model.Machine) (s : St) (h : Rel a s) (hd : a.htif.done = false) (hc : RunEnd P Q n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel (stepResult a') s' ∧ (stepResult a').htif.done = true ∧
      Frame s s' ∧ loop () s = .ok () s' := by
  obtain ⟨a', i', s', hrun, h', hend, hf, -, hloop⟩ := arch_eq_sail_to_end_run hP hQ n a 0 0 s h hd hc
  refine ⟨a', i', s', hrun, h', hend, hf, ?_⟩
  rw [loop_eq, show 2 ^ 62 = n + 1 + (2 ^ 62 - (n + 1)) by omega, bind_apply, hloop, bindRes_ok]
  rfl

/-! ## The engines and the program image -/

/-- **Every engine with the contract runs to the program's end with Sail** (steps of any result). Let
`E` be an engine with the contract and `m` a state of it with the invariant, whose view `Rel` relates to
Sail's state `s`, HTIF running. If `RV32_Arch_Model`'s run from that view is `n` steps of `P` and a `Q` step that
sets `done`, then there are `RV32_Arch_Model`'s machine `a'` after the last `try_step` (with `done`), the tick count `i'` and Sail's
state `s'` with `Rel a' s'`, frame kept, such that: Sail's generated loop, given any fuel beyond
`n + 1`, ends in `s'`; and `E`, given any fuel beyond `n + 1`, stops because HTIF signalled the end
(`.done`) after `n + 1` steps, its view `a'` after the driver's last step. -/
theorem engine_eq_sail_to_end_any (hP : StepRunAny P) (hQ : StepEndAny Q) {σ : Type}
    (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop} (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m)
    (k : Nat) (s : St) (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false)
    (hc : RunEndAny P Q n (E.view m)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧ Frame s s' ∧
      (∀ r, loop.while_0 (n + 1 + r) ((E.view m).2, k) s = .ok (i', k) s') ∧
      ∀ r, E.view (E.run m (n + 2 + r)).1 = (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run m (n + 2 + r)).2 = (.done, r + 1) := by
  obtain ⟨a1, i1, s1, hrun1, -, h1, -, hd1⟩ := arch_eq_sail_on_any hP n (E.view m).1 (E.view m).2 k s h hd hc.1
  obtain ⟨a2, i2, s', hrun, h', hend, hf, -, hloop⟩ :=
    arch_eq_sail_to_end_any hP hQ n (E.view m).1 (E.view m).2 k s h hd hc
  rw [hrun1] at hrun
  cases hrun
  obtain ⟨q, hq, hadd⟩ := archRunN_agree_add_any hP n (E.view m).1 (E.view m).2 s h hd hc.1
  rw [hrun1] at hq
  cases hq
  have hQa := hc.2 (a1, i1) hrun1
  have hdrv := arch_driverStep_agree (hQ.ok hQa h1.inv) i1
  have hT : (if i1 + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a1), 0) else (stepNext a1, i1 + 1)).1.htif.done =
      true := by
    split <;> simp only [tick_clock_htif, hend]
  refine ⟨stepNext a1, i1, s', h', hend, hf, hloop, fun r => ?_⟩
  -- the engine's run with fuel `n + 2 + r`: the `n` steps, the last one, then the stop at `done`
  have hfin : Fast_Engine.archRunN (n + 2 + r) (E.view m) =
      ((if i1 + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a1), 0) else (stepNext a1, i1 + 1)), .done, r + 1) := by
    rw [show n + 2 + r = n + (r + 1 + 1) by omega, hadd, Fast_Engine.archRunN]
    simp only [hd1, Bool.false_eq_true, ite_false, hdrv]
    generalize (if i1 + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a1), 0) else (stepNext a1, i1 + 1)) = T at hT ⊢
    obtain ⟨T1, T2⟩ := T
    simp only at hT
    rw [Fast_Engine.archRunN]
    simp only [hT, ↓reduceIte]
  have hv := (hE.run m hm (n + 2 + r)).2
  rw [archRef_runN, hfin] at hv
  obtain ⟨hv1, hv2⟩ := Prod.mk.inj hv
  exact ⟨hv1, hv2⟩

/-- **Every engine with the contract runs to the program's end with Sail.** Let `E` be an engine with
the contract and `m` a state of it with the invariant, whose view `Rel` relates to Sail's state `s`,
HTIF running. If `RV32_Arch_Model`'s run from that view is `n` steps of `P` and a `Q` step that sets `done`, then
there are `RV32_Arch_Model`'s machine `a'` after the last `try_step` (with `done`), the tick count `i'` and Sail's
state `s'` with `Rel a' s'`, frame kept, such that: Sail's generated loop, given any fuel beyond
`n + 1`, ends in `s'`; and `E`, given any fuel beyond `n + 1`, stops because HTIF signalled the end
(`.done`) after `n + 1` steps, its view `a'` after the driver's last step. -/
theorem engine_eq_sail_to_end_run (hP : StepRun P) (hQ : ∀ {a}, Q a → Inv a → StepOK a) {σ : Type}
    (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop} (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m)
    (k : Nat) (s : St) (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false)
    (hc : RunEnd P Q n (E.view m)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧ Frame s s' ∧
      (∀ r, loop.while_0 (n + 1 + r) ((E.view m).2, k) s = .ok (i', k) s') ∧
      ∀ r, E.view (E.run m (n + 2 + r)).1 = (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run m (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_any hP.toAny (StepEndAny.of_ok hQ) E hE n m hm k s h hd hc.toAny

/-- **From a program image, every engine with the contract runs to the program's end with Sail**
(steps of any result).
Load the image (entry even, HTIF at `tohost`). If `RV32_Arch_Model`'s run from `archStart img tohost` is `n` steps
of `P` and a `Q` step that sets HTIF's `done`, then there are `RV32_Arch_Model`'s machine `a'` after the last
`try_step` (with `done`), the tick count `i'` and Sail's state `s'` with `Rel a' s'` such that:
- Sail's start sequence followed by its generated loop, from the oracle's start state with the whole
  RAM filled, ends in `s'` for any fuel beyond `n + 1`;
- Sail's own `loop ()` after the start sequence returns in `s'` (when `n + 1 ≤ 2 ^ 62`);
- `E` from the loaded image, given any fuel beyond `n + 1`, stops because HTIF signalled the end, its
  view `a'` after the driver's last step. -/
theorem engine_eq_sail_to_end_from_image_any (hP : StepRunAny P) (hQ : StepEndAny Q) {σ : Type}
    (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop} (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunEndAny P Q n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, E.view (E.run (E.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run (E.load img tohost) (n + 2 + r)).2 = (.done, r + 1) := by
  obtain ⟨s1, hstart, hrel⟩ := oracle_start_rel img tohost heven
  have hv : E.view (E.load img tohost) = archStart img tohost := hE.load img tohost
  have hd : (E.view (E.load img tohost)).1.htif.done = false := by rw [hv]; rfl
  obtain ⟨a', i', s', h', hend, -, hloop, heng⟩ := engine_eq_sail_to_end_any hP hQ E hE n (E.load img tohost)
    (hl img tohost) 0 s1 (by rw [hv]; exact hrel) hd (by rw [hv]; exact hc)
  have h0 : (E.view (E.load img tohost)).2 = 0 := by rw [hv]; rfl
  rw [h0] at hloop
  refine ⟨a', i', s', h', hend, fun r => ?_, fun hn => ?_, heng⟩
  · rw [bind_apply, hstart, bindRes_ok]
    exact hloop r
  · rw [bind_apply, hstart, bindRes_ok, loop_eq, show 2 ^ 62 = n + 1 + (2 ^ 62 - (n + 1)) by omega, bind_apply,
      hloop, bindRes_ok]
    rfl

/-- **From a program image, every engine with the contract runs to the program's end with Sail.**
Load the image (entry even, HTIF at `tohost`). If `RV32_Arch_Model`'s run from `archStart img tohost` is `n` steps
of `P` and a `Q` step that sets HTIF's `done`, then there are `RV32_Arch_Model`'s machine `a'` after the last
`try_step` (with `done`), the tick count `i'` and Sail's state `s'` with `Rel a' s'` such that:
- Sail's start sequence followed by its generated loop, from the oracle's start state with the whole
  RAM filled, ends in `s'` for any fuel beyond `n + 1`;
- Sail's own `loop ()` after the start sequence returns in `s'` (when `n + 1 ≤ 2 ^ 62`);
- `E` from the loaded image, given any fuel beyond `n + 1`, stops because HTIF signalled the end, its
  view `a'` after the driver's last step. -/
theorem engine_eq_sail_to_end_from_image_run (hP : StepRun P) (hQ : ∀ {a}, Q a → Inv a → StepOK a) {σ : Type}
    (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop} (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunEnd P Q n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, E.view (E.run (E.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run (E.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_from_image_any hP.toAny (StepEndAny.of_ok hQ) E hE hl img tohost heven n hc.toAny

/-- **`lift_run engine:<name>` from a program image runs to the program's end with Sail**, steps of
any result (`engine_eq_sail_to_end_from_image_any` for the engine the selector returns; the loader's assumption is
discharged, `selectEngine_loaded`). -/
theorem lift_eq_sail_to_end_from_image_any (hP : StepRunAny P) (hQ : StepEndAny Q) {name : String}
    {b : AnyEngine RefState} (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunEndAny P Q n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) := by
  obtain ⟨Inv, hs, hl⟩ := selectEngine_loaded hsel
  exact engine_eq_sail_to_end_from_image_any hP hQ b.engine hs hl img tohost heven n hc

/-- **`lift_run engine:<name>` from a program image runs to the program's end with Sail**
(`engine_eq_sail_to_end_from_image_run` for the engine the selector returns; the loader's assumption is
discharged, `selectEngine_loaded`). -/
theorem lift_eq_sail_to_end_from_image_run (hP : StepRun P) (hQ : ∀ {a}, Q a → Inv a → StepOK a) {name : String}
    {b : AnyEngine RefState} (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunEnd P Q n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  lift_eq_sail_to_end_from_image_any hP.toAny (StepEndAny.of_ok hQ) hsel img tohost heven n hc.toAny

/-- **`lift_run`'s verdict is Sail's** (steps of any result). Under the assumptions of
`lift_eq_sail_to_end_from_image_any`,
Sail's start sequence and its own `loop ()` (when `n + 1 ≤ 2 ^ 62`) end in a state `s'` where
`htif_done` holds, and for any fuel beyond `n + 1` the selected engine stops because HTIF signalled the
end (`.done`, what `lift_run` reports as PASS or FAIL), with Sail's exit code (`htif_exit_code`) and
Sail's `minstret` (the two numbers `lift_run` prints from the view). -/
theorem lift_exit_eq_sail_to_end_any (hP : StepRunAny P) (hQ : StepEndAny Q) {name : String}
    {b : AnyEngine RefState} (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunEndAny P Q n (archStart img tohost)) :
    ∃ s', (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      s'.regs.get? Register.htif_done = some true ∧
      ∀ r, (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) ∧
        s'.regs.get? Register.htif_exit_code =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.htif.exit_code ∧
        s'.regs.get? Register.minstret =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.csr.minstret := by
  obtain ⟨a', i', s', h', hend, -, hloop, heng⟩ := lift_eq_sail_to_end_from_image_any hP hQ hsel img tohost heven n hc
  refine ⟨s', hloop, ?_, fun r => ⟨(heng r).2, ?_, ?_⟩⟩
  · have := h'.o .htif_done a'.htif.done rfl
    rwa [hend] at this
  · rw [(heng r).1]
    have := h'.o .htif_exit_code a'.htif.exit_code rfl
    split <;> simpa [tick_clock_htif] using this
  · rw [(heng r).1]
    have := h'.o .minstret a'.csr.minstret rfl
    split <;> simpa [tick_clock_minstret] using this

/-- **`lift_run`'s verdict is Sail's.** Under the assumptions of `lift_eq_sail_to_end_from_image_run`,
Sail's start sequence and its own `loop ()` (when `n + 1 ≤ 2 ^ 62`) end in a state `s'` where
`htif_done` holds, and for any fuel beyond `n + 1` the selected engine stops because HTIF signalled the
end (`.done`, what `lift_run` reports as PASS or FAIL), with Sail's exit code (`htif_exit_code`) and
Sail's `minstret` (the two numbers `lift_run` prints from the view). -/
theorem lift_exit_eq_sail_to_end_run (hP : StepRun P) (hQ : ∀ {a}, Q a → Inv a → StepOK a) {name : String}
    {b : AnyEngine RefState} (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : RunEnd P Q n (archStart img tohost)) :
    ∃ s', (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      s'.regs.get? Register.htif_done = some true ∧
      ∀ r, (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) ∧
        s'.regs.get? Register.htif_exit_code =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.htif.exit_code ∧
        s'.regs.get? Register.minstret =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.csr.minstret :=
  lift_exit_eq_sail_to_end_any hP.toAny (StepEndAny.of_ok hQ) hsel img tohost heven n hc.toAny

end LIFTRV32Sail.Sail_Bridge
