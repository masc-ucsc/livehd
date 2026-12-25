/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the CSR and system instructions in the step and run theorems, to the program's end
(milestone M4: CSR and system instructions)

`ISemSailSys.lean` and `exec_sys` proved `RV32_Arch_Model` = Sail on the `execute` of the CSR and system instructions
(CSRRW, CSRRS, CSRRC and their immediate forms, ECALL, EBREAK, MRET, SRET, WFI, FENCE.I, FENCE.TSO, the reserved
fences, ILLEGAL). This module takes them into the step, run, engine and end-to-end theorems.

- **Their results** (`exec_result_isem`): every `ISem` kind's `execute` returns one of `toResult`'s five forms:
  it retires, is illegal, traps with a value (`Memory_Exception`: EBREAK), traps with no value (`Trap` from
  `CTL_TRAP`: ECALL) or waits (`Enter_Wait`: WFI from Machine). A retiring one keeps `nextPC` even
  (`exec_sys_nextPC_even`: a CSR access and the fences leave it, MRET sets it to `align_pc mepc`).
- **The new steps**, each a producer of `StepAgree` (`Step.lean`), as slice 2's `StepTrap`:
  - an illegal instruction (`StepIllegal`): both `try_step`s enter the trap with the instruction's bits as
    `mtval` (`handle_exception m instbits E_Illegal_Instr`, slice 2's `Rel.handle_exception`), then
    `tick_pc`; `minstret` not counted (`illegalResult`);
  - ECALL's `Trap` (`StepCtl`): both run `exception_handler` on the result's privilege, control and pc
    (slice 2's `Rel.exception_handler_trap`), then `set_next_pc` and `tick_pc`; `minstret` not counted
    (`ctlResult`);
  - WFI's wait (`StepWait`): `wait_is_nop` (the platform's `wfi_is_nop`), so the hart does not wait: the
    step is counted as retired, and the machine after it is `stepResult` (`try_step_wait`).
  A retiring CSR access, MRET or fence is `StepOK`; EBREAK traps with a `Memory_Exception` (`StepTrap`).
- **The class** `StepS`: no pending interrupt, `FetchOK`, a ClassI, M, CSR or system instruction
  (`classS`), its load or store `MemSideT`. `StepS.agree`. Every `StepT` step is one (`StepT.toStepS`).
- **The run** `ClassSRun := RunOf StepSR`, **the program's end** `ClassSEnd := RunEndAny StepSR StepSE`, and
  the theorems, instances of the generic ones (`StepRunAny`, `StepEndAny`): `arch_eq_sail_on_classS`, ...,
  `lift_eq_sail_to_end_from_image_classS`, `lift_exit_eq_sail_to_end_classS`. Every run of the class with
  traps is one (`ClassIMTRun.toClassSRun`, `ClassIMTEnd.toClassSEnd`).

`Inv` holds after every step of the class: `Rel` carries it, and the CSR writes and MRET keep it
(`Sail_Bridge/Csr.lean`). With them, a program with its own trap handler (CSR set-up, a trap, the handler's
`csrr`, `mret`) and riscv-tests' `p` environment (CSR writes, `csrw` to absent CSRs, which trap as illegal,
`mret` to the test, `ecall` at its end) step inside the class, interrupts and compressed instructions aside.

Sail's monad is stepped by rewriting (`sail_rw`, `Device.lean`); no proof here unfolds `bind`.

Built by lake only: it imports the Sail model.
-/
import LIFTRV32Sail.Sail_Bridge.ClassIMT

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions
open LIFT
open LIFTRV32Sail.ISem (semOf execute_eq_isem archRun toResult)

section Step

variable {a : RV32_Arch_Model.Machine} {s : St}

/-! ## What an `ISem` kind returns -/

/-- `toResult`'s five forms. -/
theorem toResult_cases (o : LIFT.ISem.Outcome RV32_Arch_Model.ExceptionType 32) :
    toResult o = .Retire_Success ∨ toResult o = .Illegal_Instruction ∨
      (∃ p ex pc, toResult o = .Trap p (.CTL_TRAP ex) pc) ∨ (∃ v e, toResult o = .Memory_Exception v e) ∨
      toResult o = .Enter_Wait .WAIT_WFI := by
  cases o with
  | retire => exact Or.inl rfl
  | trap e v => exact Or.inr (Or.inr (Or.inr (Or.inl ⟨v, e, rfl⟩)))
  | illegal => exact Or.inr (Or.inl rfl)
  | wait => exact Or.inr (Or.inr (Or.inr (Or.inr rfl)))
  | trapAt e pc => exact Or.inr (Or.inr (Or.inl ⟨_, _, _, rfl⟩))

/-- **An `ISem` kind's `execute` returns one of five results** (G1: it is its term's `toResult`): it retires,
is illegal, traps with no value from a control result (`Trap … CTL_TRAP`: ECALL), traps with a value
(`Memory_Exception`), or waits (`Enter_Wait WAIT_WFI`). -/
theorem exec_result_isem (i : RV32_Arch_Model.Instr) (hi : (semOf i).isSome = true) :
    (RV32_Arch_Model.execute a i).1 = .Retire_Success ∨ (RV32_Arch_Model.execute a i).1 = .Illegal_Instruction ∨
      (∃ p ex pc, (RV32_Arch_Model.execute a i).1 = .Trap p (.CTL_TRAP ex) pc) ∨
      (∃ v e, (RV32_Arch_Model.execute a i).1 = .Memory_Exception v e) ∨ (RV32_Arch_Model.execute a i).1 = .Enter_Wait .WAIT_WFI := by
  obtain ⟨x, hx⟩ := Option.isSome_iff_exists.mp hi
  rw [execute_eq_isem hx a]
  exact toResult_cases _

