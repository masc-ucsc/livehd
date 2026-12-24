/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the run theorem, `arch_eq_sail_on ClassI`

`arch_eq_sail_on_classI`: if each of `RV32_Arch_Model`'s first `n` driver steps is a ClassI step
(`ClassIRun`, a predicate on `RV32_Arch_Model`'s run alone), then `n` iterations of Sail's loop
(`loop.while_0 n`, Sail's own generated definition, `Loop.lean`) and `n` driver steps of `RV32_Arch_Model`
(`archRunN`: `RV32_Arch_Model.driverStep`, which ticks the clock every two steps as Sail's loop does) end in
states related by `Rel`. `sail_loop_on_classI` says the same of Sail's `loop` itself: its run
starts with those `n` iterations.

The theorem needs HTIF not to have signalled the end (`a.htif.done = false`): Sail's loop stops
there. A ClassI step never writes HTIF (`stepResult_htif`), so it stays so.

The run uses a step only through two facts: it is `StepOK` (the step lemma, `try_step_of`) and it
leaves HTIF alone. So the run theorems are proved once for any predicate `P` on `RV32_Arch_Model`'s machines
with these facts (`StepSound P`), on the run `RunOf P` (each driver step is a `P` step):
`arch_eq_sail_on_of`, `sail_loop_on_of`. The ClassI theorems are their instances for `StepI`
(`stepI_sound`; `ClassIRun` is `RunOf StepI`, `ClassIRun.runOf`); the widened class with M is another
(`ClassIM.lean`).

A step that writes HTIF (a store to `tohost`, milestone M4's device steps) does not leave HTIF alone, but
the run needs less: that HTIF has not signalled the end after the step (`StepRun P`). The run theorems
are proved once for that (`loopBody_run`, `arch_eq_sail_on_run`, `sail_loop_on_run`), and the
`StepSound` forms above are their instances (`StepSound.run`), statements unchanged. The class with
device accesses (`ClassIMD.lean`) is a `StepRun` instance.

A step whose instruction traps (milestone M4: traps) does not retire, so its result is not
`stepResult`. The run needs of a step only that `RV32_Arch_Model` and Sail agree on it (`StepAgree`, with the
machine after the step `stepNext`, `Step.lean`), and that HTIF still runs after it (`StepRunAny P`).
The run theorems are proved once for that (`loopBody_any`, `arch_eq_sail_on_any`, `sail_loop_on_any`);
the `StepRun` forms are their instances (`StepRun.toAny`), statements unchanged. The class with traps
(`ClassIMT.lean`) is a `StepRunAny` instance.
-/
import LIFTRV32Sail.Sail_Bridge.Step
import LIFTRV32Sail.Sail_Bridge.Loop

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

set_option maxHeartbeats 4000000

/-- A ClassI instruction leaves the HTIF state alone (its store, if any, is to RAM). -/
theorem exec_htif (i : RV32_Arch_Model.Instr) (hi : classI i = true) (hs : MemSide a i) :
    (RV32_Arch_Model.execute a i).2.htif = a.htif := by
  cases i with
  | UTYPE imm rd op => cases op <;> simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_UTYPE, RV32_Arch_Model.wX_bits]
  | JAL imm rd =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JAL, arch_jump_to]
    cases hc : (RV32_Arch_Model.access (a.pc + imm.signExtend 32) 1 == 1#1 && !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) <;>
      simp [hc, RV32_Arch_Model.wX_bits, RV32_Arch_Model.set_next_pc]
  | JALR imm rs1 rd =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JALR, arch_jump_to]
    cases hc : (RV32_Arch_Model.access (RV32_Arch_Model.updateSubrange (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) 0 0 0#1) 1 == 1#1 &&
      !RV32_Arch_Model.currentlyEnabled a .Ext_Zca) <;> simp [hc, RV32_Arch_Model.wX_bits, RV32_Arch_Model.set_next_pc]
  | BTYPE imm rs2 rs1 op =>
    cases op <;> simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_BTYPE, arch_jump_to] <;> split <;> (try split) <;>
      simp_all [RV32_Arch_Model.set_next_pc]
  | ITYPE imm rs1 rd op => cases op <;> simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_ITYPE, RV32_Arch_Model.wX_bits]
  | SHIFTIOP sh rs1 rd op => cases op <;> simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_SHIFTIOP, RV32_Arch_Model.wX_bits]
  | RTYPE rs2 rs1 rd op => cases op <;> simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_RTYPE, RV32_Arch_Model.wX_bits]
  | LOAD imm rs1 rd u w =>
    simp only [MemSide] at hs
    have := arch_vmem_read (a := a) rs1 (imm.signExtend 32) _ rfl w hs.aligned hs.mmio_r hs.phys
    simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD, this, RV32_Arch_Model.wX_bits]
  | STORE imm rs2 rs1 w =>
    simp only [MemSide] at hs
    have := fun d => arch_vmem_write (a := a) rs1 (imm.signExtend 32) _ rfl w d hs.aligned hs.mmio_w hs.phys
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE, this]
  | FENCE pred succ => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_FENCE]
  | _ => simp [classI] at hi

