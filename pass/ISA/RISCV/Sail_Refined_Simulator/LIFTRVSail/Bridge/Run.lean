/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the run theorem, `arch_eq_sail_on ClassI`

`arch_eq_sail_on_classI`: if each of `Arch`'s first `n` driver steps is a ClassI step
(`ClassIRun`, a predicate on `Arch`'s run alone), then `n` iterations of Sail's loop
(`loop.while_0 n`, Sail's own generated definition, `Loop.lean`) and `n` driver steps of `Arch`
(`archRunN`: `Arch.driverStep`, which ticks the clock every two steps as Sail's loop does) end in
states related by `Rel`. `sail_loop_on_classI` says the same of Sail's `loop` itself: its run
starts with those `n` iterations.

The theorem needs HTIF not to have signalled the end (`a.htif.done = false`): Sail's loop stops
there. A ClassI step never writes HTIF (`stepResult_htif`), so it stays so.
-/
import LIFTRVSail.Bridge.Step
import LIFTRVSail.Bridge.Loop

set_option linter.unusedSimpArgs false

namespace LIFTRVSail.Bridge

open PreSail LeanRV32IMC.Functions

variable {a : Arch.Machine} {s : St}

set_option maxHeartbeats 4000000

/-- A ClassI instruction leaves the HTIF state alone (its store, if any, is to RAM). -/
theorem exec_htif (i : Arch.Instr) (hi : classI i = true) (hs : MemSide a i) :
    (Arch.execute a i).2.htif = a.htif := by
  cases i with
  | UTYPE imm rd op => cases op <;> simp [Arch.execute, Arch.execute_UTYPE, Arch.wX_bits]
  | JAL imm rd =>
    simp only [Arch.execute, Arch.execute_JAL, arch_jump_to]
    cases hc : (Arch.access (a.pc + imm.signExtend 32) 1 == 1#1 && !Arch.currentlyEnabled a .Ext_Zca) <;>
      simp [hc, Arch.wX_bits, Arch.set_next_pc]
  | JALR imm rs1 rd =>
    simp only [Arch.execute, Arch.execute_JALR, arch_jump_to]
    cases hc : (Arch.access (Arch.updateSubrange (Arch.rX_bits a rs1 + imm.signExtend 32) 0 0 0#1) 1 == 1#1 &&
      !Arch.currentlyEnabled a .Ext_Zca) <;> simp [hc, Arch.wX_bits, Arch.set_next_pc]
  | BTYPE imm rs2 rs1 op =>
    cases op <;> simp only [Arch.execute, Arch.execute_BTYPE, arch_jump_to] <;> split <;> (try split) <;>
      simp_all [Arch.set_next_pc]
  | ITYPE imm rs1 rd op => cases op <;> simp [Arch.execute, Arch.execute_ITYPE, Arch.wX_bits]
  | SHIFTIOP sh rs1 rd op => cases op <;> simp [Arch.execute, Arch.execute_SHIFTIOP, Arch.wX_bits]
  | RTYPE rs2 rs1 rd op => cases op <;> simp [Arch.execute, Arch.execute_RTYPE, Arch.wX_bits]
  | LOAD imm rs1 rd u w =>
    simp only [MemSide] at hs
    have := arch_vmem_read (a := a) rs1 (imm.signExtend 32) _ rfl w hs.aligned hs.mmio_r hs.phys
    simp [Arch.execute, Arch.execute_LOAD, this, Arch.wX_bits]
  | STORE imm rs2 rs1 w =>
    simp only [MemSide] at hs
    have := fun d => arch_vmem_write (a := a) rs1 (imm.signExtend 32) _ rfl w d hs.aligned hs.mmio_w hs.phys
    simp only [Arch.execute, Arch.execute_STORE, this]
  | FENCE pred succ => simp [Arch.execute, Arch.execute_FENCE]
  | _ => simp [classI] at hi

theorem stepResult_htif (hs : StepI a) : (stepResult a).htif = a.htif := by
  have := exec_htif (a := preExec a) (instrAt a) hs.classI (by
    have hm := hs.mem
    revert hm; unfold MemSide; cases instrAt a <;> simp only [] <;> intro hm <;> first | trivial | exact hm.congr rfl)
  have hp : (preExec a).htif = a.htif := rfl
  rw [hp] at this
  unfold stepResult; dsimp only; split <;> simpa [Arch.tick_pc, Arch.Machine.setCsr] using this

theorem tick_clock_htif : (Arch.tick_clock a).htif = a.htif := by
  unfold Arch.tick_clock Arch.clint_dispatch; split <;> rfl

/-- The driver's step on a ClassI step: `try_step`, then `tick_clock` every 2 steps. -/
theorem arch_driverStep (hs : StepI a) (hinv : Inv a) (i : Nat) :
    Arch.driverStep a i = some (if i + 1 = 2 then (Arch.tick_clock (stepResult a), 0) else (stepResult a, i + 1)) := by
  simp only [Arch.driverStep, arch_try_step hs hinv, Arch.plat_insns_per_tick]
  by_cases hi : i = 1 <;> simp_all

/-- One iteration of Sail's loop (`loop.while_body_0`) on a ClassI step. -/
theorem loopBody_eq (h : Rel a s) (hs : StepI a) (hd : a.htif.done = false) (i k : Nat) :
    ∃ s', loop.while_body_0 (i, k) s =
        EStateM.Result.ok ((if i + 1 = 2 then (Arch.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).2, k) s' ∧
      Rel (if i + 1 = 2 then (Arch.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1 s' ∧ Frame s s' := by
  obtain ⟨s1, hstep, h1, hf1⟩ := try_step_eq h hs k
  have hd1 : (stepResult a).htif.done = false := by rw [stepResult_htif hs]; exact hd
  by_cases hi : i + 1 = 2
  · have hi' : i = 1 := by omega
    obtain ⟨s2, htick, h2, hf2⟩ := h1.tick_clock
    refine ⟨s2, ?_, by simpa [hi] using h2, hf1.trans hf2⟩
    sail_simp [loop.while_body_0, hstep, h1.readReg .htif_done _ rfl, hd1, LeanRV32IMC.Functions.plat_insns_per_tick,
      hi, hi', htick]
  · have hi' : ¬i = 1 := by omega
    refine ⟨s1, ?_, by simpa [hi] using h1, hf1⟩
    sail_simp [loop.while_body_0, hstep, h1.readReg .htif_done _ rfl, hd1, LeanRV32IMC.Functions.plat_insns_per_tick,
      hi, hi']

/-- `n` iterations of `Arch`'s driver loop (`Arch.driverStep`: `try_step`, then `tick_clock` every
2 steps) from the machine and step count `p`; `none` if a step is not supported. -/
def archRunN : Nat → Arch.Machine × Nat → Option (Arch.Machine × Nat)
  | 0, p => some p
  | n + 1, (m, i) => (Arch.driverStep m i).bind (archRunN n)

/-- ClassI on `Arch`'s run: each of its first `n` driver steps from `p` is a ClassI step. A
predicate on `Arch` alone. -/
def ClassIRun : Nat → Arch.Machine × Nat → Prop
  | 0, _ => True
  | n + 1, (m, i) => StepI m ∧ ∀ p, Arch.driverStep m i = some p → ClassIRun n p

/-- **`arch_eq_sail_on ClassI`.** If each of `Arch`'s first `n` driver steps from `(a, i)` is a
ClassI step, `Rel a s` holds and HTIF has not signalled the end, then `n` iterations of Sail's
loop from `s` (`loop.while_0 n`, the loop variables `(i, k)`) and `n` driver steps of `Arch` end in
related states, with the same tick count, Sail's step number unchanged, the frame kept, and HTIF
still running. -/
theorem arch_eq_sail_on_classI : ∀ (n : Nat) (a : Arch.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false
  | 0, a, i, k, s, h, hd, _ => ⟨a, i, s, rfl, rfl, h, Frame.refl s, hd⟩
  | n + 1, a, i, k, s, h, hd, ⟨hs, hrest⟩ => by
    obtain ⟨s1, hb, h1, hf1⟩ := loopBody_eq h hs hd i k
    have hdrv := arch_driverStep hs h.inv i
    have hd1 : (if i + 1 = 2 then (Arch.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1.htif.done =
        false := by
      split <;> simp only [tick_clock_htif, stepResult_htif hs, hd]
    generalize (if i + 1 = 2 then (Arch.tick_clock (stepResult a), 0) else (stepResult a, i + 1)) = p
      at hb h1 hdrv hd1
    obtain ⟨a', i', s', hrun, hsail, h', hf', hd'⟩ :=
      arch_eq_sail_on_classI n p.1 p.2 k s1 h1 hd1 (hrest _ hdrv)
    refine ⟨a', i', s', ?_, ?_, h', hf1.trans hf', hd'⟩
    · simp only [archRunN, hdrv, Option.bind_some]; exact hrun
    · have hdone := h.readReg .htif_done _ rfl
      simp only [expect, hd] at hdone
      rw [loop_while_succ]
      sail_simp [loop.while_cond_0, hdone, hb, hsail]

/-- **Sail's `loop` on ClassI.** Sail's own top-level `loop`, run from a state `s` related to `a`
with HTIF running, starts with `n ≤ 2 ^ 62` iterations that follow `n` ClassI driver steps of
`Arch` from `(a, 0)`: it is then in a state `s'` related to `Arch`'s, with the frame kept, and
continues with the rest of its fuel from the loop variables `(i', 0)`. -/
theorem sail_loop_on_classI (n : Nat) (hn : n ≤ 2 ^ 62) (a : Arch.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassIRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' := by
  obtain ⟨a', i', s', hrun, hsail, h', hf, _⟩ := arch_eq_sail_on_classI n a 0 0 s h hd hc
  refine ⟨a', i', s', hrun, h', hf, ?_⟩
  rw [loop_prefix n hn]
  show EStateM.bind (loop.while_0 n (0, 0)) _ s = _
  simp only [EStateM.bind, hsail]

end LIFTRVSail.Bridge
