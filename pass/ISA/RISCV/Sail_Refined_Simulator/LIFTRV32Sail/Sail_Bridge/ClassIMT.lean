/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: steps that trap in the step and run theorems, to the program's end

M4's device slice (`ClassIMD.lean`) proved runs of ClassI, M and device steps, each of which retires.
This module adds the steps whose instruction traps: a misaligned load or store (`MisOK`), a faulting
one (`FaultOK`: a device refuses it, or there is no device and no memory), and a jump to a misaligned
target (bit 1 set while C is off; unreachable from the image's start, where C is on and no instruction
of the class writes `misa`).

- **The step** `StepT`: no pending interrupt, `FetchOK`, a ClassI or M instruction, its load or store
  `MemOK`, `DevOK`, `MisOK` or `FaultOK` (`MemSideT`). It may retire or trap: a ClassI or M instruction's
  `execute` returns `Retire_Success` or a `Memory_Exception` (`exec_result_classIM`). Its execute lemma is
  `exec_classIMT` (`exec_classIMD`, `exec_mis`, `exec_fault`); on a retiring step it is `StepOK`, on a
  trapping one `StepTrap` (`Trap.lean`: Sail's `handle_exception` is `RV32_Arch_Model`'s), and either way `RV32_Arch_Model` and
  Sail agree on it (`StepT.agree`, `StepAgree`). The step lemma `try_step_eq_classIMT`: the machine after
  the step is `stepNext a`, `RV32_Arch_Model.try_step`'s.
- **The run** `ClassIMTRun` (`RunOf StepTR`): each driver step a `StepT` step after which HTIF has not
  signalled the end. The run, engine and end-to-end theorems (`arch_eq_sail_on_classIMT`, ...,
  `lift_eq_sail_from_image_classIMT`) are instances of the generic forms for steps of any result
  (`StepRunAny`, `Run.lean`, `FastSail.lean`, `EndToEnd.lean`).
- **The program's end** `ClassIMTEnd n` (`RunEndAny StepTR StepTE`): `n` such steps, then one that sets
  `done`. From a program image: Sail's own `loop ()` returns, `lift_run`'s engine stops with `.done` after
  the same steps, with Sail's exit code (`lift_eq_sail_to_end_from_image_classIMT`,
  `lift_exit_eq_sail_to_end_classIMT`; the generic forms in `RunEnd.lean`).
- A device-class run from a related state is one of these (`ClassIMDRun.toClassIMTRun`,
  `ClassIMDEnd.toClassIMTEnd`): the new theorems contain the old ones.

Nothing here is proved twice: each theorem below is a few lines on top of the generic ones.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ClassIMD
import LIFTRV32Sail.Sail_Bridge.ISemSailTrap
import LIFTRV32Sail.Sail_Bridge.Trap

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT

section Step

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## A ClassI or M instruction retires or traps -/

/-- `RV32_Arch_Model`'s load fails only with a `Memory_Exception`. -/
theorem arch_vmem_read_err {rs : BitVec 5} {off : BitVec 32} {w : Nat} {acc : RV32_Arch_Model.AccessType}
    {r : RV32_Arch_Model.ExecutionResult} (he : RV32_Arch_Model.vmem_read a rs off w acc = .Err r) :
    ∃ v e, r = .Memory_Exception v e := by
  unfold RV32_Arch_Model.vmem_read at he
  dsimp only at he
  split at he
  · cases he; exact ⟨_, _, rfl⟩
  · split at he
    · cases he; exact ⟨_, _, rfl⟩
    · split at he
      · cases he; exact ⟨_, _, rfl⟩
      · cases he

/-- `RV32_Arch_Model`'s store fails only with a `Memory_Exception`. -/
theorem arch_vmem_write_err {rs : BitVec 5} {off : BitVec 32} {w : Nat} {d : BitVec (8 * w)}
    {acc : RV32_Arch_Model.AccessType} {r : RV32_Arch_Model.ExecutionResult} {m : RV32_Arch_Model.Machine}
    (he : RV32_Arch_Model.vmem_write a rs off w d acc = (.Err r, m)) : ∃ v e, r = .Memory_Exception v e := by
  unfold RV32_Arch_Model.vmem_write RV32_Arch_Model.vmem_write_addr at he
  dsimp only at he
  split at he
  · cases he; exact ⟨_, _, rfl⟩
  · split at he
    · cases he; exact ⟨_, _, rfl⟩
    · split at he
      · cases he; exact ⟨_, _, rfl⟩
      · cases he