/-- `MemSide` holds on the machine the instruction executes on (the same registers and HTIF). -/
theorem MemSide.preExec {i : RV32_Arch_Model.Instr} (hm : MemSide a i) : MemSide (preExec a) i := by
  revert hm; unfold MemSide; cases i <;> simp only [] <;> intro hm <;> first | trivial | exact hm.congr rfl

/-- The step's result leaves HTIF alone when its `execute` does. -/
theorem stepResult_htif_of (hx : (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.htif = a.htif) :
    (stepResult a).htif = a.htif := by
  unfold stepResult; dsimp only; split <;> simpa [RV32_Arch_Model.tick_pc, RV32_Arch_Model.Machine.setCsr] using hx

theorem stepResult_htif (hs : StepI a) : (stepResult a).htif = a.htif :=
  stepResult_htif_of (exec_htif (a := preExec a) (instrAt a) hs.classI hs.mem.preExec)

theorem tick_clock_htif : (RV32_Arch_Model.tick_clock a).htif = a.htif := by
  unfold RV32_Arch_Model.tick_clock RV32_Arch_Model.clint_dispatch; split <;> rfl

/-- **What the run theorems use of the steps they take**, for a predicate `P` on `RV32_Arch_Model`'s machines:
from a machine with the invariants, a `P` step is `StepOK` (Sail and `RV32_Arch_Model` take it alike,
`try_step_of`), and it leaves HTIF alone. -/
structure StepSound (P : RV32_Arch_Model.Machine → Prop) : Prop where
  ok : ∀ {a}, P a → Inv a → StepOK a
  htif : ∀ {a}, P a → (stepResult a).htif = a.htif

/-- ClassI steps have it. -/
theorem stepI_sound : StepSound StepI where
  ok := fun hs hinv => hs.toStepOK hinv
  htif := stepResult_htif

variable {P : RV32_Arch_Model.Machine → Prop}

/-- **What the run theorems use of the steps they take, when a step may write HTIF** (milestone M4):
from a machine with the invariants, a `P` step is `StepOK`, and HTIF has not signalled the end after
it when it had not before (the step may write `tohost` or the CLINT, but not end the program).
`StepSound` (HTIF left alone) gives it (`StepSound.run`). -/
structure StepRun (P : RV32_Arch_Model.Machine → Prop) : Prop where
  ok : ∀ {a}, P a → Inv a → StepOK a
  done : ∀ {a}, P a → a.htif.done = false → (stepResult a).htif.done = false

/-- Steps that leave HTIF alone keep it running. -/
theorem StepSound.run (hP : StepSound P) : StepRun P where
  ok := hP.ok
  done := fun hs hd => by rw [hP.htif hs]; exact hd

/-- **What the run theorems use of the steps they take, whatever a step's result** (milestone M4:
traps): from a machine with the invariants, `RV32_Arch_Model` and Sail agree on a `P` step (`StepAgree`: it may
retire or trap), and HTIF has not signalled the end after it when it had not before. `StepRun` gives it
(`StepRun.toAny`). -/
structure StepRunAny (P : RV32_Arch_Model.Machine → Prop) : Prop where
  ok : ∀ {a}, P a → Inv a → StepAgree a
  done : ∀ {a}, P a → Inv a → a.htif.done = false → (stepNext a).htif.done = false

/-- Steps that retire and keep HTIF running (`StepRun`) are steps of any result that keep it running. -/
theorem StepRun.toAny (hP : StepRun P) : StepRunAny P where
  ok := fun hs hinv => (hP.ok hs hinv).agree hinv
  done := fun hs hinv hd => by rw [stepNext_of (hP.ok hs hinv) hinv]; exact hP.done hs hd