/-- `write_CSR` leaves `nextPC` alone. -/
theorem write_CSR_nextPC (m : RV32_Arch_Model.Machine) (c : BitVec 12) (v : BitVec 32) :
    (RV32_Arch_Model.write_CSR m c v).2.nextPC = m.nextPC := by
  unfold RV32_Arch_Model.write_CSR
  split <;> rfl

/-- `align_pc` clears bit 0. -/
theorem align_pc_bit0 (m : RV32_Arch_Model.Machine) (t : BitVec 32) : (RV32_Arch_Model.align_pc m t)[0] = false := by
  unfold RV32_Arch_Model.align_pc
  split
  · exact update0_bit0 t
  · simp [RV32_Arch_Model.updateSubrange]

/-- **A CSR or system instruction that retires leaves `nextPC` even**: a CSR access and the fences leave it,
MRET sets it to `align_pc mepc` (bit 0 cleared), and SRET's retiring branch (never taken: S is off) to 0. -/
theorem exec_sys_nextPC_even (i : RV32_Arch_Model.Instr) (hi : sysKind i = true) (hn : a.nextPC[0] = false)
    (hr : (RV32_Arch_Model.execute a i).1 = .Retire_Success) : (RV32_Arch_Model.execute a i).2.nextPC[0] = false := by
  cases i with
  | CSRReg csr rs1 rd op =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_CSRReg, RV32_Arch_Model.doCSR] at hr ⊢
    split <;> (try split) <;> simp_all [RV32_Arch_Model.wX_bits, write_CSR_nextPC]
  | CSRImm csr imm rd op =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_CSRImm, RV32_Arch_Model.doCSR] at hr ⊢
    split <;> (try split) <;> simp_all [RV32_Arch_Model.wX_bits, write_CSR_nextPC]
  | MRET =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_MRET] at hr ⊢
    split
    · simp_all
    · simp only [RV32_Arch_Model.set_next_pc, RV32_Arch_Model.exception_handler, RV32_Arch_Model.get_xepc]
      exact align_pc_bit0 _ _
  | SRET =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_SRET] at hr ⊢
    split
    · simp_all
    · simp only [RV32_Arch_Model.set_next_pc, RV32_Arch_Model.exception_handler]; simp
  | ECALL => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_ECALL] at hr
  | EBREAK => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_EBREAK] at hr
  | WFI =>
    exfalso
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_WFI] at hr
    cases hp : a.priv <;> simp only [hp] at hr <;> (try split at hr) <;> simp at hr
  | FENCEI => exact hn
  | FENCE_TSO => exact hn
  | FENCEI_RESERVED => exact hn
  | FENCE_RESERVED => exact hn
  | ILLEGAL => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand] at hr
  | _ => simp [sysKind] at hi

/-! ## A step whose instruction is illegal -/

/-- **A step whose instruction is illegal** (at execute): no pending interrupt, a 32-bit instruction fetched
from RAM, Sail's `execute` on it is `RV32_Arch_Model`'s from every related state, and `RV32_Arch_Model`'s `execute` returns
`Illegal_Instruction` (a CSR access the check refuses, MRET from User, SRET, WFI from User, an encoding
the decoder does not know). -/
structure StepIllegal (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  illegal : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Illegal_Instruction
  exec : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a)

