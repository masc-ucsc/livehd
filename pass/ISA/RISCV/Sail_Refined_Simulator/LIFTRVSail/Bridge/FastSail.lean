/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, milestone M2's theorem: `Fast` equals Sail's model on ClassI

Two results meet here:
- M2.3, `Fast.runN_view`: `n` steps of the simulator `Fast` are `Arch`'s driver loop on the view,
  `Fast.archRunN`;
- M2.4, `arch_eq_sail_on_classI`: on a ClassI run, `n` driver steps of `Arch`, `archRunN`, and `n`
  iterations of Sail's loop end in states related by `Rel`.

The two runs of `Arch` are written differently. `Fast.archRunN` stops early when HTIF reports the
end or a step is not modelled, and says why. `archRunN` iterates the driver step exactly `n` times.
On a ClassI run from a related state with HTIF still running they agree (`archRunN_agree`): every
step is modelled, HTIF never reports the end, and `Fast.archRunN` runs out of fuel after all `n`
steps.

`fast_eq_sail_on_classI` then states the milestone: from a state `Rel` relates to Sail's, if each of
`Arch`'s first `n` driver steps is a ClassI step, `n` steps of `Fast` and `n` iterations of Sail's
loop end in related states. Built by lake (it imports Sail's model); gated in `Audit.lean`.
-/
import LIFTRVSail.Bridge.Run
import LIFTRVSail.Proof.ArchFast

set_option linter.unusedSimpArgs false

namespace LIFTRVSail.Bridge

open PreSail LeanRV32IMC.Functions

/-- On a ClassI run from a state related to Sail's, with HTIF running, `Fast.archRunN` runs all `n`
driver steps (it stops for lack of fuel, with none left) and ends where `archRunN` ends. -/
theorem archRunN_agree : ∀ (n : Nat) (a : Arch.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIRun n (a, i) →
    ∃ p, archRunN n (a, i) = some p ∧ Fast.archRunN n (a, i) = (p, .fuel, 0)
  | 0, a, i, _, _, _, _ => ⟨(a, i), rfl, rfl⟩
  | n + 1, a, i, s, h, hd, ⟨hs, hrest⟩ => by
    obtain ⟨s1, _, h1, _⟩ := loopBody_eq h hs hd i 0
    have hdrv := arch_driverStep hs h.inv i
    have hd1 : (if i + 1 = 2 then (Arch.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1.htif.done =
        false := by
      split <;> simp only [tick_clock_htif, stepResult_htif hs, hd]
    generalize (if i + 1 = 2 then (Arch.tick_clock (stepResult a), 0) else (stepResult a, i + 1)) = p
      at h1 hdrv hd1
    obtain ⟨q, hq, hf⟩ := archRunN_agree n p.1 p.2 s1 h1 hd1 (hrest _ hdrv)
    refine ⟨q, ?_, ?_⟩
    · simp only [archRunN, hdrv, Option.bind_some]; exact hq
    · simp only [Fast.archRunN, hd, hdrv, Bool.false_eq_true, ite_false]; exact hf

/-- **Milestone M2: `Fast` equals Sail's model on ClassI.** Let `m` be a state of the simulator
`Fast` (with its invariant) whose view `Rel` relates to Sail's state `s`, with HTIF still running.
If each of `Arch`'s first `n` driver steps from that view is a ClassI step, then `n` iterations of
Sail's loop from `s` end in a state `s'` related to the view of `n` steps of `Fast`, with the same
tick count, Sail's step number unchanged and the frame kept; and `Fast` ran all `n` steps. -/
theorem fast_eq_sail_on_classI (n : Nat) (m : Fast.M) (hm : Proof.Inv m) (k : Nat) (s : St)
    (h : Rel (Fast.view m).1 s) (hd : (Fast.view m).1.htif.done = false)
    (hc : ClassIRun n (Fast.view m)) :
    ∃ s', sailRunN n ((Fast.view m).2, k) s = EStateM.Result.ok ((Fast.view (Fast.runN n m).1).2, k) s' ∧
      Rel (Fast.view (Fast.runN n m).1).1 s' ∧ Frame s s' ∧ (Fast.runN n m).2 = (.fuel, 0) := by
  obtain ⟨p, hp, hf⟩ := archRunN_agree n (Fast.view m).1 (Fast.view m).2 s h hd hc
  obtain ⟨a', i', s', hrun, hsail, h', hfr, _⟩ :=
    arch_eq_sail_on_classI n (Fast.view m).1 (Fast.view m).2 k s h hd hc
  have hf' : Fast.archRunN n (Fast.view m) = (p, .fuel, 0) := hf
  have hv := Fast.runN_view n m hm
  rw [hf'] at hv
  have hpa : p = (a', i') := Option.some.inj (hp.symm.trans hrun)
  obtain ⟨h1, h2⟩ := Prod.mk.inj hv
  refine ⟨s', ?_, ?_, hfr, h2⟩
  · rw [h1, hpa]; exact hsail
  · rw [h1, hpa]; exact h'

end LIFTRVSail.Bridge