/-- The driver's step on a step `RV32_Arch_Model` and Sail agree on: `try_step`, then `tick_clock` every 2 steps. -/
theorem arch_driverStep_agree (hs : StepAgree a) (i : Nat) :
    RV32_Arch_Model.driverStep a i = some (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)) := by
  simp only [RV32_Arch_Model.driverStep, hs.arch, RV32_Arch_Model.plat_insns_per_tick]
  by_cases hi : i = 1 <;> simp_all

/-- One iteration of Sail's loop (`loop.while_body_0`) on a `P` step (`StepRunAny`). -/
theorem loopBody_any (hP : StepRunAny P) (h : Rel a s) (hs : P a) (hd : a.htif.done = false) (i k : Nat) :
    ∃ s', loop.while_body_0 (i, k) s =
        EStateM.Result.ok ((if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)).2, k) s' ∧
      Rel (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)).1 s' ∧ Frame s s' := by
  obtain ⟨s1, hstep, h1, hf1⟩ := (hP.ok hs h.inv).sail s h k
  have hd1 : (stepNext a).htif.done = false := hP.done hs h.inv hd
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

/-- The driver's step on a `P` step (`StepRun`): `try_step`, then `tick_clock` every 2 steps. -/
theorem arch_driverStep_run (hP : StepRun P) (hs : P a) (hinv : Inv a) (i : Nat) :
    RV32_Arch_Model.driverStep a i = some (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)) := by
  rw [← stepNext_of (hP.ok hs hinv) hinv]
  exact arch_driverStep_agree ((hP.ok hs hinv).agree hinv) i

/-- The driver's step on a `P` step: `try_step`, then `tick_clock` every 2 steps. -/
theorem arch_driverStep_of (hP : StepSound P) (hs : P a) (hinv : Inv a) (i : Nat) :
    RV32_Arch_Model.driverStep a i = some (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)) :=
  arch_driverStep_run hP.run hs hinv i

/-- The driver's step on a ClassI step: `try_step`, then `tick_clock` every 2 steps. -/
theorem arch_driverStep (hs : StepI a) (hinv : Inv a) (i : Nat) :
    RV32_Arch_Model.driverStep a i = some (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)) :=
  arch_driverStep_of stepI_sound hs hinv i

