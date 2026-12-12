/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT, RISC-V route 1: the pico profile is `Arch_Model` on the pico platform (milestone M3b, R1-L6)

`Pico_Profile.lean` writes PicoRV32's RV32I by hand (`Pico.ref`, its record `txs`, `trace`).
`Arch_Model` is route 1's model of Sail's RISC-V, proved equal to Sail's model by the bridge.
This module proves that the hand-written profile is `Arch_Model` on the pico platform, seen
through `view` (`Pico_Arch.lean`), step by step:

- `archInv_start` (`Pico_Arch_Proof/Base.lean`): `Arch_Model`'s start on the pico platform has the
  invariant `ArchInv` (pico platform, `misa` RV32I, Machine mode, `mie` 0, the pc 4-aligned, no HTIF,
  `mstatus.MPRV` 0).
- `step_eq`: from a machine with `ArchInv` whose step is in the pico class (`stepOK`), the record of
  the profile's step from the view is `Arch_Model`'s record (`archTxs`); the profile halts exactly
  when `Arch_Model`'s step traps; and when it does not trap, the profile's next state is the view of
  `Arch_Model`'s next machine (after its driver step, the clock tick included), which has `ArchInv`.
- `next_start`: the profile's reset step from the image is the reset fetch, into the view of
  `archStart`.
- `trace_eq`: on a run in the pico class (`PicoRun`), the profile's record of `n + 1` steps is the
  reset fetch followed by `Arch_Model`'s record of `n` driver steps (`archRecord`). A run whose last
  step traps is included: the profile halts there, and its record has exactly those entries.

What it assumes: nothing beyond its definitions. The class (`stepOK`, `PicoRun`) is a predicate on
`Arch_Model`'s run alone; it leaves out the CSR instructions, MRET, WFI, FENCE.I, one reserved fence
form, and a store to the word at pc + 4 (`Pico_Arch.lean`).

The proof (`Pico_Arch_Proof/`): `Base.lean` (the invariant, `Arch_Model`'s fetch and driver step on
the pico platform), `Bits.lean` (immediates, targets, load lanes, store strobes, word by word),
`Step.lean` (one lemma per instruction kind), `Decode.lean` (the two decoders, opcode by opcode).
-/
import LIFTRVSail.Pico_Arch_Proof.Decode

namespace LIFTRVSail.Pico

open LIFT LIFTRV Arch_Model ArchProof

/-- **The step.** From a machine `a` with `ArchInv` whose step is in the pico class:
- the profile's record of its step from the view of `a` is `Arch_Model`'s record of its step from `a`;
- the profile halts exactly when `Arch_Model`'s step traps;
- when it does not trap, every driver step of `Arch_Model` from `a` ends in a machine whose view is
  the profile's next state, and which has `ArchInv`. -/
theorem step_eq (a : Machine) (hI : ArchInv a) (hok : stepOK a = true) :
    txs (view a) = archTxs a ∧ ((next (view a)).1.status = .halt ↔ archTraps a = true) ∧
    (archTraps a = false → ∀ i a' i', driverStep a i = some (a', i') →
      (next (view a)).1 = view a' ∧ ArchInv a') :=
  step_goal a hI hok

/-- **The start.** The profile's reset step from an image fetches the word at the reset pc 0 and
ends in the view of `Arch_Model`'s start. -/
theorem next_start (img : HDLProof.Run.Image) :
    next (ref.start img none) = (view (archStart img), [resetTx img]) := by
  have hx : (Vector.replicate 31 0 : Regs) = xv (archStart img).x := by
    apply Vector.ext; intro i hi
    simp only [Vector.getElem_replicate, xv, Vector.getElem_ofFn]; rfl
  have hv : view (archStart img) = ⟨.run, 0#32, tw (rd32 (imageByte img) 0#32), xv (archStart img).x, imageByte img⟩ :=
    rfl
  show next (start img none) = _
  simp only [next, start, issue, applyReq, fetch, ↓reduceIte, resetTx, fetchTx]
  rw [hv, ← hx]
  rfl

/-- The record of `n + 1` steps: none if the run has ended, else the first step's record and the
record of `n` steps from the next state. -/
theorem trace_cons {α Ref : Type} (R : IsaRef Ref) (A : Ref → List α) :
    ∀ (n : Nat) (r : Ref), R.trace A r (n + 1) =
      if R.done r then [] else match R.step r with
        | some r' => A r ++ R.trace A r' n
        | none => []
  | 0, r => by
    simp only [IsaRef.trace, IsaRef.runN, runByStep, List.nil_append]
    by_cases hd : R.done r = true
    · simp [hd]
    · simp only [hd, Bool.false_eq_true, ↓reduceIte]
      cases R.step r <;> simp
  | n + 1, r => by
    rw [IsaRef.trace, trace_cons R A n r]
    by_cases hd : R.done r = true
    · simp [IsaRef.runN, runByStep, hd]
    · simp only [hd, Bool.false_eq_true, ↓reduceIte]
      cases hs : R.step r with
      | none => simp [IsaRef.runN, runByStep, hd, hs]
      | some r' =>
        have e1 : R.runN (n + 1 + 1) r = R.runN (n + 1) r' := by simp [IsaRef.runN, runByStep, hd, hs]
        have e2 : R.runN (n + 1) r = R.runN n r' := by simp [IsaRef.runN, runByStep, hd, hs]
        simp only [e1, e2, IsaRef.trace, List.append_assoc]

/-- The profile's record of `n` steps from the view of a machine with `ArchInv`, on a run in the pico
class, is `Arch_Model`'s record of `n` driver steps. -/
theorem trace_view : ∀ (n : Nat) (a : Machine) (i : Nat), PicoRun n (a, i) → ArchInv a →
    ref.trace txs (view a) n = archRecord n (a, i)
  | 0, _, _, _, _ => rfl
  | n + 1, a, i, ⟨hok, hnt, hrest⟩, hI => by
    rw [trace_cons]
    rw [show ref.done (view a) = false from rfl, show ref.step (view a) = some (next (view a)).1 from rfl]
    simp only [Bool.false_eq_true, ↓reduceIte]
    obtain ⟨htx, -, hpost⟩ := step_eq a hI hok
    rw [htx, archRecord]
    obtain ⟨⟨a', i'⟩, hds⟩ := Option.isSome_iff_exists.mp (Fast_Arch_Proof.driverStep_isSome a i)
    rw [hds]
    cases n with
    | zero => rfl
    | succ n =>
      obtain ⟨hv, hI'⟩ := hpost (hnt (by omega)) i a' i' hds
      simp only []
      rw [hv, trace_view (n + 1) a' i' (hrest _ hds) hI']

/-- **The run.** On a run of `Arch_Model` from the image's start in the pico class, the profile's
record of `n + 1` steps is the reset fetch followed by `Arch_Model`'s record of `n` driver steps. -/
theorem trace_eq (img : HDLProof.Run.Image) (n : Nat) (h : PicoRun n (archStart img, 0)) :
    trace img (n + 1) = resetTx img :: archRecord n (archStart img, 0) := by
  unfold trace
  rw [trace_cons]
  rw [show ref.done (ref.start img none) = false from rfl,
    show ref.step (ref.start img none) = some (next (ref.start img none)).1 from rfl]
  simp only [Bool.false_eq_true, ↓reduceIte]
  rw [show txs (ref.start img none) = [resetTx img] by unfold txs; rw [next_start], next_start]
  rw [trace_view n (archStart img) 0 h (archInv_start img)]
  rfl

end LIFTRVSail.Pico