/-- **The machine after a step whose instruction is illegal**: the trap entered from the machine `execute`
leaves, with the instruction's bits as `mtval` (`handle_exception m instbits E_Illegal_Instr`), then
`tick_pc`; `minstret` is not counted. -/
def illegalResult (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  RV32_Arch_Model.tick_pc (RV32_Arch_Model.handle_exception (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 (fetchWord a) .E_Illegal_Instr)

/-- `RV32_Arch_Model`'s step on a step whose instruction is illegal. -/
theorem arch_try_step_illegal (hs : StepIllegal a) (hinv : Inv a) :
    RV32_Arch_Model.try_step a = .stepped false (illegalResult a) := by
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf : RV32_Arch_Model.fetch (withInc a) = .F_Base (fetchWord a) :=
    arch_fetch (hs.fetch.congr rfl rfl rfl rfl) (by show a.pc[0] = false; simpa using hinv.pc0)
  have hret := hs.illegal
  unfold illegalResult
  rcases hX : RV32_Arch_Model.execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active
  simp only [withInc] at hint hf
  simp only [hint, hf]
  erw [hX]
  rfl

/-- **The step lemma for a step whose instruction is illegal.** Under `Rel`, Sail's `try_step` succeeds (not
waiting): its `execute` returns `Illegal_Instruction`, its `handle_exception` enters the trap with the
instruction's bits as `RV32_Arch_Model`'s does (slice 2's `Rel.handle_exception`), `tick_pc` moves the pc to the trap
vector, and `minstret` is not counted. -/
theorem try_step_illegal (h : Rel a s) (hs : StepIllegal a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (illegalResult a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_exec h1 hs.intr hs.fetch hs.exec n
  rw [hs.illegal] at hrun
  obtain ⟨s3, hexc, h3, hf3⟩ := h2.handle_exception (fetchWord a) .E_Illegal_Instr
  have hexc' : LeanRV32IMC.Functions.handle_exception (fetchWord a) (ExceptionType.E_Illegal_Instr ()) s2 =
      .ok () s3 := hexc
  have h4 := h3.tickPC (handle_exception_nextPC_even _ (fetchWord a) .E_Illegal_Instr)
  unfold illegalResult
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
    (hf3.trans (Frame.setModeled _ .PC _ (by simp)))⟩
  have hz : (zero_extend (m := 32) (zero_extend (m := 32) (fetchWord a)) : BitVec 32) = fetchWord a := by
    simp [zero_extend, Sail.BitVec.zeroExtend]
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, hrun, resToSail, hz, hexc', h3.readReg .hart_state _ rfl,
    LeanRV32IMC.Functions.tick_pc, h3.readReg .nextPC _ rfl, h4.readReg .PC _ rfl, pc_write_callback,
    h4.readReg .minstret_increment _ rfl, Bool.false_and, ext_post_step_hook]

theorem stepNext_illegal (hs : StepIllegal a) (hinv : Inv a) : stepNext a = illegalResult a := by
  simp only [stepNext, arch_try_step_illegal hs hinv]

/-- **A step whose instruction is illegal is one the run theorems can take** (`StepAgree`). -/
theorem StepIllegal.agree (hs : StepIllegal a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_illegal hs hinv]; exact arch_try_step_illegal hs hinv
  sail := fun _ h n => by rw [stepNext_illegal hs hinv]; exact try_step_illegal h hs n

/-! ## A step whose instruction traps with no value (ECALL's `Trap`) -/

/-- **A step whose instruction returns a `Trap` with a trap control** (ECALL): no pending interrupt, a 32-bit
instruction fetched from RAM, the execute lemma, and `RV32_Arch_Model`'s `execute` returns `Trap p (CTL_TRAP ex) pc`. -/
structure StepCtl (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  ctl : ∃ p ex pc, (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Trap p (.CTL_TRAP ex) pc
  exec : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a)

/-- **The machine after a step whose instruction returns a `Trap`**: `exception_handler` on the result's
privilege, control and pc, from the machine `execute` leaves, `nextPC` the pc it returns, then `tick_pc`;
`minstret` is not counted. -/
def ctlResult (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Machine :=
  match RV32_Arch_Model.execute (preExec a) (instrAt a) with
  | (.Trap p ctl pc, m) => RV32_Arch_Model.tick_pc (RV32_Arch_Model.set_next_pc (RV32_Arch_Model.exception_handler m p ctl pc).2
      (RV32_Arch_Model.exception_handler m p ctl pc).1)
  | (_, m) => RV32_Arch_Model.tick_pc m

theorem ctlResult_eq {p : LIFTRV.Priv} {ex : RV32_Arch_Model.sync_exception} {pc : BitVec 32}
    (hret : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Trap p (.CTL_TRAP ex) pc) :
    ctlResult a = RV32_Arch_Model.tick_pc (RV32_Arch_Model.set_next_pc
      (RV32_Arch_Model.exception_handler (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 p (.CTL_TRAP ex) pc).2
      (RV32_Arch_Model.exception_handler (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 p (.CTL_TRAP ex) pc).1) := by
  unfold ctlResult
  rcases hX : RV32_Arch_Model.execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  rfl

/-- The trap vector a trap control enters is even. -/
theorem exception_handler_trap_even (m : RV32_Arch_Model.Machine) (p : LIFTRV.Priv) (ex : RV32_Arch_Model.sync_exception)
    (pc : BitVec 32) : (RV32_Arch_Model.exception_handler m p (.CTL_TRAP ex) pc).1[0] = false := by
  simp only [RV32_Arch_Model.exception_handler, arch_exception_delegatee, RV32_Arch_Model.trap_handler]
  exact prepare_trap_vector_even _ _ _

/-- `RV32_Arch_Model`'s step on a step whose instruction returns a `Trap`. -/
theorem arch_try_step_ctl (hs : StepCtl a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (ctlResult a) := by
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf : RV32_Arch_Model.fetch (withInc a) = .F_Base (fetchWord a) :=
    arch_fetch (hs.fetch.congr rfl rfl rfl rfl) (by show a.pc[0] = false; simpa using hinv.pc0)
  obtain ⟨p, ex, pc, hret⟩ := hs.ctl
  rw [ctlResult_eq hret]
  rcases hX : RV32_Arch_Model.execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active
  simp only [withInc] at hint hf
  simp only [hint, hf]
  erw [hX]
  rfl

/-- **The step lemma for a step whose instruction returns a `Trap`** (ECALL). Under `Rel`, Sail's `try_step`
succeeds (not waiting): its `execute` returns `RV32_Arch_Model`'s `Trap`, its `exception_handler` enters the trap as
`RV32_Arch_Model`'s does (slice 2's `Rel.exception_handler_trap`: for every privilege, cause and pc), `set_next_pc`
and `tick_pc` move the pc to the trap vector, and `minstret` is not counted. -/
theorem try_step_ctl (h : Rel a s) (hs : StepCtl a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (ctlResult a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_exec h1 hs.intr hs.fetch hs.exec n
  obtain ⟨p, ex, pc, hret⟩ := hs.ctl
  rw [hret] at hrun
  obtain ⟨s3, hexc, h3, hf3⟩ := h2.exception_handler_trap p ex pc
  have h3' := h3.setNextPC (RV32_Arch_Model.exception_handler (RV32_Arch_Model.execute (preExec a) (instrAt a)).2 p (.CTL_TRAP ex) pc).1
  have h4 := h3'.tickPC (exception_handler_trap_even _ p ex pc)
  rw [ctlResult_eq hret]
  refine ⟨_, ?_, h4, ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
    ((hf3.trans (Frame.setModeled _ .nextPC _ (Or.inl rfl))).trans (Frame.setModeled _ .PC _ (by simp)))⟩
  sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl, h.should_inc_minstret,
    h1.readReg .hart_state _ rfl, hrun, resToSail, hexc, LeanRV32IMC.Functions.set_next_pc, sail_branch_announce,
    h3'.readReg .hart_state _ rfl, LeanRV32IMC.Functions.tick_pc, h3'.readReg .nextPC _ rfl, h4.readReg .PC _ rfl,
    pc_write_callback, h4.readReg .minstret_increment _ rfl, Bool.false_and, ext_post_step_hook]

theorem stepNext_ctl (hs : StepCtl a) (hinv : Inv a) : stepNext a = ctlResult a := by
  simp only [stepNext, arch_try_step_ctl hs hinv]

/-- **A step whose instruction returns a `Trap` is one the run theorems can take** (`StepAgree`). -/
theorem StepCtl.agree (hs : StepCtl a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_ctl hs hinv]; exact arch_try_step_ctl hs hinv
  sail := fun _ h n => by rw [stepNext_ctl hs hinv]; exact try_step_ctl h hs n

/-! ## A step whose instruction waits (WFI) -/

/-- WFI's `execute` changes nothing when it waits; no other CSR or system instruction waits. So the machine
`execute` leaves on a wait keeps `nextPC`. -/
theorem exec_sys_wait_nextPC (i : RV32_Arch_Model.Instr) (hi : sysKind i = true) (hn : a.nextPC[0] = false)
    (hr : (RV32_Arch_Model.execute a i).1 = .Enter_Wait .WAIT_WFI) : (RV32_Arch_Model.execute a i).2.nextPC[0] = false := by
  cases i with
  | CSRReg csr rs1 rd op =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_CSRReg, RV32_Arch_Model.doCSR] at hr ⊢
    split <;> (try split) <;> simp_all [RV32_Arch_Model.wX_bits, write_CSR_nextPC]
  | CSRImm csr imm rd op =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_CSRImm, RV32_Arch_Model.doCSR] at hr ⊢
    split <;> (try split) <;> simp_all [RV32_Arch_Model.wX_bits, write_CSR_nextPC]
  | MRET =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_MRET] at hr ⊢
    split <;> simp_all
  | SRET =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_SRET] at hr ⊢
    split <;> simp_all
  | ECALL => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_ECALL] at hr
  | EBREAK => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_EBREAK] at hr
  | WFI =>
    have hm : (RV32_Arch_Model.execute a .WFI).2 = a := by
      simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_WFI]
      split <;> (try split) <;> rfl
    rw [hm]
    exact hn
  | FENCEI => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_FENCEI, RV32_Arch_Model.RETIRE_SUCCESS] at hr
  | FENCE_TSO => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_FENCE_TSO, RV32_Arch_Model.RETIRE_SUCCESS] at hr
  | FENCEI_RESERVED => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_FENCEI_RESERVED, RV32_Arch_Model.RETIRE_SUCCESS] at hr
  | FENCE_RESERVED => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_FENCE_RESERVED, RV32_Arch_Model.RETIRE_SUCCESS] at hr
  | ILLEGAL => simp [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand] at hr
  | _ => simp [sysKind] at hi