/-- One iteration of Sail's loop (`loop.while_body_0`) on a `P` step (`StepRun`). -/
theorem loopBody_run (hP : StepRun P) (h : Rel a s) (hs : P a) (hd : a.htif.done = false) (i k : Nat) :
    ∃ s', loop.while_body_0 (i, k) s =
        EStateM.Result.ok ((if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).2, k) s' ∧
      Rel (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1 s' ∧ Frame s s' := by
  rw [← stepNext_of (hP.ok hs h.inv) h.inv]
  exact loopBody_any hP.toAny h hs hd i k

/-- One iteration of Sail's loop (`loop.while_body_0`) on a `P` step. -/
theorem loopBody_of (hP : StepSound P) (h : Rel a s) (hs : P a) (hd : a.htif.done = false) (i k : Nat) :
    ∃ s', loop.while_body_0 (i, k) s =
        EStateM.Result.ok ((if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).2, k) s' ∧
      Rel (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1 s' ∧ Frame s s' :=
  loopBody_run hP.run h hs hd i k

/-- One iteration of Sail's loop (`loop.while_body_0`) on a ClassI step. -/
theorem loopBody_eq (h : Rel a s) (hs : StepI a) (hd : a.htif.done = false) (i k : Nat) :
    ∃ s', loop.while_body_0 (i, k) s =
        EStateM.Result.ok ((if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).2, k) s' ∧
      Rel (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1 s' ∧ Frame s s' :=
  loopBody_of stepI_sound h hs hd i k

/-- `n` iterations of `RV32_Arch_Model`'s driver loop (`RV32_Arch_Model.driverStep`: `try_step`, then `tick_clock` every
2 steps) from the machine and step count `p`; `none` if a step is not supported. -/
def archRunN : Nat → RV32_Arch_Model.Machine × Nat → Option (RV32_Arch_Model.Machine × Nat)
  | 0, p => some p
  | n + 1, (m, i) => (RV32_Arch_Model.driverStep m i).bind (archRunN n)

/-- ClassI on `RV32_Arch_Model`'s run: each of its first `n` driver steps from `p` is a ClassI step. A
predicate on `RV32_Arch_Model` alone. -/
def ClassIRun : Nat → RV32_Arch_Model.Machine × Nat → Prop
  | 0, _ => True
  | n + 1, (m, i) => StepI m ∧ ∀ p, RV32_Arch_Model.driverStep m i = some p → ClassIRun n p

/-- `P` on `RV32_Arch_Model`'s run: each of its first `n` driver steps from `p` is a `P` step (`ClassIRun`
with `P` for `StepI`). A predicate on `RV32_Arch_Model` alone. -/
def RunOf (P : RV32_Arch_Model.Machine → Prop) : Nat → RV32_Arch_Model.Machine × Nat → Prop
  | 0, _ => True
  | n + 1, (m, i) => P m ∧ ∀ p, RV32_Arch_Model.driverStep m i = some p → RunOf P n p

/-- A ClassI run is `RunOf StepI`. -/
theorem ClassIRun.runOf : ∀ {n : Nat} {p : RV32_Arch_Model.Machine × Nat}, ClassIRun n p → RunOf StepI n p
  | 0, _, _ => trivial
  | _ + 1, (_, _), ⟨hs, hr⟩ => ⟨hs, fun q hq => ClassIRun.runOf (hr q hq)⟩

/-- A run of `P` steps is a run of `Q` steps when every `P` step is a `Q` step. -/
theorem RunOf.mono {Q : RV32_Arch_Model.Machine → Prop} (hPQ : ∀ {a}, P a → Q a) :
    ∀ {n : Nat} {p : RV32_Arch_Model.Machine × Nat}, RunOf P n p → RunOf Q n p
  | 0, _, _ => trivial
  | _ + 1, (_, _), ⟨hs, hr⟩ => ⟨hPQ hs, fun q hq => RunOf.mono hPQ (hr q hq)⟩

/-- **`arch_eq_sail_on`, for any steps with `StepRunAny`** (`RV32_Arch_Model` and Sail agree on each step, which
may retire or trap; HTIF still running after it). If each of `RV32_Arch_Model`'s first `n` driver steps from
`(a, i)` is a `P` step, `Rel a s` holds and HTIF has not signalled the end, then `n` iterations of
Sail's loop from `s` (`loop.while_0 n`, the loop variables `(i, k)`) and `n` driver steps of `RV32_Arch_Model`
end in related states, with the same tick count, Sail's step number unchanged, the frame kept, and
HTIF still running. -/
theorem arch_eq_sail_on_any (hP : StepRunAny P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false
  | 0, a, i, k, s, h, hd, _ => ⟨a, i, s, rfl, rfl, h, Frame.refl s, hd⟩
  | n + 1, a, i, k, s, h, hd, ⟨hs, hrest⟩ => by
    obtain ⟨s1, hb, h1, hf1⟩ := loopBody_any hP h hs hd i k
    have hdrv := arch_driverStep_agree (hP.ok hs h.inv) i
    have hd1 : (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)).1.htif.done =
        false := by
      split <;> simp only [tick_clock_htif, hP.done hs h.inv hd]
    generalize (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a), 0) else (stepNext a, i + 1)) = p
      at hb h1 hdrv hd1
    obtain ⟨a', i', s', hrun, hsail, h', hf', hd'⟩ :=
      arch_eq_sail_on_any hP n p.1 p.2 k s1 h1 hd1 (hrest _ hdrv)
    refine ⟨a', i', s', ?_, ?_, h', hf1.trans hf', hd'⟩
    · simp only [archRunN, hdrv, Option.bind_some]; exact hrun
    · have hdone := h.readReg .htif_done _ rfl
      simp only [expect, hd] at hdone
      rw [loop_while_succ]
      sail_simp [loop.while_cond_0, hdone, hb, hsail]