/-- `RV32_Arch_Model`'s `jump_to` retires or traps with a `Memory_Exception`. -/
theorem arch_jump_to_result (t : BitVec 32) :
    (RV32_Arch_Model.jump_to a t).1 = .Retire_Success ∨ ∃ v e, (RV32_Arch_Model.jump_to a t).1 = .Memory_Exception v e := by
  rw [arch_jump_to]
  split
  · exact Or.inr ⟨_, _, rfl⟩
  · exact Or.inl rfl

/-- **A ClassI or M instruction retires or traps with a `Memory_Exception`**: `RV32_Arch_Model.execute` on it returns
nothing else (no `Trap`, `Illegal_Instruction` or `Enter_Wait`). -/
theorem exec_result_classIM (i : RV32_Arch_Model.Instr) (hi : classIM i = true) :
    (RV32_Arch_Model.execute a i).1 = .Retire_Success ∨ ∃ v e, (RV32_Arch_Model.execute a i).1 = .Memory_Exception v e := by
  simp only [RV32_Arch_Model.execute_eq_hand]
  cases i with
  | UTYPE imm rd op => exact Or.inl rfl
  | JAL imm rd =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JAL]
    rcases arch_jump_to_result (a := a) (a.pc + imm.signExtend 32) with hj | hj <;>
      rcases hJ : RV32_Arch_Model.jump_to a (a.pc + imm.signExtend 32) with ⟨r, m⟩ <;> rw [hJ] at hj <;> simp only at hj
    · subst hj; exact Or.inl rfl
    · obtain ⟨v, e, rfl⟩ := hj; exact Or.inr ⟨v, e, rfl⟩
  | JALR imm rs1 rd =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JALR]
    rcases arch_jump_to_result (a := a) (RV32_Arch_Model.updateSubrange (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) 0 0 0#1)
      with hj | hj <;>
      rcases hJ : RV32_Arch_Model.jump_to a (RV32_Arch_Model.updateSubrange (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m⟩ <;>
      rw [hJ] at hj <;> simp only at hj
    · subst hj; exact Or.inl rfl
    · obtain ⟨v, e, rfl⟩ := hj; exact Or.inr ⟨v, e, rfl⟩
  | BTYPE imm rs2 rs1 op =>
    cases op <;> simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_BTYPE] <;> split <;>
      first | exact arch_jump_to_result _ | exact Or.inl rfl
  | ITYPE imm rs1 rd op => exact Or.inl rfl
  | SHIFTIOP sh rs1 rd op => exact Or.inl rfl
  | RTYPE rs2 rs1 rd op => exact Or.inl rfl
  | LOAD imm rs1 rd u w =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD]
    split
    · exact Or.inl rfl
    · next r he => exact Or.inr (arch_vmem_read_err he)
  | STORE imm rs2 rs1 w =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE]
    split
    · exact Or.inl rfl
    · next r m he => exact Or.inr (arch_vmem_write_err he)
  | FENCE pred succ => exact Or.inl rfl
  | MUL rs2 rs1 rd op => exact Or.inl rfl
  | DIV rs2 rs1 rd u => exact Or.inl rfl
  | REM rs2 rs1 rd u => exact Or.inl rfl
  | _ => simp [classIM, classI, mKind] at hi

/-- A misaligned load or store traps. -/
theorem exec_mis_trap (i : RV32_Arch_Model.Instr) (hs : MisSide a i) : ∃ v e, (RV32_Arch_Model.execute a i).1 = .Memory_Exception v e := by
  cases i with
  | LOAD imm rs1 rd u w =>
    simp only [MisSide] at hs
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD, arch_vmem_read_mis hs]
    exact ⟨_, _, rfl⟩
  | STORE imm rs2 rs1 w =>
    simp only [MisSide] at hs
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE, arch_vmem_write_mis hs]
    exact ⟨_, _, rfl⟩
  | _ => exact absurd hs (by simp [MisSide])