/-- **A step whose instruction waits** (WFI from Machine): no pending interrupt, a 32-bit instruction fetched
from RAM, the execute lemma, `RV32_Arch_Model`'s `execute` returns `Enter_Wait WAIT_WFI`, and `nextPC` stays even. -/
structure StepWait (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  wait : (RV32_Arch_Model.execute (preExec a) (instrAt a)).1 = .Enter_Wait .WAIT_WFI
  exec : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a)
  nextPC : (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC[0] = false

/-- `RV32_Arch_Model`'s step on a step whose instruction waits: `wait_is_nop`, so the hart does not wait, the step is
counted as retired, and the machine after it is `stepResult` (as for a retiring step). -/
theorem arch_try_step_wait (hs : StepWait a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepResult a) := by
  have hint : RV32_Arch_Model.dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf : RV32_Arch_Model.fetch (withInc a) = .F_Base (fetchWord a) :=
    arch_fetch (hs.fetch.congr rfl rfl rfl rfl) (by show a.pc[0] = false; simpa using hinv.pc0)
  have hret := hs.wait
  rcases hX : RV32_Arch_Model.execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret
  simp only at hret
  subst hret
  unfold RV32_Arch_Model.try_step RV32_Arch_Model.run_hart_active stepResult
  simp only [withInc] at hint hf
  simp only [hint, hf]
  erw [hX]
  rfl

/-- Sail's `BitVec.addInt` of 1, on 64 bits (the `minstret` count). -/
theorem addInt_one64 (b : BitVec 64) : Sail.BitVec.addInt b 1 = b + 1#64 := rfl

/-- **The step lemma for a step whose instruction waits** (WFI). Under `Rel`, Sail's `try_step` succeeds, not
waiting: its `execute` returns `Enter_Wait WAIT_WFI`, `wait_is_nop` (the platform's `wfi_is_nop`) holds, so the
hart stays active, `tick_pc` moves the pc to `nextPC`, and the step is counted as retired (`minstret`, unless
inhibited). Its state holds `stepResult a`, the frame kept. -/
theorem try_step_wait (h : Rel a s) (hs : StepWait a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepResult a) s' ∧ Frame s s' := by
  have h1 : Rel (withInc a) (s.setReg .minstret_increment (RV32_Arch_Model.should_inc_minstret a a.priv)) :=
    h.setMinstretIncrement _
  obtain ⟨s2, hrun, h2, hf2⟩ := run_hart_active_exec h1 hs.intr hs.fetch hs.exec n
  rw [hs.wait] at hrun
  have h3 := h2.tickPC hs.nextPC
  have hmi : (RV32_Arch_Model.tick_pc (RV32_Arch_Model.execute (preExec a) (instrAt a)).2).minstret_increment =
      (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.minstret_increment := rfl
  have hw : LeanRV32IMC.Functions.wait_is_nop WaitReason.WAIT_WFI = true := rfl
  cases hinc : (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.minstret_increment
  · refine ⟨St.setReg s2 .PC (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC, ?_, ?_, ?_⟩
    · sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl,
        h.should_inc_minstret, h1.readReg .hart_state _ rfl, hrun, resToSail, hw, h2.readReg .hart_state _ rfl,
        hart_is_active, assert_true, LeanRV32IMC.Functions.tick_pc, h2.readReg .nextPC _ rfl, h3.readReg .PC _ rfl,
        pc_write_callback, h3.readReg .minstret_increment _ rfl, hmi, hinc, Bool.true_and, ext_post_step_hook]
    · simp only [stepResult, hmi, hinc]; exact h3
    · exact ((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
        (Frame.setModeled _ .PC _ (by simp))
  · have h4 := h3.setMinstret ((RV32_Arch_Model.execute (preExec a) (instrAt a)).2.csr.minstret + 1#64)
    refine ⟨(St.setReg s2 .PC (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.nextPC).setReg .minstret
      ((RV32_Arch_Model.execute (preExec a) (instrAt a)).2.csr.minstret + 1#64), ?_, ?_, ?_⟩
    · sail_rw [LeanRV32IMC.Functions.try_step, ext_pre_step_hook, h.readReg .cur_privilege _ rfl,
        h.should_inc_minstret, h1.readReg .hart_state _ rfl, hrun, resToSail, hw, h2.readReg .hart_state _ rfl,
        hart_is_active, assert_true, LeanRV32IMC.Functions.tick_pc, h2.readReg .nextPC _ rfl, h3.readReg .PC _ rfl,
        pc_write_callback, h3.readReg .minstret_increment _ rfl, hmi, hinc, Bool.true_and,
        h3.readReg .minstret (RV32_Arch_Model.execute (preExec a) (instrAt a)).2.csr.minstret rfl, addInt_one64,
        ext_post_step_hook]
    · simp only [stepResult, hmi, hinc, ite_true]; exact h4
    · exact (((Frame.setModeled s .minstret_increment _ (by simp)).trans hf2).trans
        (Frame.setModeled _ .PC _ (by simp))).trans (Frame.setModeled _ .minstret _ (by simp))

theorem stepNext_wait (hs : StepWait a) (hinv : Inv a) : stepNext a = stepResult a := by
  simp only [stepNext, arch_try_step_wait hs hinv]

/-- **A step whose instruction waits is one the run theorems can take** (`StepAgree`). -/
theorem StepWait.agree (hs : StepWait a) (hinv : Inv a) : StepAgree a where
  arch := by rw [stepNext_wait hs hinv]; exact arch_try_step_wait hs hinv
  sail := fun _ h n => by rw [stepNext_wait hs hinv]; exact try_step_wait h hs n

/-! ## The class with the CSR and system instructions -/

/-- **ClassS**: ClassI, M, and the CSR and system instructions. -/
def classS (i : RV32_Arch_Model.Instr) : Bool := classIM i || sysKind i

/-- **The execute lemma for ClassS**: `exec_classIMT` (ClassI and M, their loads and stores in RAM, at a device
register, misaligned or faulting) and `exec_sys` (the CSR and system instructions, no side condition). -/
theorem exec_classS (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : classS i = true) (hs : ExecSideT a i)
    (hu : ∀ imm rs1 rd, i ≠ .LOAD imm rs1 rd true 4) : ExecRel a s i := by
  simp only [classS, Bool.or_eq_true] at hi
  rcases hi with hi | hi
  · exact exec_classIMT h i hi hs hu
  · exact exec_sys h i hi

/-- **A ClassS step of `RV32_Arch_Model`**: no pending interrupt, a 32-bit instruction fetched from RAM (`FetchOK`), a
ClassI, M, CSR or system instruction (`classS`), its load or store in RAM, at a device register, misaligned or
faulting (`MemSideT`; nothing for the others). It may retire, trap with a value (`Memory_Exception`), be
illegal, trap with no value (ECALL's `Trap`) or wait (WFI). -/
structure StepS (a : RV32_Arch_Model.Machine) : Prop where
  intr : RV32_Arch_Model.dispatchInterrupt a a.priv = none
  fetch : FetchOK a
  classS : classS (instrAt a) = true
  mem : MemSideT a (instrAt a)

/-- A step of the class with traps is a ClassS step. -/
theorem StepT.toStepS (hs : StepT a) : StepS a where
  intr := hs.intr
  fetch := hs.fetch
  classS := by simp [classS, hs.classIM]
  mem := hs.mem

/-- The step's execute lemma. -/
theorem StepS.exec (hs : StepS a) (hinv : Inv a) : ∀ s, Rel (preExec a) s → ExecRel (preExec a) s (instrAt a) :=
  fun _ h => exec_classS h (instrAt a) hs.classS (side_of_memT hs.mem hinv) decode_not_LWU

/-- **`RV32_Arch_Model` and Sail agree on a ClassS step**: a ClassI or M step is `StepT` (retire, or trap with a value);
a CSR or system instruction's `execute` returns one of five results (`exec_result_isem`), and each is a step
the run theorems take: retire (`StepOK`, `nextPC` even by `exec_sys_nextPC_even`), illegal (`StepIllegal`), a
`Trap` (`StepCtl`), a `Memory_Exception` (`StepTrap`), a wait (`StepWait`). -/
theorem StepS.agree (hs : StepS a) (hinv : Inv a) : StepAgree a := by
  have hc := hs.classS
  simp only [LIFTRV32Sail.Sail_Bridge.classS, Bool.or_eq_true] at hc
  rcases hc with hc | hc
  · exact StepT.agree ⟨hs.intr, hs.fetch, hc, hs.mem⟩ hinv
  · have h4 : (preExec a).nextPC[0] = false := by
      show (a.pc + 4#32)[0] = false
      exact add_bit0 _ _ (by simpa using hinv.pc0) (by decide)
    have hx := hs.exec hinv
    rcases exec_result_isem (a := preExec a) (instrAt a) (sysKind_semOf hc) with hr | hr | hr | hr | hr
    · exact StepOK.agree ⟨hs.intr, hs.fetch, hr, hx, exec_sys_nextPC_even _ hc h4 hr⟩ hinv
    · exact StepIllegal.agree ⟨hs.intr, hs.fetch, hr, hx⟩ hinv
    · exact StepCtl.agree ⟨hs.intr, hs.fetch, hr, hx⟩ hinv
    · exact StepTrap.agree ⟨hs.intr, hs.fetch, hr, hx⟩ hinv
    · exact StepWait.agree ⟨hs.intr, hs.fetch, hr, hx, exec_sys_wait_nextPC _ hc h4 hr⟩ hinv

/-- `RV32_Arch_Model`'s step on a ClassS step. -/
theorem arch_try_step_classS (hs : StepS a) (hinv : Inv a) : RV32_Arch_Model.try_step a = .stepped false (stepNext a) :=
  (hs.agree hinv).arch

/-- **The step lemma for ClassS.** Under `Rel`, on a ClassS step, Sail's `try_step` succeeds (not waiting), its
state holds `RV32_Arch_Model`'s next machine (`stepNext a`: after a retiring CSR write, MRET, a trap with the cause and
value Sail's `execute` gives, an illegal instruction with its bits in `mtval`, or WFI counted as retired), and
the frame is kept. -/
theorem try_step_eq_classS (h : Rel a s) (hs : StepS a) (n : Nat) :
    ∃ s', try_step n true s = EStateM.Result.ok false s' ∧ Rel (stepNext a) s' ∧ Frame s s' :=
  (hs.agree h.inv).sail s h n

/-- A ClassS step after which HTIF still runs. -/
def StepSR (a : RV32_Arch_Model.Machine) : Prop := StepS a ∧ (stepNext a).htif.done = false

/-- A ClassS step that ends the program: HTIF has signalled the end after it. -/
def StepSE (a : RV32_Arch_Model.Machine) : Prop := StepS a ∧ (stepNext a).htif.done = true

/-- ClassS steps that keep HTIF running have what the run theorems use (`StepRunAny`). -/
theorem stepSR_run : StepRunAny StepSR where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ _ => hs.2

/-- A ClassS step that ends the program has what the theorems to the end use (`StepEndAny`). -/
theorem stepSE_end : StepEndAny StepSE where
  ok := fun hs hinv => hs.1.agree hinv
  done := fun hs _ => hs.2

end Step

/-! ## The run -/

/-- ClassS steps on `RV32_Arch_Model`'s run, HTIF running throughout: each of its first `n` driver steps from `p` is a
`StepS` step after which `done` is still false. A predicate on `RV32_Arch_Model` alone. -/
abbrev ClassSRun : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunOf StepSR

/-- `RV32_Arch_Model`'s run to the program's end: `n` ClassS steps with HTIF running, then one that sets HTIF's `done`. A
predicate on `RV32_Arch_Model` alone. -/
abbrev ClassSEnd : Nat → RV32_Arch_Model.Machine × Nat → Prop := RunEndAny StepSR StepSE

/-- A run of the class with traps is a ClassS run (each `StepT` step is a `StepS` step, the machine after it
the same). -/
theorem ClassIMTRun.toClassSRun {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassIMTRun n p) : ClassSRun n p :=
  RunOf.mono (fun hs => ⟨hs.1.toStepS, hs.2⟩) hc

/-- A run of the class with traps to the program's end is a ClassS run to the program's end. -/
theorem ClassIMTEnd.toClassSEnd {n : Nat} {p : RV32_Arch_Model.Machine × Nat} (hc : ClassIMTEnd n p) : ClassSEnd n p :=
  ⟨ClassIMTRun.toClassSRun hc.1, fun q hq => ⟨(hc.2 q hq).1.toStepS, (hc.2 q hq).2⟩⟩

/-- **`arch_eq_sail_on` ClassS.** If each of `RV32_Arch_Model`'s first `n` driver steps from `(a, i)` is a ClassS step
(it retires, traps, is illegal, or waits) with HTIF still running after it, `Rel a s` holds and HTIF has not
signalled the end, then `n` iterations of Sail's loop from `s` and `n` driver steps of `RV32_Arch_Model` end in related
states, with the same tick count, Sail's step number unchanged, the frame kept, and HTIF still running. -/
theorem arch_eq_sail_on_classS : ∀ (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St),
    Rel a s → a.htif.done = false → ClassSRun n (a, i) →
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧
      loop.while_0 n (i, k) s = EStateM.Result.ok (i', k) s' ∧ Rel a' s' ∧ Frame s s' ∧ a'.htif.done = false :=
  arch_eq_sail_on_any stepSR_run

/-- **Sail's `loop` on ClassS steps.** -/
theorem sail_loop_on_classS (n : Nat) (hn : n ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St)
    (h : Rel a s) (hd : a.htif.done = false) (hc : ClassSRun n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel a' s' ∧ Frame s s' ∧
      loop () s = (loop.while_0 (2 ^ 62 - n) (i', 0) >>= fun _ => pure ()) s' :=
  sail_loop_on_any stepSR_run n hn a s h hd hc

/-- **Every engine with the contract equals Sail's model on ClassS steps** (HTIF running):
`engine_eq_sail_on_any` for `StepSR`. -/
theorem engine_eq_sail_on_classS {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassSRun n (E.view m)) :
    ∃ s', loop.while_0 n ((E.view m).2, k) s = EStateM.Result.ok ((E.view (E.run m n).1).2, k) s' ∧
      Rel (E.view (E.run m n).1).1 s' ∧ Frame s s' ∧ (E.run m n).2 = (.fuel, 0) :=
  engine_eq_sail_on_any stepSR_run E hE n m hm k s h hd hc

/-- **`lift_run engine:<name>` from a program image equals Sail's model on ClassS steps** (HTIF running):
`lift_eq_sail_from_image_any` for `StepSR`. -/
theorem lift_eq_sail_from_image_classS {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSRun n (archStart img tohost)) :
    ∃ s', (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 n (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
        EStateM.Result.ok ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) s' ∧
      Rel (b.engine.view (b.engine.run (b.engine.load img tohost) n).1).1 s' ∧
      (b.engine.run (b.engine.load img tohost) n).2 = (.fuel, 0) ∧
      (n ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          (loop.while_0 (2 ^ 62 - n) ((b.engine.view (b.engine.run (b.engine.load img tohost) n).1).2, 0) >>=
            fun _ => pure ()) s') :=
  lift_eq_sail_from_image_any stepSR_run hsel img tohost heven n hc

/-! ## To the program's end -/

/-- **To the program's end, on ClassS steps.** If `RV32_Arch_Model`'s run from `(a, i)` is `n` ClassS steps with HTIF
running, then one that sets `done`, and `Rel a s` holds with HTIF running: Sail's state `s'` is related to
`RV32_Arch_Model`'s machine after the last step (with `done`), `RV32_Arch_Model`'s `n + 1` driver steps end in that machine after the
driver's last step, and Sail's generated loop, given any fuel beyond `n + 1`, ends in `s'`. -/
theorem arch_eq_sail_to_end_classS (n : Nat) (a : RV32_Arch_Model.Machine) (i k : Nat) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassSEnd n (a, i)) :
    ∃ a' i' s', archRunN n (a, i) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧
      archRunN (n + 1) (a, i) =
        some (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock (stepNext a'), 0) else (stepNext a', i' + 1)) ∧
      ∀ r, loop.while_0 (n + 1 + r) (i, k) s = .ok (i', k) s' :=
  arch_eq_sail_to_end_any stepSR_run stepSE_end n a i k s h hd hc

/-- **Sail's own `loop` returns at the program's end** (ClassS steps). -/
theorem sail_loop_to_end_classS (n : Nat) (hn : n + 1 ≤ 2 ^ 62) (a : RV32_Arch_Model.Machine) (s : St) (h : Rel a s)
    (hd : a.htif.done = false) (hc : ClassSEnd n (a, 0)) :
    ∃ a' i' s', archRunN n (a, 0) = some (a', i') ∧ Rel (stepNext a') s' ∧ (stepNext a').htif.done = true ∧
      Frame s s' ∧ loop () s = .ok () s' :=
  sail_loop_to_end_any stepSR_run stepSE_end n hn a s h hd hc

/-- **Every engine with the contract runs to the program's end with Sail** (ClassS steps). -/
theorem engine_eq_sail_to_end_classS {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (n : Nat) (m : σ) (hm : Inv m) (k : Nat) (s : St)
    (h : Rel (E.view m).1 s) (hd : (E.view m).1.htif.done = false) (hc : ClassSEnd n (E.view m)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧ Frame s s' ∧
      (∀ r, loop.while_0 (n + 1 + r) ((E.view m).2, k) s = .ok (i', k) s') ∧
      ∀ r, E.view (E.run m (n + 2 + r)).1 = (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run m (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_any stepSR_run stepSE_end E hE n m hm k s h hd hc

/-- **From a program image, every engine with the contract runs to the program's end with Sail** (ClassS
steps). -/
theorem engine_eq_sail_to_end_from_image_classS {σ : Type} (E : LIFTRV32Sail.Engine σ) {Inv : σ → Prop}
    (hE : E.SoundWith archRef Inv) (hl : ∀ img tohost, Inv (E.load img tohost))
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, E.view (E.run (E.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (E.run (E.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  engine_eq_sail_to_end_from_image_any stepSR_run stepSE_end E hE hl img tohost heven n hc

/-- **End to end, from a program image to the program's real end, with the CSR and system instructions.** If
`RV32_Arch_Model`'s run from the loaded image is `n` ClassS steps with HTIF running (each retires; or traps on a misaligned
or faulting load or store, EBREAK or ECALL and enters the trap handler as Sail does; or is illegal, a CSR
access the check refuses among them, and enters the trap with its bits in `mtval`; or is WFI, which Sail's
platform counts as retired), and then one that sets HTIF's `done`, there are `RV32_Arch_Model`'s machine `a'` after that
last step (`done`), its tick count `i'` and Sail's state `s'` with `Rel a' s'` such that:
- Sail's start sequence and its generated loop, from the oracle's start state with the whole RAM filled, end
  in `s'` for any fuel beyond `n + 1`, and Sail's own `loop ()` returns in `s'` (when `n + 1 ≤ 2 ^ 62`);
- `lift_run engine:<name>` (the engine the selector returns), given any fuel beyond `n + 1`, stops because HTIF
  signalled the end (`.done`) after the same `n + 1` steps, its view `a'` after the driver's last step (`a'`
  itself, or `tick_clock a'` on every second step: Sail's loop does not tick the clock after the end). -/
theorem lift_eq_sail_to_end_from_image_classS {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSEnd n (archStart img tohost)) :
    ∃ a' i' s', Rel a' s' ∧ a'.htif.done = true ∧
      (∀ r, (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop.while_0 (n + 1 + r) (0, 0))
          (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) = .ok (i', 0) s') ∧
      (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      ∀ r, b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1 =
          (if i' + 1 = 2 then (RV32_Arch_Model.tick_clock a', 0) else (a', i' + 1)) ∧
        (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) :=
  lift_eq_sail_to_end_from_image_any stepSR_run stepSE_end hsel img tohost heven n hc

/-- **`lift_run`'s verdict is Sail's** (ClassS steps): Sail's own `loop ()` after the start sequence returns in a
state `s'` with `htif_done`; the selected engine stops with `.done` for any fuel beyond `n + 1`, with Sail's
`htif_exit_code` and `minstret`. -/
theorem lift_exit_eq_sail_to_end_classS {name : String} {b : AnyEngine RefState}
    (hsel : selectEngine name = .ok b)
    (img : HDLProof.Run.Image) (tohost : Option Nat) (heven : img.entry % 2 = 0) (n : Nat)
    (hc : ClassSEnd n (archStart img tohost)) :
    ∃ s', (n + 1 ≤ 2 ^ 62 →
        (LIFTRV32Sail.Sail_Oracle.startSeq img.entry tohost >>= fun _ => loop ()) (LIFTRV32Sail.Sail_Oracle.startState img ramKiB) =
          .ok () s') ∧
      s'.regs.get? Register.htif_done = some true ∧
      ∀ r, (b.engine.run (b.engine.load img tohost) (n + 2 + r)).2 = (.done, r + 1) ∧
        s'.regs.get? Register.htif_exit_code =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.htif.exit_code ∧
        s'.regs.get? Register.minstret =
          some (b.engine.view (b.engine.run (b.engine.load img tohost) (n + 2 + r)).1).1.csr.minstret :=
  lift_exit_eq_sail_to_end_any stepSR_run stepSE_end hsel img tohost heven n hc

end LIFTRV32Sail.Sail_Bridge