/-- **`arch_eq_sail_on`, for any steps with `StepRun`** (each step `StepOK`, HTIF still running after
it). If each of `RV32_Arch_Model`'s first `n` driver steps from `(a, i)` is a `P` step, `Rel a s` holds and HTIF
has not signalled the end, then `n` iterations of Sail's loop from `s` (`loop.while_0 n`, the loop
variables `(i, k)`) and `n` driver steps of `RV32_Arch_Model` end in related states, with the same tick count,
Sail's step number unchanged, the frame kept, and HTIF still running. -/
theorem arch_eq_sail_on_run (hP : StepRun P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_any hP.toAny

/-- **`arch_eq_sail_on`, for any steps with `StepSound`.** If each of `RV32_Arch_Model`'s first `n` driver
steps from `(a, i)` is a `P` step, `Rel a s` holds and HTIF has not signalled the end, then `n`
iterations of Sail's loop from `s` (`loop.while_0 n`, the loop variables `(i, k)`) and `n` driver
steps of `RV32_Arch_Model` end in related states, with the same tick count, Sail's step number unchanged, the
frame kept, and HTIF still running. -/
theorem arch_eq_sail_on_of (hP : StepSound P) : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → RunOf P n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_run hP.run

/-- **`arch_eq_sail_on ClassI`.** If each of `RV32_Arch_Model`'s first `n` driver steps from `(a, i)` is a
ClassI step, `Rel a s` holds and HTIF has not signalled the end, then `n` iterations of Sail's
loop from `s` (`loop.while_0 n`, the loop variables `(i, k)`) and `n` driver steps of `RV32_Arch_Model` end in
related states, with the same tick count, Sail's step number unchanged, the frame kept, and HTIF
still running. -/
theorem arch_eq_sail_on_classI : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  fun n a i k s h hd hc => arch_eq_sail_on_of stepI_sound n a i k s h hd hc.runOf

/-- **Sail's `loop` on `P` steps (`StepRunAny`: each may retire or trap).** Sail's own top-level
`loop`, run from a state `s` related to `a` with HTIF running, starts with `n ≤ 2 ^ 62` iterations
that follow `n` driver steps of `RV32_Arch_Model` from `(a, 0)`, each a `P` step: it is then in a state `s'`
related to `RV32_Arch_Model`'s, with the frame kept, and continues with the rest of its fuel from the loop
variables `(i', 0)`. -/
theorem sail_loop_on_any (hP : StepRunAny P) (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : RunOf P n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' := by
  obtain ⟨a', i', s', hrun, hsail, h', hf, _⟩ := arch_eq_sail_on_any hP n a 0 0 s h hd hc
  refine ⟨a', i', s', hrun, h', hf, ?_⟩
  rw [loop_prefix n hn]
  show EStateM.bind (loop.while_0 n (0, 0)) _ s = _
  simp only [EStateM.bind, hsail]

/-- **Sail's `loop` on `P` steps (`StepRun`).** Sail's own top-level `loop`, run from a state `s`
related to `a` with HTIF running, starts with `n ≤ 2 ^ 62` iterations that follow `n` driver steps of
`RV32_Arch_Model` from `(a, 0)`, each a `P` step: it is then in a state `s'` related to `RV32_Arch_Model`'s, with the frame
kept, and continues with the rest of its fuel from the loop variables `(i', 0)`. -/
theorem sail_loop_on_run (hP : StepRun P) (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : RunOf P n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_any hP.toAny n hn a s h hd hc

/-- **Sail's `loop` on `P` steps.** Sail's own top-level `loop`, run from a state `s` related to `a`
with HTIF running, starts with `n ≤ 2 ^ 62` iterations that follow `n` driver steps of `RV32_Arch_Model` from
`(a, 0)`, each a `P` step: it is then in a state `s'` related to `RV32_Arch_Model`'s, with the frame kept, and
continues with the rest of its fuel from the loop variables `(i', 0)`. -/
theorem sail_loop_on_of (hP : StepSound P) (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : RunOf P n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_run hP.run n hn a s h hd hc

/-- **Sail's `loop` on ClassI.** Sail's own top-level `loop`, run from a state `s` related to `a`
with HTIF running, starts with `n ≤ 2 ^ 62` iterations that follow `n` ClassI driver steps of
`RV32_Arch_Model` from `(a, 0)`: it is then in a state `s'` related to `RV32_Arch_Model`'s, with the frame kept, and
continues with the rest of its fuel from the loop variables `(i', 0)`. -/
theorem sail_loop_on_classI (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassIRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_of stepI_sound n hn a s h hd hc.runOf

end LIFTRV32Sail.Sail_Bridge