/-- A faulting load or store traps. -/
theorem exec_fault_trap (i : RV32_Arch_Model.Instr) (hs : FaultSide a i) :
    ∃ v e, (RV32_Arch_Model.execute a i).1 = .Memory_Exception v e := by
  cases i with
  | LOAD imm rs1 rd u w =>
    simp only [FaultSide] at hs
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD, arch_vmem_read_fault hs]
    exact ⟨_, _, rfl⟩
  | STORE imm rs2 rs1 w =>
    simp only [FaultSide] at hs
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE, arch_vmem_write_fault hs]
    exact ⟨_, _, rfl⟩
  | _ => exact absurd hs (by simp [FaultSide])

/-! ## The class with traps -/

/-- The memory side condition, widened to the traps: a load or store is `MemOK` (RAM), `DevOK` (a device
register), misaligned (`MisOK`) or faulting (`FaultOK`); nothing for the other instructions. -/
def MemSideT (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Instr → Prop
  | .LOAD imm rs1 _ _ w =>
    MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨ DevOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨
      MisOK (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨ FaultOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | .STORE imm _ rs1 w =>
    MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨ DevOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨
      MisOK (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w ∨ FaultOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | _ => True

theorem MemSideD.toMemSideT {i : RV32_Arch_Model.Instr} (hm : MemSideD a i) : MemSideT a i := by
  revert hm; unfold MemSideD MemSideT; cases i <;> simp only [] <;> intro hm <;>
    first | trivial | (rcases hm with hm | hm; exact Or.inl hm; exact Or.inr (Or.inl hm))

/-- The widened side condition of the instruction at the pc, on the machine it executes on. -/
theorem side_of_memT (hm : MemSideT a (instrAt a)) (hinv : Inv a) : ExecSideT (preExec a) (instrAt a) := by
  have hx : ∀ i, instrAt a = i → MemSideT a i → ExecSideT (preExec a) i := by
    intro i hi hm'
    cases i with
    | LOAD imm rs1 rd u w =>
      rcases hm' with hm' | hm' | hm' | hm'
      · left; left; have := side_of_mem (a := a) (by rw [hi]; exact hm') hinv; rwa [hi] at this
      · left; right; exact hm'.congr rfl
      · right; left; exact hm'
      · right; right; exact hm'.congr rfl
    | STORE imm rs2 rs1 w =>
      rcases hm' with hm' | hm' | hm' | hm'
      · left; left; have := side_of_mem (a := a) (by rw [hi]; exact hm') hinv; rwa [hi] at this
      · left; right; exact hm'.congr rfl
      · right; left; exact hm'
      · right; right; exact hm'.congr rfl
    | _ => left; left; have := side_of_mem (a := a) (by rw [hi]; trivial) hinv; rwa [hi] at this
  exact hx _ rfl hm

/-- **The execute lemma for ClassI, M, the device accesses and the accesses that trap**: `exec_classIMD`,
`exec_mis`, `exec_fault`. -/
theorem exec_classIMT (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : classIM i = true) (hs : ExecSideT a i)
    (hu : ∀ imm rs1 rd, i ≠ .LOAD imm rs1 rd true 4) : ExecRel a s i := by
  rcases hs with hs | hs | hs
  · exact exec_classIMD h i hi hs hu
  · exact exec_mis h i hs hu
  · exact exec_fault h i hs hu

/-- **A ClassI, M, device or trap step of `RV32_Arch_Model`**: no pending interrupt, a 32-bit instruction fetched
from RAM (`FetchOK`), a ClassI or M instruction, its load or store in RAM, at a device register,
misaligned or faulting (`MemSideT`). It may retire or trap (`exec_result_classIM`). -/
structure StepT (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  classIM : classIM (instrAt a) = true
  mem : MemSideT a (instrAt a)

/-- A ClassI, M or device step is a step of the class with traps. -/
theorem StepD.toStepT (hs : StepD a) : StepT a where
  intr := hs.intr
  fetch := hs.fetch
  classIM := hs.classIM
  mem := hs.mem.toMemSideT

theorem StepT.side (hs : StepT a) (hinv : Inv a) : ExecSideT (preExec a) (instrAt a) := side_of_memT hs.mem hinv

/-- The step's execute lemma. -/
theorem StepT.exec (hs : StepT a) (hinv : Inv a) : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a) :=
  fun _ h => exec_classIMT h (instrAt a) hs.classIM (hs.side hinv) decode_not_LWU

/-- `nextPC` is even when the instruction retires (a misaligned or faulting access never does). -/
theorem StepT.nextPC_even (hs : StepT a) (hinv : Inv a)
    (hr : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Retire_Success) :
    (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC[0] = false := by
  have h4 : (preExec a).nextPC[0] = false := by
    show (a.pc + 4#32)[0] = false
    exact add_bit0 _ _ (by simpa using hinv.pc0) (by decide)
  rcases hs.side hinv with (hx | hx) | hx | hx
  · exact exec_nextPC_even_classIM _ hs.classIM hx h4
  · rw [exec_dev_nextPC _ hx]; exact h4
  · obtain ⟨v, e, he⟩ := exec_mis_trap _ hx; rw [he] at hr; cases hr
  · obtain ⟨v, e, he⟩ := exec_fault_trap _ hx; rw [he] at hr; cases hr

/-- **`RV32_Arch_Model` and Sail agree on a step of the class**: a retiring one is `StepOK` (`try_step_of`), a
trapping one `StepTrap` (`try_step_trap`: Sail's trap entry is `RV32_Arch_Model`'s). -/
theorem StepT.agree (hs : StepT a) (hinv : Inv a) : StepAgree a := by
  rcases exec_result_classIM (a := preExec a) (instrAt a) hs.classIM with hr | hr
  · exact StepOK.agree ⟨hs.intr, hs.fetch, hr, hs.exec hinv, hs.nextPC_even hinv hr⟩ hinv
  · exact StepTrap.agree ⟨hs.intr, hs.fetch, hr, hs.exec hinv⟩ hinv

/-- `RV32_Arch_Model`'s step on a step of the class (retire or trap). -/
theorem arch_try_step_classIMT (hs : StepT a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepNext a) :=
  (hs.agree hinv).arch

/-- **The step lemma for ClassI, M, the device accesses and the accesses that trap.** Under `Rel`, on such
a step, Sail's `try_step` succeeds (not waiting), its state holds `RV32_Arch_Model`'s next machine (`stepNext a`: for a
trap, `mcause`, `mepc`, `mtval`, `mstatus`, Machine mode and the pc at the trap vector), and the frame is
kept. -/
theorem try_step_eq_classIMT (h : Rel a s) (hs : StepT a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepNext a) s' ∧ Frame s s' :=
  (hs.agree h.inv).sail s h n

/-- On a step of the class whose instruction traps, the machine after the step is `trapResult`: the trap
entered (`handle_exception`), the pc at the trap vector, `minstret` not counted. -/
theorem stepNext_trap_classIMT (hs : StepT a) (hinv : Inv a) {v : BitVec 32} {e : RV32_Arch_Model.ExceptionType}
    (hr : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Memory_Exception v e) : stepNext a = trapResult a :=
  stepNext_trap ⟨hs.intr, hs.fetch, ⟨v, e, hr⟩, hs.exec hinv⟩ hinv

/-- A step of the class after which HTIF still runs. -/
def StepTR (a : RV32_Arch_Model.Machine) : Prop := StepT a ∧ (stepNext a).htif.done = false

/-- A step of the class that ends the program: HTIF has signalled the end after it. -/
def StepTE (a : RV32_Arch_Model.Machine) : Prop := StepT a ∧ (stepNext a).htif.done = true

/-- Steps of the class that keep HTIF running have what the run theorems use (`StepRunAny`). -/
theorem stepTR_run : StepRunAny StepTR where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ _ => hs.2

/-- A step of the class that ends the program has what the theorems to the end use (`StepEndAny`). -/
theorem stepTE_end : StepEndAny StepTE where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ => hs.2

end Step

/-! ## The run -/

/-- ClassI, M, device and trap steps on `RV32_Arch_Model`'s run, HTIF running throughout: each of its first `n`
driver steps from `p` is a `StepT` step after which `done` is still false. A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassIMTRun : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunOf StepTR

/-- `RV32_Arch_Model`'s run to the program's end: `n` steps of the class with HTIF running, then one that sets HTIF's
`done`. A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassIMTEnd : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunEndAny StepTR StepTE

/-- A ClassI, M and device run from a state related to Sail's, with HTIF running, is a run of the class
with traps. -/
theorem ClassIMDRun.toClassIMTRun : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIMDRun n (a, i) → ClassIMTRun n (a, i)
  | 0, _, _, _, _, _, _ => trivial
  | n + 1, a, i, s, h, hd, ⟨hs, hrest⟩ => by
    obtain ⟨s1, -, h1, -⟩ := loopBody_run stepDR_run h hs hd i 0
    have hdrv := arch_driverStep_run stepDR_run hs h.inv i
    have hdp : (if i + 1 = 2 then (RV32_Arch_Model.tick_clock (stepResult a), 0) else (stepResult a, i + 1)).1.htif.done =
        false := by
      split <;> simp only [tick_clock_htif, hs.2]
    refine ⟨⟨hs.1.toStepT, by rw [stepNext_of (hs.1.toStepOK h.inv) h.inv]; exact hs.2⟩, fun p hp => ?_⟩
    rw [hdrv] at hp
    cases hp
    exact ClassIMDRun.toClassIMTRun n _ _ s1 h1 hdp (hrest _ hdrv)

/-- A ClassI, M and device run to the program's end, from a state related to Sail's with HTIF running, is
one of the class with traps. -/
theorem ClassIMDEnd.toClassIMTEnd (n : Nat) (a : RV32_Arch_Model.Machine) (i : Nat) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassIMDEnd n (a, i)) : ClassIMTEnd n (a, i) := by
  refine ⟨ClassIMDRun.toClassIMTRun n a i s h hd hc.1, fun q hq => ?_⟩
  obtain ⟨a1, i1, s1, hrun, -, h1, -, -⟩ := arch_eq_sail_on_run stepDR_run n a i 0 s h hd hc.1
  rw [hrun] at hq
  cases hq
  obtain ⟨⟨hD, -⟩, hE⟩ := hc.2 _ hrun
  exact ⟨hD.toStepT, by rw [stepNext_of (hD.toStepOK h1.inv) h1.inv]; exact hE⟩

/-- **`arch_eq_sail_on` ClassI, M, the device accesses and the accesses that trap.** If each of `RV32_Arch_Model`'s
first `n` driver steps from `(a, i)` is such a step (retiring or trapping) with HTIF still running after
it, `Rel a s` holds and HTIF has not signalled the end, then `n` iterations of Sail's loop from `s` and `n`
driver steps of `RV32_Arch_Model` end in related states, with the same tick count, Sail's step number unchanged, the
frame kept, and HTIF still running. -/
theorem arch_eq_sail_on_classIMT : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassIMTRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_any stepTR_run

/-- **Sail's `loop` on ClassI, M, device and trap steps.** -/
theorem sail_loop_on_classIMT (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassIMTRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_any stepTR_run n hn a s h hd hc

/-- **Every engine with the contract equals Sail's model on ClassI, M, device and trap steps** (HTIF
running): `engine_eq_sail_on_any` for `StepTR`. -/
theorem engine_eq_sail_on_classIMT {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassIMTRun n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_any stepTR_run E hE n m hm k s h hd hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on ClassI, M, device and trap
steps** (HTIF running): `lift_eq_sail_from_image_any` for `StepTR`. -/
theorem lift_eq_sail_from_image_classIMT {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMTRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_any stepTR_run hsel img tohost heven n hc

/-! ## To the program's end -/

/-- **To the program's end, on ClassI, M, device and trap steps.** If `RV32_Arch_Model`'s run from `(a, i)` is `n`
such steps with HTIF running, then one that sets `done`, and `Rel a s` holds with HTIF running: Sail's
state `s'` is related to `RV32_Arch_Model`'s machine after the last step (with `done`), `RV32_Arch_Model`'s `n + 1` driver steps
end in that machine after the driver's last step, and Sail's generated loop, given any fuel beyond
`n + 1`, ends in `s'`. -/
theorem arch_eq_sail_to_end_classIMT (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassIMTEnd n (a, i)) :
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧
      archRunN (n + 1) (a, i) =
        some (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a'), 0) else (stepNext a', i' + 1)) ∧
      ∀ r, loop.while_0 (n + 1 + r) (i, k) s = .ok (i', k) s' :=
  arch_eq_sail_to_end_any stepTR_run stepTE_end n a i k s h hd hc

/-- **Sail's own `loop` returns at the program's end** (ClassI, M, device and trap steps). -/
theorem sail_loop_to_end_classIMT (n : Nat) (hn : n + 1 ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassIMTEnd n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧ loop () s = .ok () s' :=
  sail_loop_to_end_any stepTR_run stepTE_end n hn a s h hd hc

/-- **Every engine with the contract runs to the program's end with Sail** (ClassI, M, device and trap
steps). -/
theorem engine_eq_sail_to_end_classIMT {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassIMTEnd n (E.view m)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧ Frame s s' ∧
      (∀ r, loop.while_0 (n + 1 + r) ((E.view m).2, k) s = .ok (i', k) s') ∧
      ∀ r, E.view (E.run m (n + 2 + r)).1 = (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run m (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_any stepTR_run stepTE_end E hE n m hm k s h hd hc

/-- **From a program image, every engine with the contract runs to the program's end with Sail** (ClassI,
M, device and trap steps). -/
theorem engine_eq_sail_to_end_from_image_classIMT {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMTEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, E.view (E.run (E.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run (E.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_from_image_any stepTR_run stepTE_end E hE hl img tohost heven n hc

/-- **End to end, from a program image to the program's real end, steps that trap included.** If
`RV32_Arch_Model`'s run from the loaded image is `n` ClassI, M, device or trap steps with HTIF running (each retires,
or traps on a misaligned or faulting load or store and enters the trap handler as Sail does), and then
one that sets HTIF's `done`, there are `RV32_Arch_Model`'s machine `a'` after that last step (`done`), its tick count
`i'` and Sail's state `s'` with `Rel a' s'` such that:
- Sail's start sequence and its generated loop, from the oracle's start state with the whole RAM
  filled, end in `s'` for any fuel beyond `n + 1`, and Sail's own `loop ()` returns in `s'` (when
  `n + 1 ≤ 2 ^ 62`);
- `lift_run engine:<name>` (the engine the selector returns), given any fuel beyond `n + 1`, stops
  because HTIF signalled the end (`.done`) after the same `n + 1` steps, its view `a'` after the
  driver's last step (`a'` itself, or `tick_clock a'` on every second step: Sail's loop does not tick
  the clock after the end). -/
theorem lift_eq_sail_to_end_from_image_classIMT {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMTEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  lift_eq_sail_to_end_from_image_any stepTR_run stepTE_end hsel img tohost heven n hc

/-- **`lift_run`'s verdict is Sail's** (ClassI, M, device and trap steps): Sail's own `loop ()` after the
start sequence returns in a state `s'` with `htif_done`; the selected engine stops with `.done` for any
fuel beyond `n + 1`, with Sail's `htif_exit_code` and `minstret`. -/
theorem lift_exit_eq_sail_to_end_classIMT {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassIMTEnd n (archStart img tohost)) :
    ∃ s', (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      s'.regs.get? Register.htif_done = some true ∧
      ∀ r, (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) ∧
        s'.regs.get? Register.htif_exit_code =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.htif.exit_code ∧
        s'.regs.get? Register.minstret =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.csr.minstret :=
  lift_exit_eq_sail_to_end_any stepTR_run stepTE_end hsel img tohost heven n hc

end LIFTRV32Sail.Sail_Bridge
